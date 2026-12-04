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

#ifndef SANDBOXED_API_TOOLS_CLANG_GENERATOR_SANDBOXED_LIBRARY_EMITTER_H_
#define SANDBOXED_API_TOOLS_CLANG_GENERATOR_SANDBOXED_LIBRARY_EMITTER_H_

#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "clang/AST/Decl.h"
#include "sandboxed_api/tools/clang_generator/annotations.h"
#include "sandboxed_api/tools/clang_generator/emitter_base.h"
#include "sandboxed_api/tools/clang_generator/ir.h"

namespace sapi {

class SandboxedLibraryEmitter : public EmitterBase {
 public:
  // Called after parsing of all input files.
  // Can be used to finalize data, or emit errors that can be detected
  // only after seeing all files.
  absl::Status PostParseAllFiles();

  absl::StatusOr<std::string> EmitSandboxeeHdr(
      const GeneratorOptions& options) const;
  absl::StatusOr<std::string> EmitSandboxeeSrc(
      const GeneratorOptions& options) const;
  absl::StatusOr<std::string> EmitSandboxeeMain(
      const GeneratorOptions& options) const;
  absl::StatusOr<std::string> EmitHostSrc(
      const GeneratorOptions& options) const;

  ~SandboxedLibraryEmitter() override;

 private:
  struct PendingThunkOverride {
    bool is_host = false;
    std::string raw_target_name;
    std::string normalized_target_name;
    std::string thunk_func_name;
    std::string body_or_template;
    std::string declaration;
  };

  absl::Status AddFunction(clang::FunctionDecl* decl) override;
  absl::Status AddTypedef(clang::TypedefNameDecl* decl) override;
  absl::Status AddVar(clang::VarDecl* decl) override;
  void EndTranslationUnit() override {
    tu_processed_func_decls_.clear();
    in_first_input_file_ = false;
  }

  // All sandbox annotations of a library must be in the first input file, so
  // that the generator sees each of them once and before it processes the
  // functions that use them.
  absl::Status CheckInFirstInputFile(
      const clang::Decl& annotated_decl) const override;

  // The generator builds the IR of a function from its declarations in the
  // first translation unit that processes it. Its declarations in later
  // translation units must name the same annotated typedef at each position,
  // or none. `used_funcs_` cannot detect a difference, because the canonical
  // function type does not include typedef names.
  absl::Status CheckAnnotatedTypedefsAcrossTUs(const clang::FunctionDecl& decl,
                                               const std::string& linkage_name);

  // Returns true if a pending `SANDBOX_HOST_THUNK` targets `linkage_name`
  // (the exact symbol key that `PostParseAllFiles()` resolves).
  bool HasMatchingPendingHostThunk(absl::string_view linkage_name) const;

  // `SANDBOX_ANNOTATE_*` macros place an annotation-only shadow declaration
  // inside an inline `sandbox_annotation_<line>()` function body so that it
  // does not collide with the real declaration. Unwraps that function body and
  // dispatches on the inner declaration kind.
  absl::Status ParseAnnotationWrapperFunc(const clang::FunctionDecl& decl);

  absl::Status ParseRecordAnnotations(const clang::RecordDecl& decl);
  absl::Status ParseCallbackTypedef(const clang::TypedefNameDecl& decl);
  absl::Status ParsePointeeContract(const clang::TypedefNameDecl& decl);

  absl::flat_hash_set<std::string> includes_;
  // True while the generator processes the first input file.
  bool in_first_input_file_ = true;
  // Function declarations already processed in the active translation unit;
  // cleared at the end of each translation unit in `EndTranslationUnit()`.
  absl::flat_hash_set<const clang::FunctionDecl*> tu_processed_func_decls_;
  std::vector<PendingThunkOverride> pending_thunks_;
  // Maps the linkage name of each processed function (mangled for C++, plain
  // for `extern "C"` functions) to its canonical type.
  absl::flat_hash_map<std::string, std::string> used_funcs_;
  // Maps the linkage name of each processed function to the annotated
  // typedefs that its declarations in the first translation unit that
  // processes it name, keyed by position. See `AnnotatedTypedefsByPosition`.
  absl::flat_hash_map<std::string,
                      absl::flat_hash_map<std::string, std::string>>
      annotated_typedefs_by_func_;
  // Maps each emitted `ir::Function::name` in `library_ir_.functions` to the
  // linkage symbol that owns it, catching `extern "C"` symbol collisions when
  // non-`extern "C"` C++ `SANDBOX_SANDBOXEE_THUNK` functions are lowered to
  // their unmangled names.
  absl::flat_hash_map<std::string, std::string> emitted_ir_func_linkages_;
  // Names of callback typedefs referenced by at least one declaration (even if
  // unsupported), used to detect and report unused callback typedefs in the
  // annotation file.
  absl::flat_hash_set<std::string> referenced_callback_typedefs_;
  // Names of callback typedefs referenced by at least one emitted function or
  // struct annotation, used to prune unused reverse-callback invokers and thunk
  // pools.
  absl::flat_hash_set<std::string> used_callback_typedefs_;
  // Names of pointee typedefs referenced by at least one parameter or outer
  // pointee typedef, used to detect and report unused pointee typedefs in the
  // annotation file.
  absl::flat_hash_set<std::string> used_pointee_contracts_;
  ir::Library library_ir_;
};

}  // namespace sapi

#endif  // SANDBOXED_API_TOOLS_CLANG_GENERATOR_SANDBOXED_LIBRARY_EMITTER_H_
