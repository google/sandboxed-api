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

#include "sandboxed_api/tools/clang_generator/sandboxed_library_emitter.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/string_view.h"
#include "absl/strings/substitute.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Mangle.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "clang/AST/TypeLoc.h"
#include "clang/Basic/LLVM.h"
#include "clang/Basic/SourceLocation.h"
#include "clang/Basic/SourceManager.h"
#include "llvm/Support/Casting.h"
#include "sandboxed_api/tools/clang_generator/annotations.h"
#include "sandboxed_api/tools/clang_generator/arg_converter.h"
#include "sandboxed_api/tools/clang_generator/ast_utils.h"
#include "sandboxed_api/tools/clang_generator/codegen.h"
#include "sandboxed_api/tools/clang_generator/diagnostics.h"
#include "sandboxed_api/tools/clang_generator/generator.h"
#include "sandboxed_api/tools/clang_generator/ir.h"

namespace sapi {
namespace {

bool DeclCarriesDirectSandboxAttr(const clang::Decl& decl) {
  for (const clang::Attr* attr : decl.attrs()) {
    const auto* ann_attr = llvm::dyn_cast<clang::AnnotateAttr>(attr);
    if (ann_attr != nullptr && !ann_attr->isInherited() &&
        ann_attr->getAnnotation() == "sandbox") {
      return true;
    }
  }
  return false;
}

bool TypedefHasSandboxAnnotationsInTU(const clang::TypedefNameDecl& td) {
  for (const clang::TypedefNameDecl* redecl : td.redecls()) {
    if (HasSandboxAnnotations(*redecl)) {
      return true;
    }
  }
  return false;
}

// Returns true if `td` is annotated in the active translation unit, or an
// earlier one registered it with annotations, like `ConvertFunctionToIR` does.
// A typedef that the first input file annotates has no annotations in the AST
// of a later input file.
bool IsAnnotatedTypedef(const clang::TypedefNameDecl& td,
                        const ir::Library& library) {
  if (TypedefHasSandboxAnnotationsInTU(td)) {
    return true;
  }
  const std::string name = td.getNameAsString();
  if (library.pointee_contracts.contains(name)) {
    return true;
  }
  auto it = library.callback_typedefs.find(name);
  return it != library.callback_typedefs.end() && it->second.has_annotations;
}

bool SingleDeclHasDirectSandboxAnnotations(const clang::FunctionDecl& decl) {
  if (DeclCarriesDirectSandboxAttr(decl)) {
    return true;
  }
  if (const clang::TypedefNameDecl* ret_td =
          FindCallbackTypedef(decl.getReturnType());
      ret_td != nullptr && TypedefHasSandboxAnnotationsInTU(*ret_td)) {
    return true;
  }
  for (const clang::ParmVarDecl* param : decl.parameters()) {
    if (DeclCarriesDirectSandboxAttr(*param)) {
      return true;
    }
    if (const clang::TypedefNameDecl* pt_td =
            FindPointeeTypedef(param->getType());
        pt_td != nullptr && TypedefHasSandboxAnnotationsInTU(*pt_td)) {
      return true;
    }
    if (const clang::TypedefNameDecl* cb_td =
            FindCallbackTypedef(param->getType());
        cb_td != nullptr && TypedefHasSandboxAnnotationsInTU(*cb_td)) {
      return true;
    }
    if (std::optional<clang::FunctionProtoTypeLoc> ftl =
            ast::GetFunctionProtoTypeLoc(param->getTypeSourceInfo());
        ftl.has_value()) {
      for (unsigned i = 0; i < ftl->getNumParams(); ++i) {
        const clang::ParmVarDecl* cb_p = ftl->getParam(i);
        if (cb_p == nullptr) {
          continue;
        }
        if (DeclCarriesDirectSandboxAttr(*cb_p)) {
          return true;
        }
        if (const clang::TypedefNameDecl* pt_td =
                FindPointeeTypedef(cb_p->getType());
            pt_td != nullptr && TypedefHasSandboxAnnotationsInTU(*pt_td)) {
          return true;
        }
        if (const clang::TypedefNameDecl* cb_td =
                FindCallbackTypedef(cb_p->getType());
            cb_td != nullptr && TypedefHasSandboxAnnotationsInTU(*cb_td)) {
          return true;
        }
      }
    }
  }
  return false;
}

// Returns the redeclarations of `decl` (starting with `decl` itself) that carry
// direct sandbox annotations and that the active translation unit has not
// processed yet, for example a header declaration that
// `--sapi_limit_scan_depth` skips or a forward-declared thunk.
std::vector<const clang::FunctionDecl*> FindUnprocessedAnnotatedRedecls(
    const clang::FunctionDecl& decl,
    const absl::flat_hash_set<const clang::FunctionDecl*>& processed_decls) {
  std::vector<const clang::FunctionDecl*> annotated_redecls;
  for (const clang::FunctionDecl* redecl : decl.redecls()) {
    if (!processed_decls.contains(redecl) &&
        SingleDeclHasDirectSandboxAnnotations(*redecl)) {
      annotated_redecls.push_back(redecl);
    }
  }
  return annotated_redecls;
}

// Returns true if the type of `param` is an inline callback prototype (not a
// callback typedef) with a parameter that carries a non-inherited sandbox
// attribute.
bool InlineCallbackCarriesSandboxAttrs(const clang::ParmVarDecl& param) {
  // `GetFunctionProtoTypeLoc` follows a callback typedef to its most recent
  // (possibly annotated) declaration, so skip typedefs.
  if (FindCallbackTypedef(param.getType()) != nullptr) {
    return false;
  }
  std::optional<clang::FunctionProtoTypeLoc> ftl =
      ast::GetFunctionProtoTypeLoc(param.getTypeSourceInfo());
  if (!ftl.has_value()) {
    return false;
  }
  for (unsigned i = 0; i < ftl->getNumParams(); ++i) {
    const clang::ParmVarDecl* cb_p = ftl->getParam(i);
    if (cb_p != nullptr && DeclCarriesDirectSandboxAttr(*cb_p)) {
      return true;
    }
  }
  return false;
}

// Returns true if `decl` itself carries a non-inherited sandbox attribute on
// the function, on a parameter, or on a parameter of an inline callback type.
// Unlike `SingleDeclHasDirectSandboxAnnotations`, this ignores annotated
// typedefs that `decl` only names, because typedef annotations apply to all
// declarations that name the typedef.
bool SingleDeclCarriesSandboxAttrs(const clang::FunctionDecl& decl) {
  if (DeclCarriesDirectSandboxAttr(decl)) {
    return true;
  }
  for (const clang::ParmVarDecl* param : decl.parameters()) {
    if (DeclCarriesDirectSandboxAttr(*param) ||
        InlineCallbackCarriesSandboxAttrs(*param)) {
      return true;
    }
  }
  return false;
}

// Returns the names of the annotated callback and pointee typedefs that `decl`
// names, keyed by their position in the signature: "r" for the return type,
// "<i>" for parameter `i`, and "<i>.<j>" for parameter `j` of the inline
// callback type of parameter `i`. An inline callback prototype that carries
// sandbox annotations (own attributes or annotated typedefs) takes the place of
// a callback typedef name at "<i>". See `IsAnnotatedTypedef`.
absl::flat_hash_map<std::string, std::string> AnnotatedTypedefsByPosition(
    const clang::FunctionDecl& decl, const ir::Library& library) {
  absl::flat_hash_map<std::string, std::string> typedefs;
  // Records the annotated typedef that `type` names at `position`. Returns
  // false if `type` names no annotated typedef.
  auto add = [&typedefs, &library](std::string position, clang::QualType type) {
    const clang::TypedefNameDecl* td = FindCallbackTypedef(type);
    if (td == nullptr) {
      td = FindPointeeTypedef(type);
    }
    if (td == nullptr || !IsAnnotatedTypedef(*td, library)) {
      return false;
    }
    typedefs.emplace(std::move(position), td->getQualifiedNameAsString());
    return true;
  };
  add("r", decl.getReturnType());
  for (unsigned i = 0; i < decl.getNumParams(); ++i) {
    const clang::ParmVarDecl* param = decl.getParamDecl(i);
    add(absl::StrCat(i), param->getType());
    // `GetFunctionProtoTypeLoc` follows a callback typedef, which `add` already
    // recorded, so only inspect inline prototypes here.
    if (FindCallbackTypedef(param->getType()) != nullptr) {
      continue;
    }
    std::optional<clang::FunctionProtoTypeLoc> ftl =
        ast::GetFunctionProtoTypeLoc(param->getTypeSourceInfo());
    if (!ftl.has_value()) {
      continue;
    }
    bool annotated_callback = InlineCallbackCarriesSandboxAttrs(*param);
    for (unsigned j = 0; j < ftl->getNumParams(); ++j) {
      if (const clang::ParmVarDecl* cb_p = ftl->getParam(j);
          cb_p != nullptr && add(absl::StrCat(i, ".", j), cb_p->getType())) {
        annotated_callback = true;
      }
    }
    if (annotated_callback) {
      typedefs.emplace(absl::StrCat(i), "<annotated inline callback>");
    }
  }
  return typedefs;
}

// Returns the declaration to build the IR of a function from: `decl` if it
// carries own sandbox attributes, otherwise the first of `annotated_redecls`
// that does. `ConvertFunctionToIR` takes no outer parameter attributes from
// other redeclarations, so an unannotated library header declaration that only
// names an annotated typedef must not win over the annotated declaration.
const clang::FunctionDecl* SelectIrDecl(
    const clang::FunctionDecl* decl,
    const std::vector<const clang::FunctionDecl*>& annotated_redecls) {
  if (SingleDeclCarriesSandboxAttrs(*decl)) {
    return decl;
  }
  for (const clang::FunctionDecl* redecl : annotated_redecls) {
    if (SingleDeclCarriesSandboxAttrs(*redecl)) {
      return redecl;
    }
  }
  if (!SingleDeclHasDirectSandboxAnnotations(*decl) &&
      !annotated_redecls.empty()) {
    return annotated_redecls.front();
  }
  return decl;
}

// Checks that a function is annotated in one place, for its declarations in
// the active translation unit (all annotations are in the first input file).
// - At most one declaration carries own sandbox attributes. Clang does not
//   merge the sandbox attributes of other declarations into a declaration or
//   parameter that has own ones, so annotations on two declarations would
//   split up.
// - The other declarations, for example library header declarations, may only
//   name annotated typedefs that the annotated declaration names. For a
//   parameter that names an annotated typedef only in another declaration,
//   `ConvertFunctionToIR` takes the parameter of that declaration, which
//   inherits only the first sandbox attribute.
// - All declarations must name the same annotated typedef at each position.
absl::Status CheckAnnotatedOnce(const clang::FunctionDecl& decl,
                                const ir::Library& library) {
  const std::string func_name = decl.getNameAsString();
  const clang::FunctionDecl* annotated = nullptr;
  for (const clang::FunctionDecl* redecl : decl.redecls()) {
    if (!SingleDeclCarriesSandboxAttrs(*redecl)) {
      continue;
    }
    if (annotated != nullptr) {
      return absl::InvalidArgumentError(absl::Substitute(
          "Function $0 has sandbox annotations on two declarations; annotate "
          "it in one place",
          func_name));
    }
    annotated = redecl;
  }
  absl::flat_hash_map<std::string, std::string> annotated_typedefs;
  if (annotated != nullptr) {
    annotated_typedefs = AnnotatedTypedefsByPosition(*annotated, library);
  }
  absl::flat_hash_map<std::string, std::string> typedef_names;
  for (const clang::FunctionDecl* redecl : decl.redecls()) {
    for (const auto& [position, name] :
         AnnotatedTypedefsByPosition(*redecl, library)) {
      auto [it, inserted] = typedef_names.try_emplace(position, name);
      if (!inserted && it->second != name) {
        return absl::InvalidArgumentError(absl::Substitute(
            "Function $0 names different annotated typedefs, or an annotated "
            "typedef and an annotated inline callback, at the same position "
            "in two declarations; annotate it in one place",
            func_name));
      }
      if (annotated != nullptr && !annotated_typedefs.contains(position)) {
        return absl::InvalidArgumentError(absl::Substitute(
            "Function $0 has a declaration that names an annotated typedef "
            "which its annotated declaration does not name; name the typedef "
            "in the annotated declaration",
            func_name));
      }
    }
  }
  return absl::OkStatus();
}

constexpr absl::string_view kThunkTargetPlaceholder =
    "__sapi_thunk_target_symbol_placeholder__";

}  // namespace

absl::Status SandboxedLibraryEmitter::CheckInFirstInputFile(
    const clang::Decl& annotated_decl) const {
  const clang::SourceManager& source_manager =
      annotated_decl.getASTContext().getSourceManager();
  auto check = [&](clang::SourceLocation loc) -> absl::Status {
    loc = source_manager.getExpansionLoc(loc);
    if (in_first_input_file_ && source_manager.isWrittenInMainFile(loc)) {
      return absl::OkStatus();
    }
    return MakeStatusWithDiagnostic(
        loc, absl::StatusCode::kInvalidArgument,
        "sandbox annotations must be in the first input file (the annotation "
        "file); later input files and headers must not contain any");
  };
  ABSL_RETURN_IF_ERROR(check(annotated_decl.getLocation()));
  // An included file can supply the attributes of a declaration in the first
  // input file, so also check where each own sandbox attribute is written.
  for (const auto* attr :
       annotated_decl.specific_attrs<clang::AnnotateAttr>()) {
    if (!attr->isInherited() && attr->getAnnotation() == "sandbox") {
      ABSL_RETURN_IF_ERROR(check(attr->getLocation()));
    }
  }
  return absl::OkStatus();
}

absl::Status SandboxedLibraryEmitter::CheckAnnotatedTypedefsAcrossTUs(
    const clang::FunctionDecl& decl, const std::string& linkage_name) {
  auto [recorded_it, first] =
      annotated_typedefs_by_func_.try_emplace(linkage_name);
  absl::flat_hash_map<std::string, std::string>& recorded = recorded_it->second;
  for (const clang::FunctionDecl* redecl : decl.redecls()) {
    const absl::flat_hash_map<std::string, std::string> typedefs =
        AnnotatedTypedefsByPosition(*redecl, library_ir_);
    if (first) {
      // `CheckAnnotatedOnce` checks that these declarations agree.
      recorded.insert(typedefs.begin(), typedefs.end());
      continue;
    }
    for (const auto& [position, name] : typedefs) {
      if (auto it = recorded.find(position);
          it == recorded.end() || it->second != name) {
        return MakeStatusWithDiagnostic(
            redecl->getLocation(), absl::StatusCode::kInvalidArgument,
            absl::Substitute(
                "Function $0 names $1 at a position where its declarations in "
                "an earlier input file name a different annotated typedef or "
                "none; name the same annotated typedefs in all declarations",
                decl.getNameAsString(), name));
      }
    }
  }
  return absl::OkStatus();
}

bool SandboxedLibraryEmitter::HasMatchingPendingHostThunk(
    absl::string_view linkage_name) const {
  // Match only the linkage name that `PostParseAllFiles()` resolves via
  // `FindFunction()`. Matching unqualified or qualified C++ names would let
  // same-named C++ functions skip annotation checks and keep placeholder
  // `VoidParam` entries without an attached host thunk.
  for (const PendingThunkOverride& p : pending_thunks_) {
    if (!p.is_host) {
      continue;
    }
    if (linkage_name == p.normalized_target_name ||
        linkage_name == p.raw_target_name) {
      return true;
    }
  }
  return false;
}

absl::Status SandboxedLibraryEmitter::AddFunction(clang::FunctionDecl* decl) {
  constexpr absl::string_view kSandboxAnnotationPrefix = "sandbox_annotation_";
  // Guard `getName()` with `getIdentifier() != nullptr` because
  // `NamedDecl::getName()` asserts that the declaration name is a simple
  // identifier (which fails on C++ `operator` overloads).
  if (decl->getIdentifier() != nullptr &&
      decl->getName().starts_with(kSandboxAnnotationPrefix)) {
    return ParseAnnotationWrapperFunc(*decl);
  }
  // Record callback typedef references before filtering out ignored functions
  // so that a typedef referenced only by an ignored function is not reported as
  // unused. Walk all redeclarations because the first declaration in the
  // translation unit (from the library header) may spell out a raw function
  // pointer while a later redeclaration attaches the callback typedef.
  auto record_pointee_use = [&](const clang::ParmVarDecl* p) {
    if (p == nullptr) {
      return;
    }
    if (const clang::TypedefNameDecl* pt_td =
            FindPointeeTypedef(p->getType())) {
      used_pointee_contracts_.insert(pt_td->getNameAsString());
    }
  };
  for (const clang::FunctionDecl* redecl : decl->redecls()) {
    if (const clang::TypedefNameDecl* td =
            FindCallbackTypedef(redecl->getReturnType())) {
      referenced_callback_typedefs_.insert(td->getNameAsString());
    }
    for (const clang::ParmVarDecl* param : redecl->parameters()) {
      if (const clang::TypedefNameDecl* td =
              FindCallbackTypedef(param->getType())) {
        referenced_callback_typedefs_.insert(td->getNameAsString());
      } else {
        record_pointee_use(param);
        if (std::optional<clang::FunctionProtoTypeLoc> ftl =
                ast::GetFunctionProtoTypeLoc(param->getTypeSourceInfo());
            ftl.has_value()) {
          for (unsigned i = 0; i < ftl->getNumParams(); ++i) {
            record_pointee_use(ftl->getParam(i));
          }
        }
      }
    }
  }

  std::string func_name = decl->getNameAsString();
  std::string func_type = decl->getType().getCanonicalType().getAsString();

  bool has_unsupported_annotation = false;
  bool is_inlined = false;
  // Clang merges attributes only into later redeclarations. Thus, collect the
  // thunk annotations of all redeclarations, because the annotation of a later
  // one (for example a definition after the declaration) is not visible on
  // `decl`.
  std::vector<SandboxAnnotation> thunk_annotations;
  for (const clang::FunctionDecl* redecl : decl->redecls()) {
    if (redecl->isInlined()) {
      is_inlined = true;
    }
    ABSL_ASSIGN_OR_RETURN(std::vector<SandboxAnnotation> redecl_annotations,
                          GetSandboxAnnotations(redecl));
    for (SandboxAnnotation& ann : redecl_annotations) {
      if (ann.name == "unsupported") {
        has_unsupported_annotation = true;
      } else if (ann.name == "host_thunk" || ann.name == "sandboxee_thunk") {
        thunk_annotations.push_back(std::move(ann));
      }
    }
  }

  bool is_host_thunk = false;
  bool is_sandboxee_thunk = false;
  std::optional<std::string> host_thunk_target;
  std::optional<std::string> sandboxee_thunk_target;
  std::optional<PendingThunkOverride> local_host_pending;
  std::optional<PendingThunkOverride> local_sb_pending;
  const clang::FunctionDecl* thunk_body_decl = decl;
  for (const auto& ann : thunk_annotations) {
    if (ann.name == "host_thunk") {
      if (ann.args.empty()) {
        return absl::NotFoundError(
            "Host thunk does not specify the function name.");
      }
      // Take the thunk body from the definition, also when it is in a header
      // that `--sapi_limit_scan_depth` does not visit. Other declarations of
      // the thunk take the duplicate checks below. Without a definition there
      // is no body to emit.
      thunk_body_decl = decl->getDefinition();
      if (thunk_body_decl == nullptr) {
        return absl::InvalidArgumentError(absl::Substitute(
            "Host thunk $0 has no definition in this translation unit; define "
            "each thunk in the file that declares it",
            func_name));
      }
      std::string normalized_target = NormalizeScopedIdentifierArg(ann.args[0]);
      if (host_thunk_target.has_value() &&
          *host_thunk_target != normalized_target) {
        return absl::InvalidArgumentError(absl::Substitute(
            "Host thunk $0 specifies conflicting target functions", func_name));
      }
      ABSL_ASSIGN_OR_RETURN(
          std::string body_tmpl,
          ast::GetThunkSource(thunk_body_decl, kThunkTargetPlaceholder));
      local_host_pending = PendingThunkOverride{
          .is_host = true,
          .raw_target_name = ann.args[0],
          .normalized_target_name = normalized_target,
          .thunk_func_name = func_name,
          .body_or_template = std::move(body_tmpl),
          .declaration = ast::GetFunctionDeclaration(thunk_body_decl),
      };
      host_thunk_target = std::move(normalized_target);
      is_host_thunk = true;
    } else if (ann.name == "sandboxee_thunk") {
      if (ann.args.empty()) {
        return absl::NotFoundError(
            "Sandboxee thunk does not specify the function name.");
      }
      thunk_body_decl = decl->getDefinition();
      if (thunk_body_decl == nullptr) {
        return absl::InvalidArgumentError(absl::Substitute(
            "Sandboxee thunk $0 has no definition in this translation unit; "
            "define each thunk in the file that declares it",
            func_name));
      }
      std::string normalized_target = NormalizeScopedIdentifierArg(ann.args[0]);
      if (sandboxee_thunk_target.has_value() &&
          *sandboxee_thunk_target != normalized_target) {
        return absl::InvalidArgumentError(absl::Substitute(
            "Sandboxee thunk $0 specifies conflicting target functions",
            func_name));
      }
      ABSL_ASSIGN_OR_RETURN(std::string body,
                            ast::GetThunkSource(thunk_body_decl));
      local_sb_pending = PendingThunkOverride{
          .is_host = false,
          .raw_target_name = ann.args[0],
          .normalized_target_name = normalized_target,
          .thunk_func_name = func_name,
          .body_or_template = std::move(body),
          .declaration = ast::GetFunctionDeclaration(thunk_body_decl),
      };
      sandboxee_thunk_target = std::move(normalized_target);
      is_sandboxee_thunk = true;
    }
  }

  if (is_host_thunk && is_sandboxee_thunk) {
    return absl::InvalidArgumentError(
        absl::Substitute("Function $0 cannot be both SANDBOX_HOST_THUNK and "
                         "SANDBOX_SANDBOXEE_THUNK",
                         func_name));
  }
  if (has_unsupported_annotation && (is_host_thunk || is_sandboxee_thunk)) {
    return absl::InvalidArgumentError(absl::Substitute(
        "Function $0 cannot combine SANDBOX_UNSUPPORTED with a thunk "
        "annotation",
        func_name));
  }

  // Skip non-thunk internal-linkage (`static` / anonymous-namespace) and
  // `inline` / `constexpr` functions. They execute in the caller's translation
  // unit rather than across the sandbox link boundary: generated host and
  // sandboxee sources include the library headers, so `inline` functions
  // already have definitions in every translation unit, and internal-linkage
  // functions cannot be interposed at link time.
  if (!is_host_thunk && !is_sandboxee_thunk &&
      (is_inlined || !decl->isExternallyVisible())) {
    return absl::OkStatus();
  }

  // Non-inline external-linkage definitions in the main input file (e.g. a
  // forgotten `SANDBOX_HOST_THUNK` / `SANDBOX_SANDBOXEE_THUNK` macro or a
  // non-`static` helper) or carrying `SANDBOX_*` attributes must be rejected
  // rather than silently dropped. Only unannotated non-inline definitions in
  // included library headers are skipped.
  if (!is_host_thunk && !is_sandboxee_thunk) {
    if (const clang::FunctionDecl* def = decl->getDefinition();
        def != nullptr) {
      bool has_direct_sandbox_attrs = has_unsupported_annotation;
      for (const clang::FunctionDecl* redecl : decl->redecls()) {
        if (SingleDeclCarriesSandboxAttrs(*redecl)) {
          has_direct_sandbox_attrs = true;
          break;
        }
      }
      const clang::SourceManager& sm = decl->getASTContext().getSourceManager();
      const bool def_in_main_file =
          sm.isInMainFile(sm.getExpansionLoc(def->getLocation()));
      if (has_direct_sandbox_attrs) {
        return MakeStatusWithDiagnostic(
            def->getLocation(), absl::StatusCode::kInvalidArgument,
            absl::Substitute(
                "Non-inline function $0 has a definition body and sandbox "
                "annotations; use SANDBOX_HOST_THUNK / SANDBOX_SANDBOXEE_THUNK "
                "for thunks or declare the library function without a body.",
                func_name));
      }
      if (in_first_input_file_ && def_in_main_file) {
        return MakeStatusWithDiagnostic(
            def->getLocation(), absl::StatusCode::kInvalidArgument,
            absl::Substitute(
                "External-linkage function $0 is defined in the annotation "
                "file without SANDBOX_HOST_THUNK or SANDBOX_SANDBOXEE_THUNK; "
                "mark helpers `static` (or place them in an anonymous "
                "namespace) or add a thunk annotation.",
                func_name));
      }
      return absl::OkStatus();
    }
  }

  const std::vector<const clang::FunctionDecl*> unprocessed_annotated_redecls =
      FindUnprocessedAnnotatedRedecls(*decl, tu_processed_func_decls_);
  tu_processed_func_decls_.insert(decl);
  if (thunk_body_decl != decl) {
    tu_processed_func_decls_.insert(thunk_body_decl);
  }
  tu_processed_func_decls_.insert(unprocessed_annotated_redecls.begin(),
                                  unprocessed_annotated_redecls.end());

  // Deduplicate declarations of the same linkage symbol across the annotation
  // file and library headers. Distinct C++ overloads have distinct mangled
  // names, so only conflicting signatures for one symbol are rejected.
  std::string linkage_name =
      clang::ASTNameGenerator(decl->getASTContext()).getName(decl);
  if (linkage_name.empty()) {
    linkage_name = func_name;
  }
  ABSL_RETURN_IF_ERROR(CheckAnnotatedTypedefsAcrossTUs(*decl, linkage_name));
  if (auto [it, inserted] = used_funcs_.insert({linkage_name, func_type});
      !inserted) {
    if (it->second != func_type) {
      return absl::InvalidArgumentError(absl::Substitute(
          "Function $0 has conflicting signatures across declarations: '$1' "
          "vs '$2'",
          func_name, it->second, func_type));
    }
    if (is_host_thunk) {
      pending_thunks_.push_back(*std::move(local_host_pending));
    } else if (local_sb_pending.has_value() &&
               !unprocessed_annotated_redecls.empty()) {
      pending_thunks_.push_back(*std::move(local_sb_pending));
    }
    return absl::OkStatus();
  }
  ABSL_RETURN_IF_ERROR(CheckAnnotatedOnce(*decl, library_ir_));
  if (has_unsupported_annotation) {
    return absl::OkStatus();
  }
  if (is_host_thunk) {
    pending_thunks_.push_back(*std::move(local_host_pending));
    return absl::OkStatus();
  }

  const clang::FunctionDecl* ir_decl =
      SelectIrDecl(decl, unprocessed_annotated_redecls);
  const bool has_host_thunk =
      !is_sandboxee_thunk && HasMatchingPendingHostThunk(linkage_name);
  ir::Function ir_func;
  if (is_sandboxee_thunk) {
    ABSL_ASSIGN_OR_RETURN(
        ir_func,
        ConvertFunctionToIR(
            ir_decl, ConversionContext{
                         .record_annotations = library_ir_.record_annotations,
                         .callback_typedefs = library_ir_.callback_typedefs,
                         .pointee_contracts = library_ir_.pointee_contracts,
                     }));
    // EmitSandboxeeSrc and EmitHostSrc always emit sandboxee thunks with
    // `extern "C"` linkage, so the IR function name must stay unmangled even if
    // the annotation file did not wrap the thunk in an `extern "C"` block.
    ir_func.name = func_name;
  } else {
    ABSL_ASSIGN_OR_RETURN(
        ir_func, ConvertFunctionToIR(
                     ir_decl,
                     ConversionContext{
                         .record_annotations = library_ir_.record_annotations,
                         .callback_typedefs = library_ir_.callback_typedefs,
                         .pointee_contracts = library_ir_.pointee_contracts,
                     },
                     has_host_thunk));
  }
  auto [ir_it, ir_inserted] =
      emitted_ir_func_linkages_.emplace(ir_func.name, linkage_name);
  if (!ir_inserted && ir_it->second != linkage_name) {
    return absl::InvalidArgumentError(absl::Substitute(
        "Function $0 collides with already emitted symbol '$1'", func_name,
        ir_func.name));
  }
  if (is_sandboxee_thunk) {
    pending_thunks_.push_back(*std::move(local_sb_pending));
  }
  auto record_ir_param_typedef = [&](const ir::Parameter& p) {
    if (const auto* cb = p.As<ir::CallbackParam>();
        cb != nullptr && cb->typedef_name.has_value()) {
      used_callback_typedefs_.insert(*cb->typedef_name);
    } else if (const auto* scb = p.As<ir::SandboxeeCallbackParam>();
               scb != nullptr) {
      used_callback_typedefs_.insert(scb->typedef_name);
    }
  };
  if (ir_func.return_value.has_value()) {
    record_ir_param_typedef(*ir_func.return_value);
  }
  for (const ir::Parameter& p : ir_func.parameters) {
    record_ir_param_typedef(p);
  }
  library_ir_.functions.push_back(std::move(ir_func));
  return absl::OkStatus();
}

namespace {

// Extracts the single declaration from a `sandbox_annotation_*` wrapper
// function body (which must contain one `DeclStmt` with one `Decl`).
absl::StatusOr<const clang::Decl*> GetAnnotatedDecl(
    const clang::FunctionDecl& decl) {
  // Omit the macro-generated wrapper function name from the error message; the
  // Clang diagnostic location already points to the user's annotation macro.
  const absl::Status malformed = absl::InvalidArgumentError(
      "a sandbox annotation must contain exactly one declaration");

  const auto* body =
      llvm::dyn_cast_or_null<clang::CompoundStmt>(decl.getBody());
  if (body == nullptr || body->size() != 1) {
    return malformed;
  }
  const auto* decl_stmt = llvm::dyn_cast<clang::DeclStmt>(body->body_front());
  if (decl_stmt == nullptr || !decl_stmt->isSingleDecl() ||
      decl_stmt->getSingleDecl() == nullptr) {
    return malformed;
  }
  return decl_stmt->getSingleDecl();
}

}  // namespace

absl::Status SandboxedLibraryEmitter::ParseAnnotationWrapperFunc(
    const clang::FunctionDecl& decl) {
  ABSL_ASSIGN_OR_RETURN(const clang::Decl* annotated, GetAnnotatedDecl(decl));

  // Dispatch on the inner declaration kind.
  if (const auto* record_decl = llvm::dyn_cast<clang::RecordDecl>(annotated)) {
    return ParseRecordAnnotations(*record_decl);
  }
  return absl::InvalidArgumentError(absl::Substitute(
      "sandbox annotations are only supported on structs, but this annotates a "
      "$0 declaration",
      annotated->getDeclKindName()));
}

absl::Status SandboxedLibraryEmitter::ParseRecordAnnotations(
    const clang::RecordDecl& decl) {
  ABSL_ASSIGN_OR_RETURN(RecordAnnotations record_annotations,
                        sapi::ParseRecordAnnotations(decl));
  for (const auto& member : record_annotations.member_annotations) {
    if (member.callback_typedef.has_value()) {
      referenced_callback_typedefs_.insert(*member.callback_typedef);
      used_callback_typedefs_.insert(*member.callback_typedef);
    }
  }
  std::string name = record_annotations.name;
  if (!library_ir_.record_annotations
           .try_emplace(name, std::move(record_annotations))
           .second) {
    return absl::InvalidArgumentError(absl::Substitute(
        "record $0 has more than one SANDBOX_ANNOTATE_STRUCT", name));
  }
  return absl::OkStatus();
}

absl::Status SandboxedLibraryEmitter::AddTypedef(clang::TypedefNameDecl* decl) {
  clang::SourceManager& source_manager =
      decl->getASTContext().getSourceManager();
  clang::SourceLocation decl_start =
      source_manager.getExpansionLoc(decl->getBeginLoc());
  if (source_manager.isInSystemHeader(decl_start)) {
    return absl::OkStatus();
  }
  if (GetCallbackTypedefProto(*decl) == nullptr) {
    if (HasSandboxAnnotations(*decl) &&
        source_manager.isWrittenInMainFile(decl_start)) {
      return ParsePointeeContract(*decl);
    }
    return absl::OkStatus();
  }
  if (HasSandboxAnnotations(*decl)) {
    if (!source_manager.isWrittenInMainFile(decl_start)) {
      return absl::OkStatus();
    }
    return ParseCallbackTypedef(*decl);
  }
  if (decl != decl->getMostRecentDecl()) {
    return absl::OkStatus();
  }
  if (library_ir_.callback_typedefs.contains(decl->getNameAsString())) {
    return absl::OkStatus();
  }
  // Ignore unannotated header typedefs that are not valid callback typedefs
  // on their own; if a sandboxed function references one, `arg_converter.cc`
  // reports the error at the use site.
  if (!sapi::ParseCallbackTypedef(*decl).ok()) {
    return absl::OkStatus();
  }
  return ParseCallbackTypedef(*decl);
}

absl::Status SandboxedLibraryEmitter::ParseCallbackTypedef(
    const clang::TypedefNameDecl& decl) {
  ABSL_ASSIGN_OR_RETURN(CallbackTypedef cb_typedef,
                        sapi::ParseCallbackTypedef(decl));
  for (const auto& param : cb_typedef.params) {
    if (param.annotations.pointee_contract.has_value()) {
      used_pointee_contracts_.insert(*param.annotations.pointee_contract);
    }
  }
  std::string name = cb_typedef.name;
  auto it = library_ir_.callback_typedefs.find(name);
  if (it != library_ir_.callback_typedefs.end()) {
    if (it->second.has_annotations) {
      return absl::InvalidArgumentError(absl::Substitute(
          "callback typedef $0 is annotated more than once", name));
    }
    it->second = std::move(cb_typedef);
    std::erase_if(library_ir_.functions, [&](const ir::Function& f) {
      return f.invoker_for_typedef == name;
    });
  } else {
    it = library_ir_.callback_typedefs
             .emplace(std::move(name), std::move(cb_typedef))
             .first;
  }

  // Built here, and not once everything has been parsed, because `decl` is
  // only alive while this file's AST is. Typedefs are parsed in source
  // order, so the invokers are appended in a stable one. Not every typedef
  // has one; see ConvertCallbackTypedefToInvokerIR.
  if (absl::StatusOr<InvokerConversion> conversion =
          ConvertCallbackTypedefToInvokerIR(
              decl, it->second,
              ConversionContext{
                  .record_annotations = library_ir_.record_annotations,
                  .callback_typedefs = library_ir_.callback_typedefs,
                  .pointee_contracts = library_ir_.pointee_contracts,
              });
      conversion.ok()) {
    if (conversion->invoker.has_value()) {
      library_ir_.functions.push_back(*std::move(conversion->invoker));
    } else {
      it->second.no_reverse_reason = std::move(conversion->no_reverse_reason);
    }
  } else {
    it->second.no_reverse_reason = std::string(conversion.status().message());
  }
  return absl::OkStatus();
}

absl::Status SandboxedLibraryEmitter::ParsePointeeContract(
    const clang::TypedefNameDecl& decl) {
  ABSL_ASSIGN_OR_RETURN(PointeeContract contract,
                        sapi::ParsePointeeContract(decl));
  if (contract.annotations.pointee_contract.has_value() &&
      !library_ir_.pointee_contracts.contains(
          *contract.annotations.pointee_contract)) {
    contract.annotations.pointee_contract = std::nullopt;
  }
  std::string name = contract.name;
  auto [it, inserted] =
      library_ir_.pointee_contracts.try_emplace(name, std::move(contract));
  if (!inserted) {
    return absl::InvalidArgumentError(absl::Substitute(
        "pointee typedef $0 is annotated more than once", name));
  }
  return absl::OkStatus();
}

namespace {

// Extracts a string initializer from `decl` (such as `SANDBOX_HOST_CODE` or
// `SANDBOX_SANDBOXEE_CODE`), supporting both `char[]` string-literal
// initializers and `constexpr const char*` expressions.
absl::StatusOr<std::string> EvaluateVarString(const clang::VarDecl& decl,
                                              absl::string_view ann_name) {
  const clang::Expr* init = decl.getAnyInitializer();
  if (init != nullptr && !init->isValueDependent() &&
      !init->isTypeDependent() && !init->containsErrors()) {
    if (const auto* str_lit =
            llvm::dyn_cast<clang::StringLiteral>(init->IgnoreParenImpCasts());
        str_lit != nullptr) {
      if (str_lit->isOrdinary() || str_lit->isUTF8()) {
        return str_lit->getString().str();
      }
      return absl::InvalidArgumentError(absl::Substitute(
          "variable $0: `$1` must be initialized with an ordinary or UTF-8 "
          "string literal",
          decl.getNameAsString(), ann_name));
    }
    const clang::QualType init_type = init->getType().getCanonicalType();
    const clang::QualType char_type =
        init_type->isPointerType()
            ? init_type->getPointeeType()
            : (init_type->isArrayType()
                   ? init_type->castAsArrayTypeUnsafe()->getElementType()
                   : clang::QualType());
    if (!char_type.isNull() &&
        (char_type->isCharType() || char_type->isChar8Type())) {
      if (std::optional<std::string> str =
              init->tryEvaluateString(decl.getASTContext());
          str.has_value()) {
        return *std::move(str);
      }
    }
  }
  return absl::InvalidArgumentError(absl::Substitute(
      "variable $0: `$1` must be initialized with a string literal",
      decl.getNameAsString(), ann_name));
}

}  // namespace

absl::Status SandboxedLibraryEmitter::AddVar(clang::VarDecl* decl) {
  if (const auto* lexical_parent =
          llvm::dyn_cast<clang::FunctionDecl>(decl->getLexicalDeclContext());
      lexical_parent != nullptr && lexical_parent->getIdentifier() != nullptr &&
      lexical_parent->getName().starts_with("sandbox_annotation_")) {
    return absl::OkStatus();
  }
  ABSL_ASSIGN_OR_RETURN(std::vector<SandboxAnnotation> annotations,
                        GetSandboxAnnotations(decl));
  for (const auto& ann : annotations) {
    if (ann.name == "host_state_var") {
      // Include the trailing semicolon when capturing host state variable
      // source text.
      library_ir_.host_state_vars.push_back(
          absl::StrCat(ast::GetSourceWithoutAnnotations(decl), ";"));
    } else if (ann.name == "host_code" || ann.name == "sandboxee_code") {
      ABSL_ASSIGN_OR_RETURN(std::string code,
                            EvaluateVarString(*decl, ann.name));
      std::optional<std::string>& slot = (ann.name == "host_code")
                                             ? library_ir_.host_code
                                             : library_ir_.sandboxee_code;
      if (slot.has_value() && *slot != code) {
        return absl::InvalidArgumentError(absl::Substitute(
            "conflicting `$0` definitions across declarations", ann.name));
      }
      slot = std::move(code);
    }
  }
  return absl::OkStatus();
}

absl::Status SandboxedLibraryEmitter::PostParseAllFiles() {
  for (bool host_pass : {true, false}) {
    for (PendingThunkOverride& pending : pending_thunks_) {
      if (pending.is_host != host_pass) {
        continue;
      }
      ir::Function* ir_func =
          library_ir_.FindFunction(pending.normalized_target_name);
      if (ir_func == nullptr &&
          pending.normalized_target_name != pending.raw_target_name) {
        ir_func = library_ir_.FindFunction(pending.raw_target_name);
      }
      if (ir_func == nullptr) {
        return absl::NotFoundError(absl::Substitute(
            "Function $0 is not found, but has a $1 thunk.",
            pending.raw_target_name, pending.is_host ? "host" : "sandboxee"));
      }
      if (pending.is_host) {
        std::string body = std::move(pending.body_or_template);
        if (const size_t pos = body.find(kThunkTargetPlaceholder);
            pos != std::string::npos) {
          body.replace(pos, kThunkTargetPlaceholder.size(), ir_func->name);
        }
        ir::ThunkOverride thunk{
            .function_name = std::move(pending.thunk_func_name),
            .body = std::move(body),
            .declaration = std::move(pending.declaration),
        };
        if (ir_func->host_thunk.has_value() &&
            (ir_func->host_thunk->function_name != thunk.function_name ||
             ir_func->host_thunk->body != thunk.body ||
             ir_func->host_thunk->declaration != thunk.declaration)) {
          return absl::InvalidArgumentError(absl::Substitute(
              "Function $0 has conflicting SANDBOX_HOST_THUNK definitions",
              pending.raw_target_name));
        }
        ir_func->host_thunk = std::move(thunk);
      } else {
        ir::ThunkOverride thunk{
            .function_name = std::move(pending.thunk_func_name),
            .body = std::move(pending.body_or_template),
            .declaration = std::move(pending.declaration),
        };
        if (ir_func->sandboxee_thunk.has_value() &&
            (ir_func->sandboxee_thunk->function_name != thunk.function_name ||
             ir_func->sandboxee_thunk->body != thunk.body ||
             ir_func->sandboxee_thunk->declaration != thunk.declaration)) {
          return absl::InvalidArgumentError(absl::Substitute(
              "Function $0 has conflicting SANDBOX_SANDBOXEE_THUNK definitions",
              pending.raw_target_name));
        }
        ir_func->sandboxee_thunk = std::move(thunk);
      }
    }
  }
  pending_thunks_.clear();

  // Report any annotated callback typedefs that are never referenced by a
  // callback parameter (the synthetic invoker generated for a typedef does not
  // count as a use).
  std::vector<std::string> unused_typedefs;
  for (const auto& [name, cb_typedef] : library_ir_.callback_typedefs) {
    if (cb_typedef.has_annotations &&
        !referenced_callback_typedefs_.contains(name)) {
      unused_typedefs.push_back(name);
    }
  }
  if (!unused_typedefs.empty()) {
    std::sort(unused_typedefs.begin(), unused_typedefs.end());
    return absl::InvalidArgumentError(absl::Substitute(
        "unused callback typedefs: $0", absl::StrJoin(unused_typedefs, ", ")));
  }
  std::erase_if(library_ir_.functions, [&](const ir::Function& f) {
    return f.invoker_for_typedef.has_value() &&
           !used_callback_typedefs_.contains(*f.invoker_for_typedef);
  });
  absl::erase_if(library_ir_.callback_typedefs, [&](const auto& entry) {
    return !used_callback_typedefs_.contains(entry.first);
  });

  // Propagate `used_pointee_contracts_` transitively through nested pointee
  // typedef chains (`T***`) starting only from outer contracts actually
  // referenced by functions or callbacks.
  std::vector<std::string> worklist(used_pointee_contracts_.begin(),
                                    used_pointee_contracts_.end());
  while (!worklist.empty()) {
    std::string cur = std::move(worklist.back());
    worklist.pop_back();
    auto it = library_ir_.pointee_contracts.find(cur);
    if (it != library_ir_.pointee_contracts.end() &&
        it->second.annotations.pointee_contract.has_value()) {
      const std::string& inner = *it->second.annotations.pointee_contract;
      if (used_pointee_contracts_.insert(inner).second) {
        worklist.push_back(inner);
      }
    }
  }

  std::vector<std::string> unused_pointee_contracts;
  for (const auto& [name, _] : library_ir_.pointee_contracts) {
    if (!used_pointee_contracts_.contains(name)) {
      unused_pointee_contracts.push_back(name);
    }
  }
  if (!unused_pointee_contracts.empty()) {
    std::sort(unused_pointee_contracts.begin(), unused_pointee_contracts.end());
    return absl::InvalidArgumentError(
        absl::Substitute("unused pointee typedefs: $0",
                         absl::StrJoin(unused_pointee_contracts, ", ")));
  }

  return ValidateAndLinkLibraryIR(library_ir_);
}

SandboxedLibraryEmitter::~SandboxedLibraryEmitter() = default;

absl::StatusOr<std::string> SandboxedLibraryEmitter::EmitSandboxeeHdr(
    const GeneratorOptions& options) const {
  return sapi::EmitSandboxeeHdr(options, library_ir_, includes_);
}

absl::StatusOr<std::string> SandboxedLibraryEmitter::EmitSandboxeeSrc(
    const GeneratorOptions& options) const {
  return sapi::EmitSandboxeeSrc(options, library_ir_, includes_);
}

absl::StatusOr<std::string> SandboxedLibraryEmitter::EmitSandboxeeMain(
    const GeneratorOptions& options) const {
  return sapi::EmitSandboxeeMain(options, library_ir_);
}

absl::StatusOr<std::string> SandboxedLibraryEmitter::EmitHostSrc(
    const GeneratorOptions& options) const {
  return sapi::EmitHostSrc(options, library_ir_, includes_);
}

}  // namespace sapi
