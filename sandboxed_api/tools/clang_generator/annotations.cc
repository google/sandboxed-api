// Copyright 2026 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "sandboxed_api/tools/clang_generator/annotations.h"

#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "absl/functional/overload.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/strings/strip.h"
#include "absl/strings/substitute.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclarationName.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Type.h"
#include "clang/AST/TypeLoc.h"
#include "clang/Basic/LLVM.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Casting.h"
#include "sandboxed_api/tools/clang_generator/ast_utils.h"

namespace sapi {

const clang::FunctionProtoType* GetCallbackTypedefProto(
    const clang::TypedefNameDecl& decl) {
  clang::QualType underlying = decl.getUnderlyingType();
  if (const auto* proto = ast::GetFunctionProtoType(underlying)) {
    return proto;
  }
  return underlying->getAs<clang::FunctionProtoType>();
}

const clang::TypedefNameDecl* FindCallbackTypedef(clang::QualType type) {
  if (ast::GetFunctionProtoType(type) == nullptr) {
    return nullptr;
  }
  while (!type.isNull()) {
    if (const auto* td_type = type->getAs<clang::TypedefType>()) {
      const clang::TypedefNameDecl* decl =
          td_type->getDecl()->getMostRecentDecl();
      if (GetCallbackTypedefProto(*decl) != nullptr) {
        return decl;
      }
      type = decl->getUnderlyingType();
      continue;
    }
    if (const auto* ref_type = type->getAs<clang::ReferenceType>()) {
      type = ref_type->getPointeeType();
      continue;
    }
    if (const auto* ptr_type = type->getAs<clang::PointerType>()) {
      type = ptr_type->getPointeeType();
      continue;
    }
    if (const auto* tst = type->getAs<clang::TemplateSpecializationType>()) {
      if (!tst->template_arguments().empty() &&
          tst->template_arguments()[0].getKind() ==
              clang::TemplateArgument::Type) {
        type = tst->template_arguments()[0].getAsType();
        continue;
      }
    }
    break;
  }
  return nullptr;
}

const clang::TypedefNameDecl* FindPointeeTypedef(clang::QualType type) {
  if (!type->isPointerType()) {
    return nullptr;
  }
  clang::QualType pointee = type->getPointeeType();
  if (!pointee->isPointerType() || pointee->isFunctionPointerType()) {
    return nullptr;
  }
  if (const auto* td_type = pointee->getAs<clang::TypedefType>()) {
    const clang::TypedefNameDecl* decl =
        td_type->getDecl()->getMostRecentDecl();
    if (decl->getUnderlyingType()->isPointerType() &&
        GetCallbackTypedefProto(*decl) == nullptr) {
      return decl;
    }
  }
  return nullptr;
}

bool HasSandboxAnnotations(const clang::TypedefNameDecl& decl) {
  auto has_sandbox_attr = [](const clang::Decl* d) {
    for (const auto* attr : d->attrs()) {
      const auto* ann = llvm::dyn_cast<clang::AnnotateAttr>(attr);
      if (ann != nullptr && ann->getAnnotation() == "sandbox") {
        return true;
      }
    }
    return false;
  };
  if (has_sandbox_attr(&decl)) {
    return true;
  }
  std::optional<clang::FunctionProtoTypeLoc> ftl =
      ast::GetFunctionProtoTypeLoc(decl.getTypeSourceInfo());
  if (!ftl.has_value()) {
    return false;
  }
  for (unsigned i = 0; i < ftl->getNumParams(); ++i) {
    const clang::ParmVarDecl* param = ftl->getParam(i);
    if (param == nullptr) {
      continue;
    }
    if (has_sandbox_attr(param)) {
      return true;
    }
    if (const clang::TypedefNameDecl* pt_td =
            FindPointeeTypedef(param->getType());
        pt_td != nullptr && has_sandbox_attr(pt_td)) {
      return true;
    }
  }
  return false;
}

absl::StatusOr<std::vector<SandboxAnnotation>> GetSandboxAnnotations(
    const clang::Decl* decl) {
  std::vector<SandboxAnnotation> annotations;
  const auto* named_decl = llvm::dyn_cast<clang::NamedDecl>(decl);
  const std::string decl_name =
      named_decl != nullptr ? named_decl->getNameAsString() : "<unnamed>";

  for (const auto& attr : decl->attrs()) {
    const auto* ann_attr = llvm::dyn_cast<clang::AnnotateAttr>(attr);
    if (!ann_attr || ann_attr->getAnnotation() != "sandbox" ||
        ann_attr->args_size() == 0) {
      continue;
    }
    SandboxAnnotation annotation;
    std::optional<std::string> arg_str =
        ann_attr->args_begin()[0]->tryEvaluateString(decl->getASTContext());
    if (!arg_str.has_value()) {
      return absl::InvalidArgumentError(
          absl::Substitute("arg $0: invalid sandbox annotation", decl_name));
    }
    annotation.name = *std::move(arg_str);

    for (size_t i = 1; i < ann_attr->args_size(); ++i) {
      arg_str =
          ann_attr->args_begin()[i]->tryEvaluateString(decl->getASTContext());
      if (arg_str.has_value()) {
        annotation.args.push_back(*std::move(arg_str));
      }
    }
    annotations.push_back(std::move(annotation));
  }
  return annotations;
}

namespace {

// Returns `decl`'s return type, preferring a redeclaration whose return type
// spells out a callback `typedef` when the first declaration in the header
// wrote a raw function pointer.
clang::QualType GetDeclaredOrRedeclReturnType(const clang::FunctionDecl& decl) {
  auto rank = [](clang::QualType type) {
    const clang::TypedefNameDecl* cb_td = FindCallbackTypedef(type);
    if (cb_td == nullptr) {
      return 0;
    }
    return HasSandboxAnnotations(*cb_td) ? 2 : 1;
  };
  clang::QualType return_type = decl.getReturnType();
  int best_rank = rank(return_type);
  if (best_rank < 2) {
    for (const clang::FunctionDecl* redecl : decl.redecls()) {
      const int cand_rank = rank(redecl->getReturnType());
      if (cand_rank > best_rank) {
        return_type = redecl->getReturnType();
        best_rank = cand_rank;
        if (best_rank == 2) {
          break;
        }
      }
    }
  }
  return return_type;
}

std::string StripQuotes(absl::string_view str) {
  if (str.size() >= 2 && str.front() == '"' && str.back() == '"') {
    return std::string(str.substr(1, str.size() - 2));
  }
  return std::string(str);
}

absl::Status SetSizeType(ArraySizedByType& dst,
                         absl::string_view other_annotation,
                         ArraySizedByType value) {
  if (!std::holds_alternative<std::monostate>(dst)) {
    return absl::InvalidArgumentError(absl::StrCat(
        "Cannot be sized by multiple types: ", other_annotation, " and other"));
  }
  dst = std::move(value);
  return absl::OkStatus();
}

absl::Status SetLifetime(PointerLifetime& dst,
                         absl::string_view other_annotation,
                         PointerLifetime value) {
  if (!std::holds_alternative<std::monostate>(dst)) {
    return absl::InvalidArgumentError(absl::StrCat(
        "Cannot have multiple lifetime annotations: ", other_annotation,
        " and other"));
  }
  dst = std::move(value);
  return absl::OkStatus();
}

absl::Status SetPointerDir(std::optional<PointerDir>& dst,
                           absl::string_view site_label, absl::string_view name,
                           absl::string_view ann_name, PointerDir dir) {
  if (dst.has_value()) {
    return absl::InvalidArgumentError(absl::Substitute(
        "$0 $1: cannot have multiple pointer direction annotations ($2)",
        site_label, name, ann_name));
  }
  dst = dir;
  return absl::OkStatus();
}

absl::Status CheckZeroArgs(absl::string_view error_prefix,
                           absl::string_view name,
                           const SandboxAnnotation& ann) {
  if (!ann.args.empty()) {
    return absl::InvalidArgumentError(absl::Substitute(
        "$0 $1: invalid sandbox annotation $2", error_prefix, name, ann.name));
  }
  return absl::OkStatus();
}

// Parses any sizing annotation (`elem_sized_by`, `byte_sized_by`,
// `*_sized_by_outparam`, `null_terminated`, `sized_by_binding`,
// `elem_sized_by_binding`) into `size_type`. Sets `matched = true` when
// `ann.name` is a sizing annotation supported at this site.
absl::Status TryParseSizeAnnotation(absl::string_view site_label,
                                    absl::string_view error_prefix,
                                    absl::string_view name,
                                    const SandboxAnnotation& ann,
                                    bool allow_outparam, bool& matched,
                                    ArraySizedByType& size_type) {
  matched = true;
  if (ann.name == "elem_sized_by") {
    if (ann.args.size() != 1) {
      return absl::InvalidArgumentError(absl::Substitute(
          "$0 $1: `elem_sized_by` annotation requires one argument", site_label,
          name));
    }
    return SetSizeType(size_type, "elem_sized_by", ElemSizedBy{ann.args[0]});
  }
  if (ann.name == "byte_sized_by") {
    if (ann.args.size() != 1) {
      return absl::InvalidArgumentError(absl::Substitute(
          "$0 $1: `byte_sized_by` annotation requires one argument", site_label,
          name));
    }
    return SetSizeType(size_type, "byte_sized_by", ByteSizedBy{ann.args[0]});
  }
  if (allow_outparam && ann.name == "elem_sized_by_outparam") {
    if (ann.args.size() != 2) {
      return absl::InvalidArgumentError(absl::Substitute(
          "$0 $1: `elem_sized_by_outparam` annotation requires two arguments",
          site_label, name));
    }
    return SetSizeType(
        size_type, "elem_sized_by_outparam",
        ElemSizedBy{ann.args[0], SizedByOutparamData{ann.args[1]}});
  }
  if (allow_outparam && ann.name == "byte_sized_by_outparam") {
    if (ann.args.size() != 2) {
      return absl::InvalidArgumentError(absl::Substitute(
          "$0 $1: `byte_sized_by_outparam` annotation requires two arguments",
          site_label, name));
    }
    return SetSizeType(
        size_type, "byte_sized_by_outparam",
        ByteSizedBy{ann.args[0], SizedByOutparamData{ann.args[1]}});
  }
  if (ann.name == "null_terminated") {
    ABSL_RETURN_IF_ERROR(CheckZeroArgs(error_prefix, name, ann));
    return SetSizeType(size_type, "null_terminated", NullTerminated{});
  }
  if (ann.name == "sized_by_binding") {
    if (ann.args.size() != 2) {
      return absl::InvalidArgumentError(absl::Substitute(
          "$0 $1: `sized_by_binding` annotation requires two arguments",
          site_label, name));
    }
    return SetSizeType(
        size_type, "sized_by_binding",
        SizedByBinding{StripQuotes(ann.args[0]), StripQuotes(ann.args[1]),
                       /*is_elem_sized=*/false});
  }
  if (ann.name == "elem_sized_by_binding") {
    if (ann.args.size() != 2) {
      return absl::InvalidArgumentError(absl::Substitute(
          "$0 $1: `elem_sized_by_binding` annotation requires two arguments",
          site_label, name));
    }
    return SetSizeType(
        size_type, "elem_sized_by_binding",
        SizedByBinding{StripQuotes(ann.args[0]), StripQuotes(ann.args[1]),
                       /*is_elem_sized=*/true});
  }
  matched = false;
  return absl::OkStatus();
}

// Identifies the declaration kind where an annotation is attached.
// `kCallbackTypedefReturn` represents the return value of a callback `typedef`
// declaration, which accepts callback-return annotations such as
// `lifetime_outer_call`.
enum class AnnotationSite {
  kFunctionReturn,
  kParameter,
  kCallbackTypedefReturn,
};

// `GetFunctionProtoType` returns non-null only for function pointers and
// supported functor types. `kCallbackTypedefReturn` is excluded because a
// callback typedef's return type describes the value returned by the callback,
// not a callback declaration itself.
bool IsCallback(AnnotationSite site, clang::QualType type) {
  return site != AnnotationSite::kCallbackTypedefReturn &&
         ast::GetFunctionProtoType(type) != nullptr;
}

// Returns the name of the first annotation in `annotations` that is not
// supported on a callback pointer itself, or `std::nullopt` if none is present.
std::optional<absl::string_view> FindUnsupportedCallbackAnnotation(
    const Annotations& annotations) {
  // Check context-bound annotations before `ptr_dir`: `copy_from_and_bind` and
  // `retain_and_bind` set an implicit `ptr_dir` during parsing, so checking
  // them first reports the actual offending annotation name.
  if (annotations.context_bound.copy_from_and_bind.has_value()) {
    return "copy_from_and_bind_out_ptr";
  }
  if (annotations.context_bound.retain_and_bind.has_value()) {
    return "retain_and_bind";
  }
  // Data-buffer direction annotations (`kIn`, `kOut`, `kInOut`) are invalid on
  // the callback parameter itself; opaque pointer annotations remain valid
  // because they describe the callback handle.
  if (annotations.ptr_dir == PointerDir::kIn ||
      annotations.ptr_dir == PointerDir::kOut ||
      annotations.ptr_dir == PointerDir::kInOut) {
    return "pointer_direction";
  }
  if (!std::holds_alternative<std::monostate>(annotations.size_type)) {
    return "size";
  }
  if (annotations.uninitialized) {
    return "uninitialized";
  }
  if (auto bad_lifetime = std::visit(
          absl::Overload{
              [](const std::monostate&) -> std::optional<absl::string_view> {
                return std::nullopt;
              },
              [](const OuterCallLifetime&) -> std::optional<absl::string_view> {
                return "lifetime_outer_call";
              },
              [](const SandboxGlobalLifetime&)
                  -> std::optional<absl::string_view> {
                return "lifetime_sandbox_global";
              },
              [](const MallocLifetime&) -> std::optional<absl::string_view> {
                return "lifetime_malloc";
              },
              [](const AliasHostPtrLifetime&)
                  -> std::optional<absl::string_view> { return "alias_ptr"; },
              [](const AliasCallbackReturnLifetime&)
                  -> std::optional<absl::string_view> {
                return "alias_callback_return";
              },
          },
          annotations.lifetime);
      bad_lifetime.has_value()) {
    return bad_lifetime;
  }
  if (!annotations.context_bound.bind_data.empty()) {
    return "bind_data";
  }
  if (annotations.context_bound.clear_bindings) {
    return "clear_bindings";
  }
  if (annotations.pointee_contract.has_value()) {
    return "pointee";
  }
  return std::nullopt;
}

// Validates annotations on a callback declaration. Prefix annotations on a
// callback apply to the function pointer itself; annotations for the callback's
// parameters or return value must be placed on the callback's parameter
// declarations or on a callback `typedef`.
absl::Status CheckCallbackPointerAnnotations(
    absl::string_view name, const Annotations& annotations,
    const clang::FunctionProtoType& callback_type,
    const clang::TypedefNameDecl* callback_typedef, AnnotationSite site) {
  if (site == AnnotationSite::kFunctionReturn &&
      annotations.callback_idempotent) {
    return absl::InvalidArgumentError(absl::Substitute(
        "$0: callback_idempotent can only be written on a callback or a "
        "callback typedef",
        name));
  }
  if (callback_typedef != nullptr && annotations.callback_idempotent) {
    return absl::InvalidArgumentError(absl::Substitute(
        "$0: callback_idempotent cannot be placed on a callback parameter that "
        "uses callback typedef $1; move the annotation to the typedef",
        name, callback_typedef->getNameAsString()));
  }
  if (std::optional<absl::string_view> unsupported =
          FindUnsupportedCallbackAnnotation(annotations);
      unsupported.has_value()) {
    if (callback_typedef != nullptr) {
      return absl::InvalidArgumentError(absl::Substitute(
          "$0: $2 cannot be placed on a callback parameter that uses "
          "callback typedef $1; move the annotation to the typedef",
          name, callback_typedef->getNameAsString(), *unsupported));
    }
    return absl::InvalidArgumentError(absl::Substitute(
        "$0: $1 cannot be placed on a callback parameter. Place parameter "
        "annotations on the callback's parameters, or create a callback "
        "typedef and move return annotations to the typedef",
        name, *unsupported));
  }
  // When a callback typedef is used, `lifetime_outer_call` is specified on the
  // typedef instead of on the callback parameter.
  if (callback_type.getReturnType()->isPointerType() &&
      callback_typedef == nullptr) {
    return absl::InvalidArgumentError(absl::Substitute(
        "$0: callback returns a pointer; create a callback typedef and "
        "annotate its return type",
        name));
  }
  return absl::OkStatus();
}

absl::Status CheckContextBoundAnnotations(absl::string_view name,
                                          const Annotations& annotations) {
  if (annotations.context_bound.copy_from_and_bind.has_value() &&
      std::holds_alternative<std::monostate>(annotations.size_type)) {
    return absl::InvalidArgumentError(absl::Substitute(
        "$0: copy_from_and_bind_out_ptr annotation requires a sized_by "
        "annotation",
        name));
  }
  if (annotations.context_bound.retain_and_bind.has_value() &&
      std::holds_alternative<std::monostate>(annotations.size_type)) {
    return absl::InvalidArgumentError(absl::Substitute(
        "$0: retain_and_bind annotation requires a sized_by annotation", name));
  }
  return absl::OkStatus();
}

absl::Status CheckStructSyncAnnotations(absl::string_view name,
                                        const Annotations& annotations,
                                        clang::QualType type) {
  const bool is_struct_ptr =
      clang::isa<clang::PointerType>(type) &&
      clang::isa<clang::RecordType>(type->getPointeeType().getCanonicalType());
  if (!annotations.struct_sync.empty()) {
    const clang::RecordDecl* pointee_record =
        is_struct_ptr ? type->getPointeeType()->getAsRecordDecl() : nullptr;
    if (!is_struct_ptr ||
        (pointee_record != nullptr && pointee_record->isUnion())) {
      return absl::InvalidArgumentError(
          absl::Substitute("$0: struct_sync annotation should only be used "
                           "for pointers to structs",
                           name));
    }

    if (annotations.shallow_struct_sync) {
      return absl::InvalidArgumentError(
          absl::Substitute("$0: `shallow_struct_sync` annotation does not "
                           "need to be combined with `struct_sync` annotation",
                           name));
    }

    if (annotations.ptr_dir == PointerDir::kSandboxOpaque ||
        annotations.ptr_dir == PointerDir::kHostOpaque) {
      return absl::InvalidArgumentError(absl::Substitute(
          "$0: struct_sync cannot be combined with an opaque pointer direction",
          name));
    }

    // Null-terminated struct arrays only support const input arrays whose
    // synchronized members are non-retained inputs (`in_ptr`). Explicitly sized
    // struct arrays (`elem_sized_by`, `byte_sized_by`, `sized_by_binding`,
    // `elem_sized_by_binding`) support `struct_sync` directly, whereas
    // `sized_by_outparam` is rejected.
    if (std::holds_alternative<NullTerminated>(annotations.size_type)) {
      if (annotations.ptr_dir != PointerDir::kIn ||
          !type->getPointeeType().isConstQualified()) {
        return absl::InvalidArgumentError(absl::Substitute(
            "$0: null-terminated struct array with struct_sync requires a "
            "const in_ptr struct pointer",
            name));
      }
      for (const auto& sync : annotations.struct_sync) {
        if (sync.ptr_dir != PointerDir::kIn) {
          return absl::InvalidArgumentError(absl::Substitute(
              "$0: null-terminated struct array with struct_sync only supports "
              "in_ptr members",
              name));
        }
        if (sync.context_bound.retain_and_bind.has_value()) {
          return absl::InvalidArgumentError(absl::Substitute(
              "$0: null-terminated struct array with struct_sync does not "
              "support retain_and_bind",
              name));
        }
      }
    } else if (const auto* elem =
                   std::get_if<ElemSizedBy>(&annotations.size_type);
               (elem != nullptr && elem->sized_by_outparam_data.has_value()) ||
               (std::holds_alternative<ByteSizedBy>(annotations.size_type) &&
                std::get<ByteSizedBy>(annotations.size_type)
                    .sized_by_outparam_data.has_value())) {
      return absl::InvalidArgumentError(absl::Substitute(
          "argument $0: sized_by_outparam is not supported on arrays of "
          "synchronized structs",
          name));
    }
  }

  if (annotations.shallow_struct_sync && !is_struct_ptr) {
    return absl::InvalidArgumentError(
        absl::Substitute("$0: shallow_struct_sync annotation should only be "
                         "used for pointers to structs",
                         name));
  }
  return absl::OkStatus();
}

absl::Status CheckReturnBufferAnnotations(absl::string_view name,
                                          const Annotations& annotations,
                                          AnnotationSite site,
                                          clang::QualType type) {
  const bool is_param = site == AnnotationSite::kParameter;
  if (annotations.callback_idempotent &&
      site != AnnotationSite::kCallbackTypedefReturn) {
    return absl::InvalidArgumentError(absl::Substitute(
        "$0: callback_idempotent can only be written on a callback or a "
        "callback typedef",
        name));
  }
  // `uninitialized` is only valid on a pointer return value (either a function
  // return value or a callback typedef return value). On a parameter pointer,
  // `out_ptr` (instead of `inout_ptr`) already omits copying initial contents
  // into the sandbox.
  if (annotations.uninitialized) {
    if (is_param) {
      return absl::InvalidArgumentError(absl::Substitute(
          "$0: uninitialized annotation is not supported on a parameter; an "
          "out_ptr direction instead of inout_ptr already says that no "
          "initial values need copying in",
          name));
    }
    if (!type->isPointerType()) {
      return absl::InvalidArgumentError(
          absl::Substitute("$0: uninitialized annotation for return types "
                           "is only supported for pointer types",
                           name));
    }
  }

  // `lifetime_outer_call` is valid only on a pointer-returning callback
  // typedef (`kCallbackTypedefReturn`).
  const bool is_returned_pointer =
      site == AnnotationSite::kCallbackTypedefReturn && type->isPointerType();
  if (std::holds_alternative<OuterCallLifetime>(annotations.lifetime) &&
      !is_returned_pointer) {
    return absl::InvalidArgumentError(absl::Substitute(
        "$0: lifetime_outer_call describes the buffer a callback returns, so "
        "it is only supported on a callback typedef that returns a pointer",
        name));
  }
  if (std::holds_alternative<MallocLifetime>(annotations.lifetime) &&
      !is_param && (!type->isPointerType() || type->isFunctionPointerType())) {
    return absl::InvalidArgumentError(absl::Substitute(
        "$0: lifetime_malloc on a return value requires a non-function "
        "pointer return type",
        name));
  }
  return absl::OkStatus();
}

absl::Status CheckParsedAnnotations(absl::string_view name,
                                    const Annotations& annotations,
                                    AnnotationSite site, clang::QualType type) {
  const clang::TypedefNameDecl* callback_typedef =
      site != AnnotationSite::kCallbackTypedefReturn ? FindCallbackTypedef(type)
                                                     : nullptr;
  type = type.getCanonicalType();
  ABSL_RETURN_IF_ERROR(CheckContextBoundAnnotations(name, annotations));
  ABSL_RETURN_IF_ERROR(CheckStructSyncAnnotations(name, annotations, type));
  if (IsCallback(site, type)) {
    return CheckCallbackPointerAnnotations(name, annotations,
                                           *ast::GetFunctionProtoType(type),
                                           callback_typedef, site);
  }
  return CheckReturnBufferAnnotations(name, annotations, site, type);
}

absl::Status ParseStructSyncAccessPathAnnotations(
    const std::vector<std::string>& annotation_args, Annotations& annotations) {
  if (annotation_args.empty()) {
    return absl::InvalidArgumentError(
        "struct_sync annotation requires a binding label prefix argument");
  }
  absl::string_view binding_prefix = annotation_args[0];
  size_t i = 1;
  while (i < annotation_args.size()) {
    std::string item = StripQuotes(annotation_args[i]);
    i++;
    // Check if we hit the end of the list of access paths.
    if (item == "$") {
      break;
    }
    if (item.empty()) {
      return absl::InvalidArgumentError(
          "struct_sync access path group cannot be empty");
    }
    // Otherwise, we should parse an access path group "{...}"
    if (item.front() != '{') {
      return absl::InvalidArgumentError(
          "struct_sync access path group must start with '{'");
    }
    bool group_ends = false;
    if (item.back() == '}') {
      group_ends = true;
      item.pop_back();
    }
    StructSync sync;
    sync.access_path = item.substr(1);
    if (sync.access_path.empty()) {
      return absl::InvalidArgumentError(
          "struct_sync access path cannot be empty");
    }
    if (!ast::SplitAccessPath(sync.access_path).has_value()) {
      return absl::InvalidArgumentError(
          absl::Substitute("struct_sync access path format $0 is not supported",
                           sync.access_path));
    }
    std::optional<PointerDir> parsed_dir;
    while (!group_ends) {
      if (i >= annotation_args.size()) {
        return absl::InvalidArgumentError(
            "Unexpected end of struct_sync arguments");
      }
      std::string annotation = annotation_args[i];
      i++;
      if (annotation.empty()) {
        return absl::InvalidArgumentError(
            "struct_sync access path attribute cannot be empty");
      }
      if (annotation.back() == '}') {
        group_ends = true;
        annotation.pop_back();
      }

      if (annotation == "in_ptr") {
        ABSL_RETURN_IF_ERROR(
            SetPointerDir(parsed_dir, "struct_sync access path",
                          sync.access_path, annotation, PointerDir::kIn));
      } else if (annotation == "out_ptr") {
        ABSL_RETURN_IF_ERROR(
            SetPointerDir(parsed_dir, "struct_sync access path",
                          sync.access_path, annotation, PointerDir::kOut));
      } else if (annotation == "inout_ptr") {
        ABSL_RETURN_IF_ERROR(
            SetPointerDir(parsed_dir, "struct_sync access path",
                          sync.access_path, annotation, PointerDir::kInOut));
      } else if (annotation == "lifetime_malloc") {
        ABSL_RETURN_IF_ERROR(
            SetLifetime(sync.lifetime, "lifetime_malloc", MallocLifetime{}));
      } else if (absl::StartsWith(annotation, "retain_and_bind(")) {
        absl::string_view annotation_view = annotation;
        if (!absl::ConsumePrefix(&annotation_view, "retain_and_bind(") ||
            !absl::ConsumeSuffix(&annotation_view, ")")) {
          return absl::InvalidArgumentError(absl::Substitute(
              "struct_sync access path $0 attribute `retain_and_bind` "
              "requires a context argument: $1",
              sync.access_path, annotation));
        }
        std::string context = StripQuotes(annotation_view);
        std::string binding_name =
            absl::StrCat(binding_prefix, "_", sync.access_path);
        for (char& c : binding_name) {
          if (!absl::ascii_isalnum(c)) {
            c = '_';
          }
        }
        sync.context_bound.retain_and_bind =
            RetainAndBind{std::move(context), std::move(binding_name)};
      } else {
        return absl::InvalidArgumentError(
            absl::Substitute("struct_sync access path attribute $0 is not "
                             "supported",
                             annotation));
      }
    }
    if (!parsed_dir.has_value()) {
      if (std::holds_alternative<MallocLifetime>(sync.lifetime)) {
        parsed_dir = PointerDir::kOut;
      } else {
        return absl::InvalidArgumentError(absl::Substitute(
            "struct_sync access path $0 requires a pointer direction "
            "(in_ptr, out_ptr, or inout_ptr)",
            sync.access_path));
      }
    }
    sync.ptr_dir = *parsed_dir;
    annotations.struct_sync.push_back(std::move(sync));
  }
  return absl::OkStatus();
}

// Parses the prefix annotations on a function or callback-typedef declaration.
// `site` says whether that declaration is a real library function or a callback
// typedef, which changes which annotations make sense (see
// `CheckParsedAnnotations`).
absl::StatusOr<Annotations> ParseReturnDeclAnnotations(
    absl::string_view name, const clang::Decl* decl,
    clang::QualType return_type, AnnotationSite site) {
  Annotations annotations;
  ABSL_ASSIGN_OR_RETURN(auto parsed_annotations, GetSandboxAnnotations(decl));

  std::optional<PointerDir> explicit_ptr_dir;
  bool implies_out = false;

  for (const auto& ann : parsed_annotations) {
    bool size_matched = false;
    ABSL_RETURN_IF_ERROR(TryParseSizeAnnotation(
        "function return", "function return", name, ann,
        /*allow_outparam=*/false, size_matched, annotations.size_type));
    if (size_matched) {
      continue;
    }

    if (ann.name == "sandbox_opaque_ptr") {
      ABSL_RETURN_IF_ERROR(CheckZeroArgs("function return", name, ann));
      ABSL_RETURN_IF_ERROR(SetPointerDir(explicit_ptr_dir, "function return",
                                         name, ann.name,
                                         PointerDir::kSandboxOpaque));
    } else if (ann.name == "out_ptr") {
      ABSL_RETURN_IF_ERROR(CheckZeroArgs("function return", name, ann));
      ABSL_RETURN_IF_ERROR(SetPointerDir(explicit_ptr_dir, "function return",
                                         name, ann.name, PointerDir::kOut));
    } else if (ann.name == "sandboxee_thunk" || ann.name == "host_thunk") {
      // Handled in SandboxedLibraryEmitter::AddFunction.
      if (ann.args.size() != 1) {
        return absl::InvalidArgumentError(absl::Substitute(
            "function return $0: invalid sandbox annotation $1", name,
            ann.name));
      }
    } else if (ann.name == "lifetime_sandbox_global") {
      ABSL_RETURN_IF_ERROR(CheckZeroArgs("function return", name, ann));
      ABSL_RETURN_IF_ERROR(SetLifetime(annotations.lifetime,
                                       "lifetime_sandbox_global",
                                       SandboxGlobalLifetime{}));
    } else if (ann.name == "lifetime_malloc") {
      ABSL_RETURN_IF_ERROR(CheckZeroArgs("function return", name, ann));
      ABSL_RETURN_IF_ERROR(SetLifetime(annotations.lifetime, "lifetime_malloc",
                                       MallocLifetime{}));
      implies_out = true;
    } else if (ann.name == "alias_ptr") {
      if (ann.args.size() != 1) {
        return absl::InvalidArgumentError(absl::Substitute(
            "function return $0: alias_ptr requires a parameter name", name));
      }
      ABSL_RETURN_IF_ERROR(SetLifetime(annotations.lifetime, "alias_ptr",
                                       AliasHostPtrLifetime{ann.args[0]}));
      implies_out = true;
    } else if (ann.name == "alias_callback_return") {
      if (ann.args.size() != 1) {
        return absl::InvalidArgumentError(
            absl::Substitute("function return $0: alias_callback_return "
                             "requires exactly one parameter name",
                             name));
      }
      ABSL_RETURN_IF_ERROR(
          SetLifetime(annotations.lifetime, "alias_callback_return",
                      AliasCallbackReturnLifetime{ann.args[0]}));
      implies_out = true;
    } else if (ann.name == "lifetime_outer_call") {
      ABSL_RETURN_IF_ERROR(CheckZeroArgs("function return", name, ann));
      ABSL_RETURN_IF_ERROR(SetLifetime(
          annotations.lifetime, "lifetime_outer_call", OuterCallLifetime{}));
    } else if (ann.name == "callback_idempotent") {
      ABSL_RETURN_IF_ERROR(CheckZeroArgs("function return", name, ann));
      annotations.callback_idempotent = true;
    } else if (ann.name == "bind_data") {
      if (ann.args.size() != 4) {
        return absl::InvalidArgumentError(
            absl::Substitute("function return $0: `bind_data` annotation "
                             "requires four arguments",
                             name));
      }
      if (StripQuotes(ann.args[1]) != "size_t") {
        return absl::InvalidArgumentError(
            absl::Substitute("function return $0: `bind_data` annotation only "
                             "supports `size_t` typed primitives for now.",
                             name));
      }
      annotations.context_bound.bind_data.push_back(
          BindData{StripQuotes(ann.args[0]), StripQuotes(ann.args[1]),
                   StripQuotes(ann.args[2]), StripQuotes(ann.args[3])});
    } else if (ann.name == "copy_from_and_bind_out_ptr") {
      if (ann.args.size() != 2) {
        return absl::InvalidArgumentError(
            absl::Substitute("function return $0: `copy_from_and_bind_out_ptr` "
                             "annotation requires two arguments",
                             name));
      }
      implies_out = true;
      annotations.context_bound.copy_from_and_bind = CopyFromAndBindOutPtr{
          StripQuotes(ann.args[0]), StripQuotes(ann.args[1])};
    } else if (ann.name == "uninitialized") {
      if (!ann.args.empty()) {
        return absl::InvalidArgumentError(
            absl::Substitute("function return $0: `uninitialized` "
                             "annotation should not have any arguments",
                             name));
      }
      annotations.uninitialized = true;
    } else {
      return absl::InvalidArgumentError(
          absl::Substitute("function return $0: $1 annotation is not supported "
                           "for function declarations",
                           name, ann.name));
    }
  }
  // Validate direction conflicts independent of attribute declaration order.
  if (std::holds_alternative<AliasHostPtrLifetime>(annotations.lifetime) &&
      explicit_ptr_dir.has_value()) {
    return absl::InvalidArgumentError(absl::Substitute(
        "function return $0: alias_ptr implies out_ptr, so no direction needs "
        "to be specified",
        name));
  }
  if (std::holds_alternative<AliasCallbackReturnLifetime>(
          annotations.lifetime) &&
      explicit_ptr_dir.has_value() && *explicit_ptr_dir != PointerDir::kOut) {
    return absl::InvalidArgumentError(absl::Substitute(
        "function return $0: alias_callback_return implies out_ptr, so no "
        "direction needs to be specified",
        name));
  }
  if (implies_out && explicit_ptr_dir.has_value() &&
      *explicit_ptr_dir != PointerDir::kOut) {
    return absl::InvalidArgumentError(absl::Substitute(
        "function return $0: conflicting pointer direction annotations", name));
  }
  if (explicit_ptr_dir.has_value()) {
    annotations.ptr_dir = *explicit_ptr_dir;
  } else if (implies_out) {
    annotations.ptr_dir = PointerDir::kOut;
  }

  ABSL_RETURN_IF_ERROR(
      CheckParsedAnnotations(name, annotations, site, return_type));
  return annotations;
}

absl::StatusOr<Annotations> ParseParamOrPointeeAnnotations(
    absl::string_view name, const clang::Decl* decl, clang::QualType type) {
  Annotations annotations;
  ABSL_ASSIGN_OR_RETURN(auto parsed_annotations, GetSandboxAnnotations(decl));

  std::optional<PointerDir> explicit_ptr_dir;
  bool implies_out = false;

  for (const auto& ann : parsed_annotations) {
    bool size_matched = false;
    ABSL_RETURN_IF_ERROR(TryParseSizeAnnotation(
        "param", "arg", name, ann,
        /*allow_outparam=*/true, size_matched, annotations.size_type));
    if (size_matched) {
      continue;
    }

    if (ann.name == "in_ptr") {
      ABSL_RETURN_IF_ERROR(CheckZeroArgs("arg", name, ann));
      ABSL_RETURN_IF_ERROR(SetPointerDir(explicit_ptr_dir, "param", name,
                                         ann.name, PointerDir::kIn));
    } else if (ann.name == "out_ptr") {
      ABSL_RETURN_IF_ERROR(CheckZeroArgs("arg", name, ann));
      ABSL_RETURN_IF_ERROR(SetPointerDir(explicit_ptr_dir, "param", name,
                                         ann.name, PointerDir::kOut));
    } else if (ann.name == "inout_ptr") {
      ABSL_RETURN_IF_ERROR(CheckZeroArgs("arg", name, ann));
      ABSL_RETURN_IF_ERROR(SetPointerDir(explicit_ptr_dir, "param", name,
                                         ann.name, PointerDir::kInOut));
    } else if (ann.name == "sandbox_opaque_ptr") {
      ABSL_RETURN_IF_ERROR(CheckZeroArgs("arg", name, ann));
      ABSL_RETURN_IF_ERROR(SetPointerDir(explicit_ptr_dir, "param", name,
                                         ann.name, PointerDir::kSandboxOpaque));
    } else if (ann.name == "host_opaque_ptr") {
      ABSL_RETURN_IF_ERROR(CheckZeroArgs("arg", name, ann));
      ABSL_RETURN_IF_ERROR(SetPointerDir(explicit_ptr_dir, "param", name,
                                         ann.name, PointerDir::kHostOpaque));
    } else if (ann.name == "lifetime_sandbox_global") {
      ABSL_RETURN_IF_ERROR(CheckZeroArgs("arg", name, ann));
      ABSL_RETURN_IF_ERROR(SetLifetime(annotations.lifetime,
                                       "lifetime_sandbox_global",
                                       SandboxGlobalLifetime{}));
    } else if (ann.name == "lifetime_malloc") {
      ABSL_RETURN_IF_ERROR(CheckZeroArgs("arg", name, ann));
      ABSL_RETURN_IF_ERROR(SetLifetime(annotations.lifetime, "lifetime_malloc",
                                       MallocLifetime{}));
    } else if (ann.name == "lifetime_outer_call") {
      ABSL_RETURN_IF_ERROR(CheckZeroArgs("arg", name, ann));
      ABSL_RETURN_IF_ERROR(SetLifetime(
          annotations.lifetime, "lifetime_outer_call", OuterCallLifetime{}));
    } else if (ann.name == "callback_idempotent") {
      ABSL_RETURN_IF_ERROR(CheckZeroArgs("arg", name, ann));
      annotations.callback_idempotent = true;
    } else if (ann.name == "copy_from_and_bind_out_ptr") {
      if (ann.args.size() != 2) {
        return absl::InvalidArgumentError(
            absl::Substitute("param $0: `copy_from_and_bind_out_ptr` "
                             "annotation requires two arguments",
                             name));
      }
      implies_out = true;
      annotations.context_bound.copy_from_and_bind = CopyFromAndBindOutPtr{
          StripQuotes(ann.args[0]), StripQuotes(ann.args[1])};
    } else if (ann.name == "retain_and_bind") {
      if (ann.args.size() != 2) {
        return absl::InvalidArgumentError(
            absl::Substitute("param $0: `retain_and_bind` annotation "
                             "requires two arguments",
                             name));
      }
      annotations.context_bound.retain_and_bind =
          RetainAndBind{StripQuotes(ann.args[0]), StripQuotes(ann.args[1])};
    } else if (ann.name == "clear_bindings") {
      ABSL_RETURN_IF_ERROR(CheckZeroArgs("arg", name, ann));
      annotations.context_bound.clear_bindings = true;
    } else if (ann.name == "struct_sync") {
      ABSL_RETURN_IF_ERROR(
          ParseStructSyncAccessPathAnnotations(ann.args, annotations));
    } else if (ann.name == "shallow_struct_sync") {
      ABSL_RETURN_IF_ERROR(CheckZeroArgs("arg", name, ann));
      annotations.shallow_struct_sync = true;
    } else if (ann.name == "alias_ptr") {
      if (ann.args.size() != 1) {
        return absl::InvalidArgumentError(absl::Substitute(
            "param $0: alias_ptr requires a parameter name", name));
      }
      ABSL_RETURN_IF_ERROR(SetLifetime(annotations.lifetime, "alias_ptr",
                                       AliasHostPtrLifetime{ann.args[0]}));
    } else if (ann.name == "uninitialized") {
      if (!ann.args.empty()) {
        return absl::InvalidArgumentError(
            absl::Substitute("param $0: `uninitialized` "
                             "annotation should not have any arguments",
                             name));
      }
      annotations.uninitialized = true;
    } else {
      return absl::InvalidArgumentError(absl::Substitute(
          "arg $0: invalid sandbox annotation $1", name, ann.name));
    }
  }

  if (implies_out && explicit_ptr_dir.has_value() &&
      *explicit_ptr_dir != PointerDir::kOut) {
    return absl::InvalidArgumentError(absl::Substitute(
        "param $0: copy_from_and_bind_out_ptr implies out_ptr and conflicts "
        "with explicit pointer direction",
        name));
  }
  if (explicit_ptr_dir.has_value()) {
    annotations.ptr_dir = *explicit_ptr_dir;
  } else if (implies_out) {
    annotations.ptr_dir = PointerDir::kOut;
  }

  ABSL_RETURN_IF_ERROR(CheckParsedAnnotations(
      name, annotations, AnnotationSite::kParameter, type));
  return annotations;
}

// Returns true if `shadow_type` and `real_type` are identical except that
// references to `shadow_decl` in `shadow_type` correspond to `real_decl` in
// `real_type`. Inside `SANDBOX_ANNOTATE_STRUCT(struct Foo { ... })`, an
// unqualified mention of `Foo` in a field type (e.g. `Foo* next` or a function
// pointer taking `Foo*`) resolves to the local `shadow_decl` rather than the
// outer `real_decl`.
bool TypesMatchModuloShadowRecord(clang::QualType shadow_type,
                                  clang::QualType real_type,
                                  const clang::RecordDecl& shadow_decl,
                                  const clang::RecordDecl& real_decl) {
  shadow_type = shadow_type.getCanonicalType();
  real_type = real_type.getCanonicalType();
  if (shadow_type == real_type) {
    return true;
  }
  if (shadow_type.getCVRQualifiers() != real_type.getCVRQualifiers()) {
    return false;
  }
  const clang::Type* s = shadow_type.getTypePtr();
  const clang::Type* r = real_type.getTypePtr();
  if (const auto* s_rec = clang::dyn_cast<clang::RecordType>(s)) {
    if (const auto* r_rec = clang::dyn_cast<clang::RecordType>(r)) {
      return s_rec->getDecl()->getCanonicalDecl() ==
                 shadow_decl.getCanonicalDecl() &&
             r_rec->getDecl()->getCanonicalDecl() ==
                 real_decl.getCanonicalDecl();
    }
    return false;
  }
  if (const auto* s_ptr = clang::dyn_cast<clang::PointerType>(s)) {
    if (const auto* r_ptr = clang::dyn_cast<clang::PointerType>(r)) {
      return TypesMatchModuloShadowRecord(s_ptr->getPointeeType(),
                                          r_ptr->getPointeeType(), shadow_decl,
                                          real_decl);
    }
    return false;
  }
  if (const auto* s_arr = clang::dyn_cast<clang::ConstantArrayType>(s)) {
    if (const auto* r_arr = clang::dyn_cast<clang::ConstantArrayType>(r)) {
      return s_arr->getSize() == r_arr->getSize() &&
             TypesMatchModuloShadowRecord(s_arr->getElementType(),
                                          r_arr->getElementType(), shadow_decl,
                                          real_decl);
    }
    return false;
  }
  if (const auto* s_arr = clang::dyn_cast<clang::IncompleteArrayType>(s)) {
    if (const auto* r_arr = clang::dyn_cast<clang::IncompleteArrayType>(r)) {
      return TypesMatchModuloShadowRecord(s_arr->getElementType(),
                                          r_arr->getElementType(), shadow_decl,
                                          real_decl);
    }
    return false;
  }
  if (const auto* s_fn = clang::dyn_cast<clang::FunctionProtoType>(s)) {
    if (const auto* r_fn = clang::dyn_cast<clang::FunctionProtoType>(r)) {
      if (s_fn->getNumParams() != r_fn->getNumParams() ||
          s_fn->isVariadic() != r_fn->isVariadic() ||
          !TypesMatchModuloShadowRecord(s_fn->getReturnType(),
                                        r_fn->getReturnType(), shadow_decl,
                                        real_decl)) {
        return false;
      }
      for (unsigned i = 0; i < s_fn->getNumParams(); ++i) {
        if (!TypesMatchModuloShadowRecord(s_fn->getParamType(i),
                                          r_fn->getParamType(i), shadow_decl,
                                          real_decl)) {
          return false;
        }
      }
      return true;
    }
    return false;
  }
  return false;
}

// Rejects sandbox annotations and callback typedefs inside the anonymous struct
// or union members of a `SANDBOX_ANNOTATE_STRUCT` shadow declaration. The
// generator only reads them on named fields, so it would silently ignore them
// here. The callback check is the same as for named shadow fields. Members that
// the shadow omits are not checked, like omitted named fields.
absl::Status CheckNoAnnotatedAnonymousRecordFields(
    const clang::RecordDecl& record, absl::string_view outer_name) {
  for (const clang::FieldDecl* field : record.fields()) {
    const clang::RecordDecl* anon_rec = field->getType()->getAsRecordDecl();
    if (anon_rec == nullptr ||
        (!field->isAnonymousStructOrUnion() && !field->getName().empty())) {
      continue;
    }
    if (const clang::RecordDecl* def = anon_rec->getDefinition()) {
      anon_rec = def;
    }
    auto check_inner = [&](auto& self,
                           const clang::RecordDecl& inner) -> absl::Status {
      for (const clang::FieldDecl* inner_field : inner.fields()) {
        ABSL_ASSIGN_OR_RETURN(std::vector<SandboxAnnotation> anns,
                              GetSandboxAnnotations(inner_field));
        const clang::TypedefNameDecl* cb_td = FindCallbackTypedef(
            inner.getASTContext().getBaseElementType(inner_field->getType()));
        if (!anns.empty() || cb_td != nullptr) {
          return absl::InvalidArgumentError(absl::Substitute(
              "record $0: anonymous struct or union member '$1' cannot carry "
              "sandbox annotations or callback typedefs",
              outer_name, inner_field->getNameAsString()));
        }
        const clang::RecordDecl* nested_anon =
            inner_field->getType()->getAsRecordDecl();
        if (nested_anon != nullptr &&
            (inner_field->isAnonymousStructOrUnion() ||
             inner_field->getName().empty())) {
          if (const clang::RecordDecl* def = nested_anon->getDefinition()) {
            nested_anon = def;
          }
          ABSL_RETURN_IF_ERROR(self(self, *nested_anon));
        }
      }
      return absl::OkStatus();
    };
    ABSL_RETURN_IF_ERROR(check_inner(check_inner, *anon_rec));
  }
  return absl::OkStatus();
}

// Check that the shadow record declaration with annotations matches a real
// record declaration in a parent declaration context.
absl::Status CheckShadowRecordMatchesRealRecord(
    const clang::RecordDecl& shadow_decl,
    RecordAnnotations& record_annotations) {
  llvm::StringRef record_name = shadow_decl.getName();
  clang::ASTContext& ast_ctx = shadow_decl.getASTContext();
  clang::IdentifierInfo& id_info = ast_ctx.Idents.get(record_name);
  clang::DeclarationName dec_name(&id_info);

  const clang::RecordDecl* real_record = nullptr;
  for (const clang::DeclContext* ctx = shadow_decl.getDeclContext();
       ctx != nullptr; ctx = ctx->getParent()) {
    auto lookup_result = ctx->lookup(dec_name);
    for (clang::NamedDecl* nd : lookup_result) {
      if (const auto* rd = clang::dyn_cast<clang::RecordDecl>(nd)) {
        if (rd->getCanonicalDecl() != shadow_decl.getCanonicalDecl()) {
          real_record = rd;
          break;
        }
      }
    }
    if (real_record != nullptr) {
      break;
    }
  }

  if (real_record == nullptr) {
    return absl::NotFoundError(absl::Substitute(
        "Could not find matching real struct definition for $0",
        record_name.str()));
  }

  real_record = real_record->getDefinition();
  if (real_record == nullptr) {
    return absl::NotFoundError(absl::Substitute(
        "Real struct $0 is declared but not defined", record_name.str()));
  }

  if (shadow_decl.isUnion() != real_record->isUnion()) {
    return absl::InvalidArgumentError(absl::Substitute(
        "Tag mismatch for record $0: shadow declaration and real definition "
        "disagree on union vs struct/class",
        record_name.str()));
  }

  if (real_record->isUnion()) {
    for (const DataMemberAnnotations& member :
         record_annotations.member_annotations) {
      if (member.callback_typedef.has_value() ||
          !std::holds_alternative<std::monostate>(member.size_type) ||
          !std::holds_alternative<std::monostate>(member.lifetime) ||
          member.ptr_dir != PointerDir::kSandboxOpaque) {
        return absl::InvalidArgumentError(absl::Substitute(
            "union $0 field $1: union members only support sandbox_opaque_ptr "
            "annotations",
            record_name.str(), member.name));
      }
    }
  }

  record_annotations.name = real_record->getQualifiedNameAsString();

  auto real_it = real_record->fields().begin();
  auto real_end = real_record->fields().end();

  // It is okay to skip some fields in the shadow struct, but the ones that are
  // present should be in the same order and have matching names and types.
  for (const clang::FieldDecl* shadow_field : shadow_decl.fields()) {
    llvm::StringRef field_name = shadow_field->getName();
    if (field_name.empty()) {
      continue;
    }

    const clang::FieldDecl* matched_field = nullptr;
    for (; real_it != real_end; ++real_it) {
      if ((*real_it)->getName() == field_name) {
        matched_field = *real_it;
        ++real_it;
        break;
      }
    }

    if (matched_field == nullptr) {
      return absl::InvalidArgumentError(absl::Substitute(
          "field $0 not found in real record $1 (or is out of relative order)",
          field_name.str(), record_name.str()));
    }

    clang::QualType shadow_type = shadow_field->getType().getCanonicalType();
    clang::QualType real_type = matched_field->getType().getCanonicalType();
    if (!TypesMatchModuloShadowRecord(shadow_type, real_type, shadow_decl,
                                      *real_record)) {
      return absl::InvalidArgumentError(
          absl::Substitute("Type mismatch for field $0 in record $1: "
                           "shadow type is '$2', but real type is '$3'",
                           field_name.str(), record_name.str(),
                           shadow_type.getAsString(), real_type.getAsString()));
    }
  }

  for (const DataMemberAnnotations& member :
       record_annotations.member_annotations) {
    if (const auto* elem = std::get_if<ElemSizedBy>(&member.size_type)) {
      ABSL_RETURN_IF_ERROR(ast::ValidateStructMemberSizeExpr(
          *real_record, member.name, elem->expr));
    } else if (const auto* byte = std::get_if<ByteSizedBy>(&member.size_type)) {
      ABSL_RETURN_IF_ERROR(ast::ValidateStructMemberSizeExpr(
          *real_record, member.name, byte->expr));
    } else if (const auto* binding =
                   std::get_if<SizedByBinding>(&member.size_type)) {
      ABSL_RETURN_IF_ERROR(ast::ValidateStructMemberBinding(
          *real_record, member.name, binding->context, binding->binding_expr));
    }
  }
  return absl::OkStatus();
}

// Rejects call-site-specific annotations (`alias_ptr`, `alias_callback_return`,
// and context-binding annotations) inside a callback typedef. Because a
// callback typedef can be shared across multiple callback parameters, it may
// only contain context-independent annotations.
absl::Status CheckCallbackTypedefAnnotationsAreContextIndependent(
    absl::string_view typedef_name, absl::string_view what,
    const Annotations& annotations) {
  std::optional<absl::string_view> offender = std::visit(
      absl::Overload{
          [](const std::monostate&) -> std::optional<absl::string_view> {
            return std::nullopt;
          },
          [](const SandboxGlobalLifetime&) -> std::optional<absl::string_view> {
            return std::nullopt;
          },
          [](const MallocLifetime&) -> std::optional<absl::string_view> {
            return std::nullopt;
          },
          [](const OuterCallLifetime&) -> std::optional<absl::string_view> {
            return std::nullopt;
          },
          [](const AliasHostPtrLifetime&) -> std::optional<absl::string_view> {
            return "alias_ptr";
          },
          [](const AliasCallbackReturnLifetime&)
              -> std::optional<absl::string_view> {
            return "alias_callback_return";
          },
      },
      annotations.lifetime);
  if (!offender.has_value()) {
    if (const auto* binding =
            std::get_if<SizedByBinding>(&annotations.size_type)) {
      // A size binding reads the size stored for a context object of one call.
      offender =
          binding->is_elem_sized ? "elem_sized_by_binding" : "sized_by_binding";
    } else if (!annotations.context_bound.bind_data.empty()) {
      offender = "bind_data";
    } else if (annotations.context_bound.copy_from_and_bind.has_value()) {
      offender = "copy_from_and_bind_out_ptr";
    } else if (annotations.context_bound.retain_and_bind.has_value()) {
      offender = "retain_and_bind";
    } else if (annotations.context_bound.clear_bindings) {
      offender = "clear_bindings";
    }
  }
  if (!offender.has_value()) {
    return absl::OkStatus();
  }
  return absl::InvalidArgumentError(absl::Substitute(
      "callback typedef $0, $1: the $2 annotation describes one particular "
      "call site, so it cannot be part of a typedef that several callbacks "
      "share",
      typedef_name, what, *offender));
}

absl::Status CheckCallbackTypedefReturnAnnotations(
    absl::string_view typedef_name, clang::QualType return_type,
    const Annotations& return_annotations) {
  if (std::holds_alternative<SandboxGlobalLifetime>(
          return_annotations.lifetime)) {
    return absl::InvalidArgumentError(absl::Substitute(
        "$0: lifetime_sandbox_global is not supported on a callback typedef; "
        "use lifetime_outer_call for a buffer the callback returns",
        typedef_name));
  }
  if (std::holds_alternative<MallocLifetime>(return_annotations.lifetime)) {
    return absl::InvalidArgumentError(absl::Substitute(
        "$0: lifetime_malloc is not supported on a callback typedef; "
        "use lifetime_outer_call for a buffer the callback returns",
        typedef_name));
  }
  if (return_annotations.ptr_dir.has_value()) {
    return absl::InvalidArgumentError(absl::Substitute(
        "$0: a pointer direction annotation is not supported on a callback "
        "typedef; use lifetime_outer_call for a buffer the callback returns",
        typedef_name));
  }
  if (!return_type->isPointerType() &&
      !std::holds_alternative<std::monostate>(return_annotations.size_type)) {
    return absl::InvalidArgumentError(absl::Substitute(
        "$0: size annotations on a callback typedef are only supported when "
        "the callback returns a pointer",
        typedef_name));
  }
  if (return_type->isPointerType() && !return_type->isFunctionPointerType() &&
      !std::holds_alternative<OuterCallLifetime>(return_annotations.lifetime)) {
    return absl::InvalidArgumentError(absl::Substitute(
        "$0: callback typedef returns a pointer, which requires "
        "lifetime_outer_call to say how long the sandbox may borrow the "
        "buffer",
        typedef_name));
  }
  return absl::OkStatus();
}

}  // namespace

absl::StatusOr<Annotations> ParseAnnotations(
    absl::string_view name, const clang::FunctionDecl* func_decl) {
  return ParseReturnDeclAnnotations(name, func_decl,
                                    GetDeclaredOrRedeclReturnType(*func_decl),
                                    AnnotationSite::kFunctionReturn);
}

absl::StatusOr<Annotations> ParseAnnotations(absl::string_view name,
                                             const clang::ParmVarDecl* param) {
  return ParseParamOrPointeeAnnotations(name, param, param->getType());
}

absl::StatusOr<RecordAnnotations> ParseRecordAnnotations(
    const clang::RecordDecl& decl) {
  llvm::StringRef record_name = decl.getName();
  if (record_name.empty()) {
    return absl::InvalidArgumentError("Not expecting an empty Record name");
  }

  RecordAnnotations record_annotations;
  record_annotations.name = record_name;

  ABSL_RETURN_IF_ERROR(
      CheckNoAnnotatedAnonymousRecordFields(decl, record_name));

  for (const clang::FieldDecl* field : decl.fields()) {
    ABSL_ASSIGN_OR_RETURN(std::vector<SandboxAnnotation> annotations,
                          GetSandboxAnnotations(field));
    const clang::TypedefNameDecl* callback_typedef = FindCallbackTypedef(
        decl.getASTContext().getBaseElementType(field->getType()));
    if (callback_typedef != nullptr && field->getType()->isArrayType()) {
      return absl::InvalidArgumentError(absl::Substitute(
          "field $0: callback fields inside an array are not supported",
          field->getName().str()));
    }
    if (annotations.empty() && callback_typedef == nullptr) {
      continue;
    }

    DataMemberAnnotations member;
    member.name = field->getName();
    member.ptr_dir = std::nullopt;
    if (callback_typedef != nullptr) {
      member.callback_typedef = callback_typedef->getNameAsString();
    }
    for (const auto& ann : annotations) {
      if (ann.name == "sandbox_opaque_ptr") {
        if (!ann.args.empty()) {
          return absl::InvalidArgumentError(absl::Substitute(
              "field $0: sandbox_opaque_ptr annotation takes no arguments",
              member.name));
        }
        if (member.ptr_dir.has_value()) {
          return absl::InvalidArgumentError(absl::Substitute(
              "field $0: duplicate pointer direction annotation", member.name));
        }
        member.ptr_dir = PointerDir::kSandboxOpaque;
      } else if (ann.name == "elem_sized_by") {
        if (ann.args.size() != 1) {
          return absl::InvalidArgumentError(absl::Substitute(
              "field $0: elem_sized_by annotation requires a size expression",
              member.name));
        }
        if (!std::holds_alternative<std::monostate>(member.size_type)) {
          return absl::InvalidArgumentError(absl::Substitute(
              "field $0: duplicate size annotation", member.name));
        }
        member.size_type = ElemSizedBy{ann.args[0]};
      } else if (ann.name == "byte_sized_by") {
        if (ann.args.size() != 1) {
          return absl::InvalidArgumentError(absl::Substitute(
              "field $0: byte_sized_by annotation requires a size expression",
              member.name));
        }
        if (!std::holds_alternative<std::monostate>(member.size_type)) {
          return absl::InvalidArgumentError(absl::Substitute(
              "field $0: duplicate size annotation", member.name));
        }
        member.size_type = ByteSizedBy{ann.args[0]};
      } else if (ann.name == "null_terminated") {
        if (!ann.args.empty()) {
          return absl::InvalidArgumentError(absl::Substitute(
              "field $0: null_terminated annotation takes no arguments",
              member.name));
        }
        if (!std::holds_alternative<std::monostate>(member.size_type)) {
          return absl::InvalidArgumentError(absl::Substitute(
              "field $0: duplicate size annotation", member.name));
        }
        member.size_type = NullTerminated{};
      } else if (ann.name == "sized_by_binding") {
        if (ann.args.size() != 2) {
          return absl::InvalidArgumentError(absl::Substitute(
              "field $0: sized_by_binding annotation requires two arguments",
              member.name));
        }
        if (!std::holds_alternative<std::monostate>(member.size_type)) {
          return absl::InvalidArgumentError(absl::Substitute(
              "field $0: duplicate size annotation", member.name));
        }
        member.size_type =
            SizedByBinding{StripQuotes(ann.args[0]), StripQuotes(ann.args[1]),
                           /*is_elem_sized=*/false};
      } else if (ann.name == "elem_sized_by_binding") {
        if (ann.args.size() != 2) {
          return absl::InvalidArgumentError(
              absl::Substitute("field $0: elem_sized_by_binding annotation "
                               "requires two arguments",
                               member.name));
        }
        if (!std::holds_alternative<std::monostate>(member.size_type)) {
          return absl::InvalidArgumentError(absl::Substitute(
              "field $0: duplicate size annotation", member.name));
        }
        member.size_type =
            SizedByBinding{StripQuotes(ann.args[0]), StripQuotes(ann.args[1]),
                           /*is_elem_sized=*/true};
      } else if (ann.name == "lifetime_malloc") {
        if (!ann.args.empty()) {
          return absl::InvalidArgumentError(absl::Substitute(
              "field $0: lifetime_malloc annotation takes no arguments",
              member.name));
        }
        if (!std::holds_alternative<std::monostate>(member.lifetime)) {
          return absl::InvalidArgumentError(absl::Substitute(
              "field $0: duplicate lifetime annotation", member.name));
        }
        member.lifetime = MallocLifetime{};
      } else {
        return absl::InvalidArgumentError(absl::Substitute(
            "field $0: annotation $1 is not supported for record members",
            member.name, ann.name));
      }
    }

    if (member.callback_typedef.has_value()) {
      if (member.ptr_dir.has_value() ||
          !std::holds_alternative<std::monostate>(member.lifetime) ||
          !std::holds_alternative<std::monostate>(member.size_type)) {
        return absl::InvalidArgumentError(absl::Substitute(
            "field $0: callback typedef $1 is the sole source of this "
            "callback's annotations, so no other sandbox annotation may be "
            "written on the field",
            member.name, *member.callback_typedef));
      }
    }

    // The host reads the binding context of a `lifetime_malloc` member from
    // sandboxee-written struct fields after the call. An `out_ptr` struct has
    // no trusted pre-call value to pin the key to.
    if (std::holds_alternative<MallocLifetime>(member.lifetime) &&
        std::holds_alternative<SizedByBinding>(member.size_type)) {
      return absl::InvalidArgumentError(absl::Substitute(
          "field $0: lifetime_malloc on a record member cannot be combined "
          "with sized_by_binding or elem_sized_by_binding, because the "
          "binding context would come from sandboxee-written fields",
          member.name));
    }

    if (std::holds_alternative<MallocLifetime>(member.lifetime) &&
        (member.ptr_dir.has_value() ||
         std::holds_alternative<std::monostate>(member.size_type))) {
      return absl::InvalidArgumentError(absl::Substitute(
          "field $0: lifetime_malloc on a record member requires a size "
          "annotation and cannot be combined with sandbox_opaque_ptr",
          member.name));
    }

    // We only expect ptr_dir to be kSandboxOpaque, if specified at all.
    if (member.ptr_dir.has_value() &&
        member.ptr_dir != PointerDir::kSandboxOpaque) {
      return absl::InvalidArgumentError(absl::Substitute(
          "field $0: only no pointer direction, or kSandboxOpaque, is supported"
          " for record members",
          member.name));
    }

    if (decl.isUnion() &&
        (member.callback_typedef.has_value() ||
         !std::holds_alternative<std::monostate>(member.size_type) ||
         !std::holds_alternative<std::monostate>(member.lifetime) ||
         member.ptr_dir != PointerDir::kSandboxOpaque)) {
      return absl::InvalidArgumentError(absl::Substitute(
          "union $0 field $1: union members only support sandbox_opaque_ptr "
          "annotations",
          record_name.str(), member.name));
    }

    record_annotations.member_annotations.push_back(std::move(member));
  }

  if (record_annotations.member_annotations.empty()) {
    return absl::InvalidArgumentError(absl::Substitute(
        "No sandbox annotations found for record $0", record_name.str()));
  }

  ABSL_RETURN_IF_ERROR(
      CheckShadowRecordMatchesRealRecord(decl, record_annotations));

  return record_annotations;
}

absl::StatusOr<CallbackTypedef> ParseCallbackTypedef(
    const clang::TypedefNameDecl& decl) {
  llvm::StringRef typedef_name = decl.getName();
  if (typedef_name.empty()) {
    return absl::InvalidArgumentError("Not expecting an empty typedef name");
  }

  const clang::FunctionProtoType* proto = GetCallbackTypedefProto(decl);
  if (proto == nullptr) {
    return absl::InvalidArgumentError(absl::Substitute(
        "typedef $0 is not a function pointer or function type",
        typedef_name.str()));
  }
  ABSL_ASSIGN_OR_RETURN(
      std::vector<ast::ExtractedParam> extracted_params,
      ast::ExtractFunctionProtoParams(
          decl.getTypeSourceInfo(),
          absl::StrCat("callback typedef ", typedef_name.str())));

  CallbackTypedef cb_typedef;
  cb_typedef.name = typedef_name;
  cb_typedef.canonical_type =
      clang::QualType(proto, 0).getCanonicalType().getAsString();
  cb_typedef.has_annotations = HasSandboxAnnotations(decl);

  ABSL_ASSIGN_OR_RETURN(
      cb_typedef.return_annotations,
      ParseReturnDeclAnnotations(typedef_name, &decl, proto->getReturnType(),
                                 AnnotationSite::kCallbackTypedefReturn));
  cb_typedef.idempotent = cb_typedef.return_annotations.callback_idempotent;
  ABSL_RETURN_IF_ERROR(CheckCallbackTypedefAnnotationsAreContextIndependent(
      typedef_name, "return value", cb_typedef.return_annotations));
  ABSL_RETURN_IF_ERROR(CheckCallbackTypedefReturnAnnotations(
      typedef_name, proto->getReturnType().getCanonicalType(),
      cb_typedef.return_annotations));

  cb_typedef.params.reserve(extracted_params.size());
  for (auto& extracted : extracted_params) {
    ABSL_ASSIGN_OR_RETURN(Annotations param_annotations,
                          ParseAnnotations(extracted.name, extracted.decl));
    if (!param_annotations.pointee_contract.has_value()) {
      if (const clang::TypedefNameDecl* pt_td =
              FindPointeeTypedef(extracted.decl->getType());
          pt_td != nullptr && HasSandboxAnnotations(*pt_td)) {
        param_annotations.pointee_contract = pt_td->getNameAsString();
      }
    }
    ABSL_RETURN_IF_ERROR(CheckCallbackTypedefAnnotationsAreContextIndependent(
        typedef_name, absl::StrCat("parameter ", extracted.name),
        param_annotations));
    cb_typedef.params.push_back(CallbackTypedefParam{
        .name = std::move(extracted.name),
        .annotations = std::move(param_annotations),
    });
  }
  return cb_typedef;
}

absl::StatusOr<PointeeContract> ParsePointeeContract(
    const clang::TypedefNameDecl& decl) {
  llvm::StringRef contract_name = decl.getName();
  if (contract_name.empty()) {
    return absl::InvalidArgumentError(
        "Not expecting an empty pointee typedef name");
  }
  clang::QualType underlying = decl.getUnderlyingType();
  if (!underlying->isPointerType() ||
      GetCallbackTypedefProto(decl) != nullptr) {
    return absl::InvalidArgumentError(absl::Substitute(
        "pointee typedef $0 must declare a pointer type, got '$1'",
        contract_name.str(), underlying.getAsString()));
  }

  PointeeContract contract;
  contract.name = contract_name;
  contract.canonical_type =
      underlying.getCanonicalType().getUnqualifiedType().getAsString();

  ABSL_ASSIGN_OR_RETURN(
      contract.annotations,
      ParseParamOrPointeeAnnotations(contract_name, &decl, underlying));
  if (!contract.annotations.ptr_dir.has_value()) {
    return absl::InvalidArgumentError(absl::Substitute(
        "pointee typedef $0 with type '$1': missing pointer direction "
        "annotation",
        contract_name.str(), underlying.getAsString()));
  }
  if (!contract.annotations.struct_sync.empty() ||
      contract.annotations.shallow_struct_sync) {
    return absl::InvalidArgumentError(absl::Substitute(
        "pointee typedef $0: struct_sync is not supported on a pointee "
        "typedef",
        contract_name.str()));
  }
  if (const clang::TypedefNameDecl* inner_td = FindPointeeTypedef(underlying)) {
    contract.annotations.pointee_contract = inner_td->getNameAsString();
  }
  return contract;
}

std::string NormalizeScopedIdentifierArg(absl::string_view raw) {
  absl::string_view trimmed = absl::StripAsciiWhitespace(raw);
  absl::ConsumePrefix(&trimmed, "::");
  return std::string(absl::StripAsciiWhitespace(trimmed));
}

}  // namespace sapi
