// Copyright 2020 Google LLC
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

#include "sandboxed_api/tools/clang_generator/generator.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/btree_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/status/status.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/strings/strip.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclBase.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/Mangle.h"
#include "clang/AST/Type.h"
#include "clang/AST/TypeLoc.h"
#include "clang/Basic/Diagnostic.h"
#include "clang/Basic/FileEntry.h"
#include "clang/Basic/LLVM.h"
#include "clang/Basic/SourceLocation.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Frontend/CompilerInvocation.h"
#include "clang/Lex/Lexer.h"
#include "clang/Lex/PPCallbacks.h"
#include "clang/Lex/PreprocessorOptions.h"
#include "clang/Serialization/PCHContainerOperations.h"
#include "clang/Tooling/Tooling.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/Support/Casting.h"
#include "sandboxed_api/tools/clang_generator/annotations.h"
#include "sandboxed_api/tools/clang_generator/diagnostics.h"
#include "sandboxed_api/tools/clang_generator/emitter_base.h"
#include "sandboxed_api/tools/clang_generator/includes.h"

namespace sapi {
namespace {

// Replaces the file extension of a path name.
std::string ReplaceFileExtension(absl::string_view path,
                                 absl::string_view new_extension) {
  size_t last_slash = path.rfind('/');
  size_t pos = path.rfind('.', last_slash);
  if (pos != absl::string_view::npos && last_slash != absl::string_view::npos) {
    pos += last_slash;
  }
  return absl::StrCat(path.substr(0, pos), new_extension);
}

void ReportIfError(clang::ASTContext& context, clang::SourceLocation loc,
                   absl::Status status) {
  if (status.ok()) {
    return;
  }
  loc = GetDiagnosticLocationFromStatus(status).value_or(loc);
  clang::DiagnosticsEngine::Level level =
      absl::IsCancelled(status) ? clang::DiagnosticsEngine::Warning
                                : clang::DiagnosticsEngine::Error;
  Report(context.getDiagnostics(), loc, level, status.message());
}
}  // namespace

// IncludeRecorder is a clang preprocessor callback that records includes from
// the input files.
class IncludeRecorder : public clang::PPCallbacks {
 public:
  IncludeRecorder(std::string current_file,
                  clang::SourceManager& source_manager,
                  absl::btree_map<std::string, std::vector<IncludeInfo>>&
                      collected_includes)
      : current_file_(std::move(current_file)),
        source_manager_(source_manager),
        collected_includes_(collected_includes) {}

  // Will only record direct includes from the input file.
  void InclusionDirective(
      clang::SourceLocation hash_loc, const clang::Token& include_tok,
      clang::StringRef filename, bool is_angled,
      clang::CharSourceRange filename_range, clang::OptionalFileEntryRef file,
      clang::StringRef search_path, clang::StringRef relative_path,
#if LLVM_VERSION_MAJOR >= 19
      const clang::Module* suggested_module, bool module_imported,
#else
      const clang::Module* imported,
#endif
      clang::SrcMgr::CharacteristicKind file_type) override;

 private:
  // The input file which is currently being processed.
  std::string current_file_;

  // The source manager for the current file.
  clang::SourceManager& source_manager_;

  // Reference to the map of collected includes, owned by the BaseEmitter.
  absl::btree_map<std::string, std::vector<IncludeInfo>>& collected_includes_;
};

void IncludeRecorder::InclusionDirective(
    clang::SourceLocation hash_loc, const clang::Token& include_tok,
    clang::StringRef filename, bool is_angled,
    clang::CharSourceRange filename_range, clang::OptionalFileEntryRef file,
    clang::StringRef search_path, clang::StringRef relative_path,
#if LLVM_VERSION_MAJOR >= 19
    const clang::Module* suggested_module, bool module_imported,
#else
    const clang::Module* imported,
#endif
    clang::SrcMgr::CharacteristicKind file_type) {

  // Filter out includes which are not directly included from the input files
  // and remove includes which have a path component (e.g. <foo/bar>).
  // TODO b/402670257 - Handle cases where a path component is present.
  if (current_file_ ==
          RemoveHashLocationMarker(hash_loc.printToString(source_manager_)) &&
      !relative_path.contains("/")) {
    // file is of type OptionalFileEntryRef, ensure it has a value, otherwise
    // skip the include.
    if (!file.has_value()) {
      return;
    }
    collected_includes_[current_file_].push_back({
        .include = filename.str(),
        .file = *file,
        .is_angled = is_angled,
        .is_system_header = (file_type == clang::SrcMgr::C_System),
    });
  }
}

std::string GetOutputFilename(absl::string_view source_file) {
  return ReplaceFileExtension(source_file, ".sapi.h");
}

// Called during HandleTranslationUnit
bool GeneratorASTVisitor::VisitDecl(clang::Decl* decl) {
  if (!options_.sandboxed_library_gen) {
    return true;
  }
  // A `SANDBOX_ANNOTATE_*` wrapper is an annotation even without a sandbox
  // attribute, for example for a struct with callback typedef fields only.
  if (const auto* func = llvm::dyn_cast<clang::FunctionDecl>(decl);
      func != nullptr && func->getIdentifier() != nullptr &&
      func->getName().starts_with("sandbox_annotation_")) {
    annotated_decls_.push_back(decl);
    return true;
  }
  for (const auto* attr : decl->specific_attrs<clang::AnnotateAttr>()) {
    if (!attr->isInherited() && attr->getAnnotation() == "sandbox") {
      annotated_decls_.push_back(decl);
      break;
    }
  }
  return true;
}

bool GeneratorASTVisitor::VisitTypeDecl(clang::TypeDecl* decl) {
  type_collector_.RecordOrderedTypeDeclarations(decl);
  if (auto* typedef_decl = llvm::dyn_cast<clang::TypedefNameDecl>(decl)) {
    typedefs_.push_back(typedef_decl);
  }
  return true;
}

void GeneratorASTVisitor::CollectFunctionTypes(
    const clang::FunctionDecl* decl) {
  type_collector_.CollectRelatedTypes(decl->getDeclaredReturnType());
  for (const clang::ParmVarDecl* param : decl->parameters()) {
    type_collector_.CollectRelatedTypes(param->getType());
  }
}

bool GeneratorASTVisitor::VisitFunctionDecl(clang::FunctionDecl* decl) {
  // Deduction guides inherit from `FunctionDecl` and non-template guides are
  // neither class members nor templated, but they have no runtime symbol and
  // cannot be mangled by `ASTNameGenerator`.
  if (decl->isCXXClassMember() ||                     // Skip classes
      decl->isTemplated() ||                          // Skip function templates
      llvm::isa<clang::CXXDeductionGuideDecl>(decl))  // Skip deduction guides
  {
    return true;
  }

  // Skip C++ functions in some modes.
  if (!decl->isExternC() && !options_.symbol_list_gen &&
      !options_.sandboxed_library_gen) {
    return true;
  }

  // Process either all function or just the requested ones
  bool sandbox_all_functions = options_.function_names.empty();
  if (!sandbox_all_functions &&
      !options_.function_names.contains(ToStringView(decl->getName()))) {
    return true;
  }

  // Skip Abseil internal functions when all functions are requested. This still
  // allows them to be specified explicitly.
  if (sandbox_all_functions &&
      absl::StartsWith(decl->getQualifiedNameAsString(), "AbslInternal")) {
    return true;
  }

  clang::SourceManager& source_manager =
      decl->getASTContext().getSourceManager();
  clang::SourceLocation decl_start =
      source_manager.getExpansionLoc(decl->getBeginLoc());

  // Skip functions from system headers when all functions are requested. Like
  // above, they can still explicitly be specified. Libraries using Blaze
  // `includes = [...]` expose their own headers via `-isystem`, so still record
  // them as candidate thunk targets in sandboxed-library mode (they are only
  // emitted if explicitly named by a `SANDBOX_*_THUNK` in the annotation file).
  if (sandbox_all_functions && source_manager.isInSystemHeader(decl_start)) {
    if (options_.sandboxed_library_gen) {
      included_header_functions_.push_back(decl);
    }
    return true;
  }

  if (sandbox_all_functions) {
    const std::string filename(absl::StripPrefix(
        ToStringView(source_manager.getFilename(decl_start)), "./"));
    if (options_.limit_scan_depth && !options_.in_files.contains(filename)) {
      if (options_.sandboxed_library_gen) {
        included_header_functions_.push_back(decl);
      }
      return true;
    }
  }

  functions_.push_back(decl);

  // Store the return type and parameters for type collection.
  CollectFunctionTypes(decl);

  return true;
}

bool GeneratorASTVisitor::VisitVarDecl(clang::VarDecl* decl) {
  vars_.push_back(decl);
  return true;
}

void GeneratorASTConsumer::HandleTranslationUnit(clang::ASTContext& context) {
  if (!visitor_.TraverseDecl(context.getTranslationUnitDecl())) {
    Report(context.getDiagnostics(),
           context.getTranslationUnitDecl()->getBeginLoc(),
           clang::DiagnosticsEngine::Fatal, "AST traversal exited early.");
    return;
  }

  // All sandbox annotations of a library must be in its first input file.
  for (const clang::Decl* decl : visitor_.annotated_decls()) {
    ReportIfError(context, decl->getLocation(),
                  emitter_.CheckInFirstInputFile(*decl));
  }

  for (auto& [parse_ctx, includes] : emitter_.collected_includes()) {
    for (auto& include : includes) {
      emitter_.AddIncludes(&include);
    }
  }

  // Identify thunk declarations and their normalized target names before
  // collecting types so header-only thunk targets can contribute their
  // parameter/return types to `type_collector_`.
  absl::flat_hash_set<std::string> thunk_targets;
  absl::flat_hash_set<const clang::FunctionDecl*> main_file_thunks;
  absl::flat_hash_set<const clang::FunctionDecl*> seen_canonical_decls;
  for (clang::FunctionDecl* func : visitor_.functions()) {
    if (func->getIdentifier() != nullptr &&
        func->getName().starts_with("sandbox_annotation_")) {
      continue;
    }
    bool is_thunk = false;
    auto check_one = [&](const clang::FunctionDecl* d) {
      auto anns = GetSandboxAnnotations(d);
      if (!anns.ok()) {
        return;
      }
      for (const SandboxAnnotation& ann : *anns) {
        if (ann.name == "host_thunk" || ann.name == "sandboxee_thunk") {
          is_thunk = true;
          if (!ann.args.empty()) {
            thunk_targets.insert(NormalizeScopedIdentifierArg(ann.args[0]));
          }
        }
      }
    };
    check_one(func);
    for (const clang::FunctionDecl* redecl : func->redecls()) {
      check_one(redecl);
    }
    if (is_thunk) {
      main_file_thunks.insert(func);
    } else {
      seen_canonical_decls.insert(func->getCanonicalDecl());
    }
  }

  // Pull in included-header declarations only when a thunk in the input file
  // explicitly targets them and the function was not already declared in an
  // input file. Deduplicate repeated header declarations of one function,
  // keeping the last declaration in the translation unit.
  std::vector<clang::FunctionDecl*> matched_header_functions;
  if (!thunk_targets.empty()) {
    clang::ASTNameGenerator name_gen(context);
    absl::flat_hash_set<const clang::FunctionDecl*> matched_canonicals;
    const auto& header_funcs = visitor_.included_header_functions();
    for (auto it = header_funcs.rbegin(); it != header_funcs.rend(); ++it) {
      clang::FunctionDecl* func = *it;
      const clang::FunctionDecl* canonical = func->getCanonicalDecl();
      if (seen_canonical_decls.contains(canonical) ||
          matched_canonicals.contains(canonical)) {
        continue;
      }
      // Match by linkage name so a thunk pulls in only the exact symbol that
      // `PostParseAllFiles()` binds, not same-named C++ overloads.
      std::string linkage_name = name_gen.getName(func);
      if (linkage_name.empty()) {
        linkage_name = func->getNameAsString();
      }
      if (thunk_targets.contains(linkage_name)) {
        matched_canonicals.insert(canonical);
        matched_header_functions.push_back(func);
      }
    }
    std::reverse(matched_header_functions.begin(),
                 matched_header_functions.end());
    for (const clang::FunctionDecl* func : matched_header_functions) {
      visitor_.CollectFunctionTypes(func);
    }
  }

  emitter_.AddTypeDeclarations(visitor_.type_collector().GetTypeDeclarations());

  for (clang::VarDecl* var : visitor_.vars()) {
    absl::Status status = emitter_.AddVar(var);
    ReportIfError(context, var->getBeginLoc(), status);
  }

  for (clang::FunctionDecl* func : visitor_.functions()) {
    if (func->getIdentifier() != nullptr &&
        func->getName().starts_with("sandbox_annotation_")) {
      absl::Status status = emitter_.AddFunction(func);
      ReportIfError(context, func->getBeginLoc(), status);
    }
  }

  for (clang::TypedefNameDecl* td : visitor_.typedefs()) {
    absl::Status status = emitter_.AddTypedef(td);
    ReportIfError(context, td->getBeginLoc(), status);
  }

  for (bool thunk_pass : {true, false}) {
    for (clang::FunctionDecl* func : visitor_.functions()) {
      if (func->getIdentifier() != nullptr &&
          func->getName().starts_with("sandbox_annotation_")) {
        continue;
      }
      if (main_file_thunks.contains(func) != thunk_pass) {
        continue;
      }
      absl::Status status = emitter_.AddFunction(func);
      ReportIfError(context, func->getBeginLoc(), status);
    }
  }

  for (clang::FunctionDecl* func : matched_header_functions) {
    absl::Status status = emitter_.AddFunction(func);
    ReportIfError(context, func->getBeginLoc(), status);
  }
  emitter_.EndTranslationUnit();
}

// Called at the start of processing an input file, before
// HandleTranslationUnit.
bool GeneratorAction::BeginSourceFileAction(clang::CompilerInstance& ci) {
  ci.getPreprocessor().addPPCallbacks(std::make_unique<IncludeRecorder>(
      ci.getSourceManager()
          .getFileEntryRefForID(ci.getSourceManager().getMainFileID())
          ->getName()
          .str(),
      ci.getSourceManager(), emitter_.collected_includes()));
  return true;
}

bool GeneratorFactory::runInvocation(
    std::shared_ptr<clang::CompilerInvocation> invocation,
    clang::FileManager* files,
    std::shared_ptr<clang::PCHContainerOperations> pch_container_ops,
    clang::DiagnosticConsumer* diag_consumer) {
  auto& options = invocation->getPreprocessorOpts();
  // Explicitly ask to define __clang_analyzer__ macro.
  options.SetUpStaticAnalyzer = true;
  for (const auto& def : {
           // Enable code to detect whether it is being SAPI-ized
           "__SAPI__",
           // TODO: b/222241644 - Figure out how to deal with intrinsics
           // properly.
           // Note: The definitions below just need to parse, they don't need to
           //       compile into useful code.
           // 3DNow!
           "__builtin_ia32_femms=[](){}",
           "__builtin_ia32_pavgusb=",
           "__builtin_ia32_pf2id=",
           "__builtin_ia32_pfacc=",
           "__builtin_ia32_pfadd=",
           "__builtin_ia32_pfcmpeq=",
           "__builtin_ia32_pfcmpge=",
           "__builtin_ia32_pfcmpgt=",
           "__builtin_ia32_pfmax=",
           "__builtin_ia32_pfmin=",
           "__builtin_ia32_pfmul=",
           "__builtin_ia32_pfrcp=",
           "__builtin_ia32_pfrcpit1=",
           "__builtin_ia32_pfrcpit2=",
           "__builtin_ia32_pfrsqrt=",
           "__builtin_ia32_pfrsqit1=",
           "__builtin_ia32_pfsub=",
           "__builtin_ia32_pfsubr=",
           "__builtin_ia32_pi2fd=",
           "__builtin_ia32_pmulhrw=",
           "__builtin_ia32_pf2iw=",
           "__builtin_ia32_pfnacc=",
           "__builtin_ia32_pfpnacc=",
           "__builtin_ia32_pi2fw=",
           "__builtin_ia32_pswapdsf=",
           "__builtin_ia32_pswapdsi=",
           // Intel
           "__builtin_ia32_cvtsbf162ss_32=[](auto)->long long{return 0;}",
           "__builtin_ia32_paddsb128=",
           "__builtin_ia32_paddsb256=",
           "__builtin_ia32_paddsb512=",
           "__builtin_ia32_paddsw128=",
           "__builtin_ia32_paddsw256=",
           "__builtin_ia32_paddsw512=",
           "__builtin_ia32_paddusb128=",
           "__builtin_ia32_paddusb256=",
           "__builtin_ia32_paddusb512=",
           "__builtin_ia32_paddusw128=",
           "__builtin_ia32_paddusw256=",
           "__builtin_ia32_paddusw512=",
           "__builtin_ia32_psubsb128=",
           "__builtin_ia32_psubsb256=",
           "__builtin_ia32_psubsb512=",
           "__builtin_ia32_psubsw128=",
           "__builtin_ia32_psubsw256=",
           "__builtin_ia32_psubsw512=",
           "__builtin_ia32_psubusb128=",
           "__builtin_ia32_psubusb256=",
           "__builtin_ia32_psubusb512=",
           "__builtin_ia32_psubusw128=",
           "__builtin_ia32_psubusw256=",
           "__builtin_ia32_psubusw512=",
           "__builtin_ia32_reduce_add_d512=[](auto)->long long{return 0;}",
           "__builtin_ia32_reduce_add_q512=[](auto)->long long{return 0;}",
           "__builtin_ia32_reduce_mul_d512=[](auto)->long long{return 0;}",
           "__builtin_ia32_reduce_mul_q512=[](auto)->long long{return 0;}",

           // Replaced with __builtin_elementwise_fma
           "__builtin_ia32_vfmaddps=",
           "__builtin_ia32_vfmaddpd=",
           "__builtin_ia32_vfmaddph=",
           "__builtin_ia32_vfmaddps256=",
           "__builtin_ia32_vfmaddpd256=",
           "__builtin_ia32_vfmaddph256=",
           "__builtin_ia32_vfmaddbf16=",
           "__builtin_ia32_vfmaddbf16128=",
           "__builtin_ia32_vfmaddbf16256=",
           "__builtin_ia32_vfmaddbf16512=",

           // SSE2
           "__builtin_ia32_cvtpd2pi=[](auto)->long long{return 0;}",
           "__builtin_ia32_cvtpi2pd=[](auto) -> __m128{return {0, 0, 0, 0};}",
           "__builtin_ia32_cvtpi2ps=[](auto, auto)->__m128{return {0, 0, 0, "
           "0};}",
           "__builtin_ia32_cvtps2pi=[](auto)->long long{return 0;}",
           "__builtin_ia32_cvttpd2pi=[](auto)->long long{return 0;}",
           "__builtin_ia32_cvttps2pi=[](auto)->long long{return 0;}",
           "__builtin_ia32_maskmovq=",
           "__builtin_ia32_movntq=",
           "__builtin_ia32_pabsb=",
           "__builtin_ia32_pabsd=",
           "__builtin_ia32_pabsw=",
           "__builtin_ia32_packssdw=",
           "__builtin_ia32_packsswb=",
           "__builtin_ia32_packuswb=",
           "__builtin_ia32_paddb=",
           "__builtin_ia32_paddd=",
           "__builtin_ia32_paddq=",
           "__builtin_ia32_paddsb=",
           "__builtin_ia32_paddsw=",
           "__builtin_ia32_paddusb=",
           "__builtin_ia32_paddusw=",
           "__builtin_ia32_paddw=",
           "__builtin_ia32_pand=",
           "__builtin_ia32_pandn=",
           "__builtin_ia32_pavgb=",
           "__builtin_ia32_pavgw=",
           "__builtin_ia32_pcmpeqb=",
           "__builtin_ia32_pcmpeqd=",
           "__builtin_ia32_pcmpeqw=",
           "__builtin_ia32_pcmpgtb=",
           "__builtin_ia32_pcmpgtd=",
           "__builtin_ia32_pcmpgtw=",
           "__builtin_ia32_pdep_di=",
           "__builtin_ia32_pdep_si=",
           "__builtin_ia32_pext_di=",
           "__builtin_ia32_pext_si=",
           "__builtin_ia32_phaddd=",
           "__builtin_ia32_phaddsw=",
           "__builtin_ia32_phaddw=",
           "__builtin_ia32_phsubd=",
           "__builtin_ia32_phsubsw=",
           "__builtin_ia32_phsubw=",
           "__builtin_ia32_pmaddubsw=",
           "__builtin_ia32_pmaddwd=",
           "__builtin_ia32_pmaxsw=",
           "__builtin_ia32_pmaxub=",
           "__builtin_ia32_pminsw=",
           "__builtin_ia32_pminub=",
           "__builtin_ia32_pmovmskb=[](auto)->long long{return 0;}",
           "__builtin_ia32_pmulhrsw=",
           "__builtin_ia32_pmulhuw=",
           "__builtin_ia32_pmulhw=",
           "__builtin_ia32_pmullw=",
           "__builtin_ia32_pmuludq=",
           "__builtin_ia32_por=",
           "__builtin_ia32_psadbw=",
           "__builtin_ia32_pshufb=",
           "__builtin_ia32_psignb=",
           "__builtin_ia32_psignd=",
           "__builtin_ia32_psignw=",
           "__builtin_ia32_pslld=",
           "__builtin_ia32_pslldi=[](auto, auto)->long long{return 0;}",
           "__builtin_ia32_psllq=",
           "__builtin_ia32_psllqi=[](auto, auto)->long long{return 0;}",
           "__builtin_ia32_psllw=",
           "__builtin_ia32_psllwi=[](auto, auto)->long long{return 0;}",
           "__builtin_ia32_psrad=",
           "__builtin_ia32_psradi=[](auto, auto)->long long{return 0;}",
           "__builtin_ia32_psraw=",
           "__builtin_ia32_psrawi=[](auto, auto)->long long{return 0;}",
           "__builtin_ia32_psrld=",
           "__builtin_ia32_psrldi=[](auto, auto)->long long{return 0;}",
           "__builtin_ia32_psrlq=",
           "__builtin_ia32_psrlqi=[](auto, auto)->long long{return 0;}",
           "__builtin_ia32_psrlw=",
           "__builtin_ia32_psrlwi=[](auto, auto)->long long{return 0;}",
           "__builtin_ia32_psubb=",
           "__builtin_ia32_psubd=",
           "__builtin_ia32_psubq=",
           "__builtin_ia32_psubsb=",
           "__builtin_ia32_psubsw=",
           "__builtin_ia32_psubusb=",
           "__builtin_ia32_psubusw=",
           "__builtin_ia32_psubw=",
           "__builtin_ia32_punpckhbw=",
           "__builtin_ia32_punpckhdq=",
           "__builtin_ia32_punpckhwd=",
           "__builtin_ia32_punpcklbw=",
           "__builtin_ia32_punpckldq=",
           "__builtin_ia32_punpcklwd=",
           "__builtin_ia32_pxor=",
           "__builtin_ia32_vec_ext_v2si=",
           "__builtin_ia32_vec_init_v2si=[](auto, auto)->long long{return 0;}",
           "__builtin_ia32_vec_init_v4hi=[](auto, auto, auto, auto)->long "
           "long{return 0;}",
           "__builtin_ia32_vec_init_v8qi=[](auto, auto, auto, auto, auto, "
           "auto, auto, auto)->long long{return 0;}",
           // AVX
           "__builtin_elementwise_ctlz=",
           "__builtin_ia32_prolvd128=",
           "__builtin_ia32_prolvd256=",
           "__builtin_ia32_prolvd512=",
           "__builtin_ia32_prolvq128=",
           "__builtin_ia32_prolvq256=",
           "__builtin_ia32_prolvq512=",
           "__builtin_ia32_prorvd128=",
           "__builtin_ia32_prorvd256=",
           "__builtin_ia32_prorvd512=",
           "__builtin_ia32_prorvq128=",
           "__builtin_ia32_prorvq256=",
           "__builtin_ia32_prorvq512=",
           "__builtin_ia32_vcvtph2ps=",
           "__builtin_ia32_vcvtph2ps256=[](auto) -> __m256{return {0, 0, 0, 0, "
           "0, 0, 0, 0};}",
           "__builtin_ia32_vcvttpd2dqs256_round_mask=[](auto, auto, auto, "
           "auto)->__m128i {return __m128i();}",
           "__builtin_ia32_vcvttpd2udqs256_round_mask=[](auto, auto, auto, "
           "auto)->__m128i {return __m128i();}",
           "__builtin_ia32_vcvttpd2qqs256_round_mask=[](auto, auto, auto, "
           "auto)->__m256i {return __m256i();}",
           "__builtin_ia32_vcvttpd2uqqs256_round_mask=[](auto, auto, auto, "
           "auto)->__m256i {return __m256i();}",
           "__builtin_ia32_vcvttps2dqs256_round_mask=[](auto, auto, auto, "
           "auto)->__m256i {return __m256i();}",
           "__builtin_ia32_vcvttps2udqs256_round_mask=[](auto, auto, auto, "
           "auto)->__m256i {return __m256i();}",
           "__builtin_ia32_vcvttps2qqs256_round_mask=[](auto, auto, auto, "
           "auto)->__m256i {return __m256i();}",
           "__builtin_ia32_vcvttps2uqqs256_round_mask=[](auto, auto, auto, "
           "auto)->__m256i {return __m256i();}",
           "__builtin_ia32_vcvttps2uqqs512_round_mask=[](auto, auto, auto, "
           "auto)->__m512i {return __m512i();}",
           "__builtin_ia32_vpopcntb_128=",
           "__builtin_ia32_vpopcntb_256=",
           "__builtin_ia32_vpopcntb_512=",
           "__builtin_ia32_vpopcntd_128=",
           "__builtin_ia32_vpopcntd_256=",
           "__builtin_ia32_vpopcntd_512=",
           "__builtin_ia32_vpopcntq_128=",
           "__builtin_ia32_vpopcntq_256=",
           "__builtin_ia32_vpopcntq_512=",
           "__builtin_ia32_vpopcntw_128=",
           "__builtin_ia32_vpopcntw_256=",
           "__builtin_ia32_vpopcntw_512=",
           "__builtin_ia32_vprotd=",
           "__builtin_ia32_vprotq=",
           "__builtin_ia32_vprotb=",
           "__builtin_ia32_vprotw=",
           "__builtin_ia32_vpshldvd128=",
           "__builtin_ia32_vpshldvd256=",
           "__builtin_ia32_vpshldvd512=",
           "__builtin_ia32_vpshldvq128=",
           "__builtin_ia32_vpshldvq256=",
           "__builtin_ia32_vpshldvq512=",
           "__builtin_ia32_vpshldvw128=",
           "__builtin_ia32_vpshldvw256=",
           "__builtin_ia32_vpshldvw512=",
           "__builtin_ia32_vpshrdvd128=",
           "__builtin_ia32_vpshrdvd256=",
           "__builtin_ia32_vpshrdvd512=",
           "__builtin_ia32_vpshrdvq128=",
           "__builtin_ia32_vpshrdvq256=",
           "__builtin_ia32_vpshrdvq512=",
           "__builtin_ia32_vpshrdvw128=",
           "__builtin_ia32_vpshrdvw256=",
           "__builtin_ia32_vpshrdvw512=",
           "__builtin_ia32_vplzcntd_128=",
           "__builtin_ia32_vplzcntd_256=",
           "__builtin_ia32_vplzcntd_512=",
           "__builtin_ia32_vplzcntq_128=",
           "__builtin_ia32_vplzcntq_256=",
           "__builtin_ia32_vplzcntq_512=",

           // AMX-TRANSPOSE
           "__builtin_ia32_t2rpntlvwz0_internal=",
           "__builtin_ia32_t2rpntlvwz0rs_internal=",
           "__builtin_ia32_t2rpntlvwz0rst1_internal=",
           "__builtin_ia32_t2rpntlvwz0t1_internal=",
           "__builtin_ia32_t2rpntlvwz1_internal=",
           "__builtin_ia32_t2rpntlvwz1rs_internal=",
           "__builtin_ia32_t2rpntlvwz1rst1_internal=",
           "__builtin_ia32_t2rpntlvwz1t1_internal=",
           "__builtin_ia32_tconjtcmmimfp16ps_internal=",
           "__builtin_ia32_tconjtfp16_internal=",
           "__builtin_ia32_ttcmmimfp16ps_internal=",
           "__builtin_ia32_ttcmmrlfp16ps_internal=",
           "__builtin_ia32_ttdpbf16ps_internal=",
           "__builtin_ia32_ttdpfp16ps_internal=",
           "__builtin_ia32_ttmmultf32ps_internal=",
           "__builtin_ia32_ttransposed_internal=",

           // TODO(b/461580283): Remove once r625069 lands in stable crosstool.
           "__builtin_ia32_tmmultf32ps_internal=",

           // MOVDIRI (parameter types changed in LLVM PR #254616)
           "__builtin_ia32_directstore_u64=",

           // Trick <prfchwintrin.h> from being included by defining its header
           // guard.
           "__PRFCHWINTRIN_H",
       }) {
    options.addMacroDef(def);
  }
  // To avoid code including headers with compiler intrinsics, undefine a few
  // key pre-defines.
  for (
      const auto& undef : {
          // ARM ISA (see
          // https://developer.arm.com/documentation/101028/0010/Feature-test-macros)
          "__ARM_NEON",
          "__ARM_NEON__",
          // Intel
          "__AVX__",
          "__AVX2__",
          "__AVX512BW__",
          "__AVX512CD__",
          "__AVX512DQ__",
          "__AVX512F__",
          "__AVX512VL__",
          "__SSE__",
          "__SSE2__",
          "__SSE2_MATH__",
          "__SSE3__",
          "__SSE4_1__",
          "__SSE4_2__",
          "__SSE_MATH__",
          "__SSSE3__",
      }) {
    options.addMacroUndef(undef);
  }
  return FrontendActionFactory::runInvocation(std::move(invocation), files,
                                              std::move(pch_container_ops),
                                              diag_consumer);
}

}  // namespace sapi
