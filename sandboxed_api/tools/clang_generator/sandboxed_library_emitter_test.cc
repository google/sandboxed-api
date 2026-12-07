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

#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/container/flat_hash_map.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "sandboxed_api/testing.h"
#include "sandboxed_api/tools/clang_generator/frontend_action_test_util.h"
#include "sandboxed_api/tools/clang_generator/generator.h"

namespace sapi {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;
using ::testing::AllOf;
using ::testing::ContainsRegex;
using ::testing::HasSubstr;
using ::testing::Not;
using ::testing::StartsWith;

class SandboxedLibraryEmitterTest : public FrontendActionTest {};

TEST_F(SandboxedLibraryEmitterTest, SandboxeeThunkNotUsed) {
  GeneratorOptions options;
  options.name = "MyLib";
  SandboxedLibraryEmitter emitter;
  ASSERT_THAT(
      RunFrontendAction(R"(
        extern "C" int func_with_thunk(int a);

        [[clang::annotate("sandbox", "sandboxee_thunk", "func_with_thunk")]]
        int func_with_thunk_thunk(int a) {
          return func_with_thunk(a) + 1;
        }
      )",
                        std::make_unique<GeneratorAction>(&emitter, &options)),
      IsOk());

  ASSERT_EQ(emitter.PostParseAllFiles(), absl::OkStatus());
  absl::StatusOr<std::string> host_src = emitter.EmitHostSrc(options);
  ASSERT_THAT(host_src, IsOk());
  EXPECT_THAT(*host_src, HasSubstr("api.sapi_wrapper_func_with_thunk("));

  absl::StatusOr<std::string> sandboxee_src = emitter.EmitSandboxeeSrc(options);
  ASSERT_THAT(sandboxee_src, IsOk());
  // Problem: wrapper for func_with_thunk is generated, and thunk is not used.
  EXPECT_THAT(*sandboxee_src, HasSubstr("sapi_wrapper_func_with_thunk"));
  // The wrapper should call func_with_thunk, not func_with_thunk_thunk
  EXPECT_THAT(*sandboxee_src,
              HasSubstr("auto sapi_ret_val = func_with_thunk(a);"));
  EXPECT_THAT(*sandboxee_src, Not(HasSubstr("func_with_thunk_thunk")));
}

TEST_F(SandboxedLibraryEmitterTest, SandboxeeAndHostThunkWithoutExternC) {
  GeneratorOptions options;
  options.name = "MyLib";
  options.sandboxed_library_gen = true;
  SandboxedLibraryEmitter emitter;
  ASSERT_THAT(
      RunFrontendAction(R"(
        extern "C" int func_with_thunk(int a);
        extern "C" [[clang::annotate("sandbox", "unsupported", "not needed")]]
        int unlisted_func(int a);

        [[clang::annotate("sandbox", "sandboxee_thunk", "func_with_thunk")]]
        int func_with_thunk_sandbox(int a) {
          return func_with_thunk(a) + 1;
        }

        [[clang::annotate("sandbox", "host_thunk", "func_with_thunk")]]
        int func_with_thunk_host(int a) {
          return func_with_thunk_sandbox(a);
        }
      )",
                        std::make_unique<GeneratorAction>(&emitter, &options)),
      IsOk());

  ASSERT_THAT(emitter.PostParseAllFiles(), IsOk());

  absl::StatusOr<std::string> sandboxee_hdr = emitter.EmitSandboxeeHdr(options);
  ASSERT_THAT(sandboxee_hdr, IsOk());
  EXPECT_THAT(*sandboxee_hdr,
              HasSubstr("sapi_wrapper_func_with_thunk_sandbox("));
  EXPECT_THAT(*sandboxee_hdr, Not(HasSubstr("sapi_wrapper_func_with_thunk(")));
  EXPECT_THAT(*sandboxee_hdr, Not(HasSubstr("unlisted_func")));

  absl::StatusOr<std::string> sandboxee_src = emitter.EmitSandboxeeSrc(options);
  ASSERT_THAT(sandboxee_src, IsOk());
  EXPECT_THAT(*sandboxee_src,
              HasSubstr("extern \"C\" int func_with_thunk_sandbox(int a)"));
  EXPECT_THAT(*sandboxee_src,
              HasSubstr("auto sapi_ret_val = func_with_thunk_sandbox(a);"));

  absl::StatusOr<std::string> host_src = emitter.EmitHostSrc(options);
  ASSERT_THAT(host_src, IsOk());
  EXPECT_THAT(*host_src,
              HasSubstr("extern \"C\" int func_with_thunk_sandbox(int a);"));
  EXPECT_THAT(*host_src,
              HasSubstr("extern \"C\" int func_with_thunk(int a) { return "
                        "func_with_thunk_sandbox(a); }"));
  EXPECT_THAT(*host_src,
              HasSubstr("api.sapi_wrapper_func_with_thunk_sandbox("));
  EXPECT_THAT(*host_src, Not(HasSubstr("unlisted_func")));
}

TEST_F(SandboxedLibraryEmitterTest,
       DeclaredOnlyModeSkipsUnannotatedIncludedHeaderFunctions) {
  GeneratorOptions options;
  options.name = "MyLib";
  options.out_file = "my_lib.sapi.h";
  options.sandboxed_library_gen = true;
  options.limit_scan_depth = true;
  options.in_files = {"annotations.cc"};
  options.library_headers = {"lib.h"};

  SandboxedLibraryEmitter emitter;
  const absl::flat_hash_map<std::string, std::string> vfs = {
      {"lib.h", R"cc(
         extern "C" int used_api(int* out);
         extern "C" int unused_unannotated_api(int* raw_ptr);
         extern "C" int unused_plain_api(int x);
       )cc"},
      {"annotations.cc", R"cc(
#include "lib.h"
         extern "C" int used_api(int* out
                                 [[clang::annotate("sandbox", "out_ptr")]]);
       )cc"},
  };

  ASSERT_THAT(
      RunClangTool({"tool", "-fsyntax-only", "-xc++", "--std=c++20", "-I.",
                    "-Wno-error", "annotations.cc"},
                   vfs, std::make_unique<GeneratorAction>(&emitter, &options)),
      IsOk());
  ASSERT_THAT(emitter.PostParseAllFiles(), IsOk());
  SAPI_ASSERT_OK_AND_ASSIGN(std::string host_src, emitter.EmitHostSrc(options));
  SAPI_ASSERT_OK_AND_ASSIGN(std::string sandboxee_src,
                            emitter.EmitSandboxeeSrc(options));

  EXPECT_THAT(host_src, HasSubstr("extern \"C\" int used_api("));
  EXPECT_THAT(sandboxee_src, HasSubstr("sapi_wrapper_used_api("));
  EXPECT_THAT(host_src, Not(HasSubstr("unused_unannotated_api")));
  EXPECT_THAT(host_src, Not(HasSubstr("unused_plain_api")));
  EXPECT_THAT(sandboxee_src, Not(HasSubstr("unused_unannotated_api")));
  EXPECT_THAT(sandboxee_src, Not(HasSubstr("unused_plain_api")));
}

TEST_F(SandboxedLibraryEmitterTest,
       DeclaredOnlyModeResolvesThunkTargetsInIncludedAndSystemHeaders) {
  GeneratorOptions options;
  options.name = "MyLib";
  options.out_file = "my_lib.sapi.h";
  options.sandboxed_library_gen = true;
  options.limit_scan_depth = true;
  options.in_files = {"annotations.cc"};
  options.library_headers = {"lib.h", "sys_inc/sys_lib.h"};

  SandboxedLibraryEmitter emitter;
  const absl::flat_hash_map<std::string, std::string> vfs = {
      {"lib.h", R"cc(
         struct HeaderOnlyResult {
           int code;
         };
         extern "C" HeaderOnlyResult thunked_local(int* raw);
         extern "C" int skipped_local(int* raw);
       )cc"},
      {"sys_inc/sys_lib.h", R"cc(
         extern "C" void sys_free(void* ptr);
         extern "C" int skipped_sys(int* raw);
       )cc"},
      {"annotations.cc", R"cc(
#include "lib.h"
#include "sys_lib.h"

         [[clang::annotate("sandbox", "sandboxee_thunk", "thunked_local")]]
         HeaderOnlyResult thunked_local_sandbox(int x) {
           return thunked_local(&x);
         }

         [[clang::annotate("sandbox", "host_thunk", "::thunked_local")]]
         HeaderOnlyResult thunked_local_host(int* raw) {
           return thunked_local_sandbox(raw != nullptr ? *raw : 0);
         }

         [[clang::annotate("sandbox", "host_thunk", "sys_free")]]
         void sys_free_host(void* ptr) {
           (void)ptr;
         }
       )cc"},
  };

  ASSERT_THAT(
      RunClangTool({"tool", "-fsyntax-only", "-xc++", "--std=c++20", "-I.",
                    "-isystem", "sys_inc", "-Wno-error", "annotations.cc"},
                   vfs, std::make_unique<GeneratorAction>(&emitter, &options)),
      IsOk());
  ASSERT_THAT(emitter.PostParseAllFiles(), IsOk());
  SAPI_ASSERT_OK_AND_ASSIGN(std::string host_src, emitter.EmitHostSrc(options));
  SAPI_ASSERT_OK_AND_ASSIGN(std::string sandboxee_src,
                            emitter.EmitSandboxeeSrc(options));

  EXPECT_THAT(host_src,
              HasSubstr("extern \"C\" HeaderOnlyResult thunked_local("));
  EXPECT_THAT(host_src, HasSubstr("extern \"C\" void sys_free(void* ptr)"));
  EXPECT_THAT(sandboxee_src, HasSubstr("sapi_wrapper_thunked_local_sandbox("));
  EXPECT_THAT(host_src, Not(HasSubstr("skipped_local")));
  EXPECT_THAT(host_src, Not(HasSubstr("skipped_sys")));
}

TEST_F(SandboxedLibraryEmitterTest,
       DeclaredOnlyModePrefersAnnotationRedeclarationForThunkTarget) {
  GeneratorOptions options;
  options.name = "MyLib";
  options.out_file = "my_lib.sapi.h";
  options.sandboxed_library_gen = true;
  options.limit_scan_depth = true;
  options.in_files = {"annotations.cc"};
  options.library_headers = {"lib.h"};

  SandboxedLibraryEmitter emitter;
  const absl::flat_hash_map<std::string, std::string> vfs = {
      {"lib.h", R"cc(
         extern "C" int adjust(int* val);
       )cc"},
      {"annotations.cc", R"cc(
#include "lib.h"
         extern "C" int adjust(int* val
                               [[clang::annotate("sandbox", "in_ptr")]]);

         [[clang::annotate("sandbox", "sandboxee_thunk", "adjust")]]
         int adjust_sandbox(int* val [[clang::annotate("sandbox", "in_ptr")]]) {
           return adjust(val) + 1;
         }
       )cc"},
  };

  ASSERT_THAT(
      RunClangTool({"tool", "-fsyntax-only", "-xc++", "--std=c++20", "-I.",
                    "-Wno-error", "annotations.cc"},
                   vfs, std::make_unique<GeneratorAction>(&emitter, &options)),
      IsOk());
  ASSERT_THAT(emitter.PostParseAllFiles(), IsOk());
  SAPI_ASSERT_OK_AND_ASSIGN(std::string host_src, emitter.EmitHostSrc(options));
  SAPI_ASSERT_OK_AND_ASSIGN(std::string sandboxee_src,
                            emitter.EmitSandboxeeSrc(options));

  EXPECT_THAT(host_src, HasSubstr("extern \"C\" int adjust("));
  EXPECT_THAT(sandboxee_src, HasSubstr("sapi_wrapper_adjust_sandbox("));
  EXPECT_THAT(sandboxee_src, HasSubstr("adjust_sandbox("));
}

TEST_F(SandboxedLibraryEmitterTest,
       DeclaredOnlyModeDoesNotPullUnrelatedNamespaceForThunkTarget) {
  GeneratorOptions options;
  options.name = "MyLib";
  options.out_file = "my_lib.sapi.h";
  options.sandboxed_library_gen = true;
  options.limit_scan_depth = true;
  options.in_files = {"annotations.cc"};
  options.library_headers = {"lib.h"};

  SandboxedLibraryEmitter emitter;
  const absl::flat_hash_map<std::string, std::string> vfs = {
      {"lib.h", R"cc(
         extern "C" int target_fn(int* raw);
         int target_fn(double* unrelated_global_overload_ptr);
         namespace other {
         int target_fn(int* unrelated_unannotated_ptr);
         }  // namespace other
       )cc"},
      {"annotations.cc", R"cc(
#include "lib.h"

         [[clang::annotate("sandbox", "host_thunk", "target_fn")]]
         int target_fn_host(int* raw) {
           return raw != nullptr ? *raw : 0;
         }
       )cc"},
  };

  ASSERT_THAT(
      RunClangTool({"tool", "-fsyntax-only", "-xc++", "--std=c++20", "-I.",
                    "-Wno-error", "annotations.cc"},
                   vfs, std::make_unique<GeneratorAction>(&emitter, &options)),
      IsOk());
  ASSERT_THAT(emitter.PostParseAllFiles(), IsOk());
  SAPI_ASSERT_OK_AND_ASSIGN(std::string host_src, emitter.EmitHostSrc(options));

  EXPECT_THAT(host_src, HasSubstr("extern \"C\" int target_fn("));
  EXPECT_THAT(host_src, Not(HasSubstr("unrelated_global_overload_ptr")));
  EXPECT_THAT(host_src, Not(HasSubstr("unrelated_unannotated_ptr")));
  EXPECT_THAT(host_src, Not(HasSubstr("other::target_fn")));
}

TEST_F(SandboxedLibraryEmitterTest,
       SkipsNonTemplateDeductionGuidesInIncludedHeadersAndInputFiles) {
  GeneratorOptions options;
  options.name = "MyLib";
  options.out_file = "my_lib.sapi.h";
  options.sandboxed_library_gen = true;
  options.limit_scan_depth = true;
  options.in_files = {"annotations.cc"};
  options.library_headers = {"lib.h"};

  // Non-template C++ deduction guides are `CXXDeductionGuideDecl` (a
  // `FunctionDecl` subclass that is neither a class member nor templated) and
  // cannot be mangled by `ASTNameGenerator`.
  SandboxedLibraryEmitter emitter;
  const absl::flat_hash_map<std::string, std::string> vfs = {
      {"lib.h", R"cc(
         template <typename T>
         struct HeaderBox {
           HeaderBox(T);
         };
         HeaderBox(int) -> HeaderBox<int>;
         extern "C" int target_fn(int* raw);
       )cc"},
      {"annotations.cc", R"cc(
#include "lib.h"

         template <typename T>
         struct InputBox {
           InputBox(T);
         };
         InputBox(int) -> InputBox<int>;

         [[clang::annotate("sandbox", "host_thunk", "target_fn")]]
         int target_fn_host(int* raw) {
           return raw != nullptr ? *raw : 0;
         }
       )cc"},
  };

  ASSERT_THAT(
      RunClangTool({"tool", "-fsyntax-only", "-xc++", "--std=c++20", "-I.",
                    "-Wno-error", "annotations.cc"},
                   vfs, std::make_unique<GeneratorAction>(&emitter, &options)),
      IsOk());
  ASSERT_THAT(emitter.PostParseAllFiles(), IsOk());
  SAPI_ASSERT_OK_AND_ASSIGN(std::string host_src, emitter.EmitHostSrc(options));
  EXPECT_THAT(host_src, HasSubstr("extern \"C\" int target_fn("));
}

TEST_F(SandboxedLibraryEmitterTest, StdStringPointerSupport) {
  GeneratorOptions options;
  options.name = "MyLib";
  SandboxedLibraryEmitter emitter;
  ASSERT_THAT(
      RunFrontendAction(R"(
        namespace std {
        template<typename T> class basic_string {};
        using string = basic_string<char>;
        }
        extern "C" void func_with_str_ptr(std::string* str [[clang::annotate("sandbox", "inout_ptr")]]);
      )",
                        std::make_unique<GeneratorAction>(&emitter, &options)),
      IsOk());

  ASSERT_EQ(emitter.PostParseAllFiles(), absl::OkStatus());
  absl::StatusOr<std::string> host_src = emitter.EmitHostSrc(options);
  ASSERT_THAT(host_src, IsOk());
  EXPECT_THAT(*host_src,
              HasSubstr("std::unique_ptr<sapi::v::LenVal> sapi_tmp_str;"));
  EXPECT_THAT(*host_src, HasSubstr("if (str != nullptr)"));
  EXPECT_THAT(
      *host_src,
      HasSubstr("sapi_tmp_str = std::make_unique<sapi::v::LenVal>(str->data(), "
                "str->size());"));

  absl::StatusOr<std::string> sandboxee_src = emitter.EmitSandboxeeSrc(options);
  ASSERT_THAT(sandboxee_src, IsOk());
  EXPECT_THAT(*sandboxee_src,
              HasSubstr("std::string* sapi_tmp_ptr_str = nullptr;"));
  EXPECT_THAT(*sandboxee_src, HasSubstr("std::string sapi_tmp_str;"));
  EXPECT_THAT(
      *sandboxee_src,
      HasSubstr("sapi_tmp_str = "
                "std::string(reinterpret_cast<char*>(str->data), str->size);"));
  EXPECT_THAT(*sandboxee_src, HasSubstr("sapi_tmp_ptr_str = &sapi_tmp_str;"));
  EXPECT_THAT(*sandboxee_src,
              HasSubstr("func_with_str_ptr(sapi_tmp_ptr_str);"));
}

// Runs `SandboxedLibraryEmitter` on `code` in a fresh virtual filesystem and
// returns the generated `(host_src, sandboxee_src)` pair.
absl::StatusOr<std::pair<std::string, std::string>> EmitHostAndSandboxeeSrc(
    absl::string_view code) {
  GeneratorOptions options;
  options.name = "MyLib";
  // Enable `sandboxed_library_gen` so the AST visitor traverses C++ wrapper
  // functions in addition to `extern "C"` declarations.
  options.sandboxed_library_gen = true;
  SandboxedLibraryEmitter emitter;
  ABSL_RETURN_IF_ERROR(RunClangTool(
      {"tool", "-fsyntax-only", "--std=c++20", "-I.", "-Wno-error", "input.cc"},
      {{"input.cc", std::string(code)}},
      std::make_unique<GeneratorAction>(&emitter, &options)));
  ABSL_RETURN_IF_ERROR(emitter.PostParseAllFiles());
  ABSL_ASSIGN_OR_RETURN(std::string host_src, emitter.EmitHostSrc(options));
  ABSL_ASSIGN_OR_RETURN(std::string sandboxee_src,
                        emitter.EmitSandboxeeSrc(options));
  return std::make_pair(std::move(host_src), std::move(sandboxee_src));
}

// Verifies that annotating callbacks via `typedef` declarations (including
// `host_opaque_ptr` closures, input/output buffers, `lifetime_outer_call`
// returned buffers, and typedef reuse across multiple library functions)
// generates the same sandboxee wrapper code as writing callback parameter
// annotations inline and using a `typedef` only for the pointer-returning
// `alloc` callback, while registering reversible `typedef` callbacks through
// `sapi_register_callback_*` on the host.
TEST_F(SandboxedLibraryEmitterTest,
       CallbackTypedefGeneratesSameCodeAsInlineForm) {
  SAPI_ASSERT_OK_AND_ASSIGN(const auto with_typedef, EmitHostAndSandboxeeSrc(R"(
    typedef int (*stream_write_cb)(
        void* user_data [[clang::annotate("sandbox", "host_opaque_ptr")]],
        const unsigned char* data
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "elem_sized_by", "len")]],
        unsigned long len,
        unsigned long* written [[clang::annotate("sandbox", "out_ptr")]]);

    [[clang::annotate("sandbox", "lifetime_outer_call")]]
    [[clang::annotate("sandbox", "elem_sized_by", "size")]]
    [[clang::annotate("sandbox", "uninitialized")]]
    typedef unsigned char* (*chunk_alloc_cb)(unsigned long size);

    extern "C"
    [[clang::annotate("sandbox", "alias_callback_return", "alloc")]]
    unsigned char* compress_stream(
        stream_write_cb write,
        chunk_alloc_cb alloc,
        void* user_data [[clang::annotate("sandbox", "host_opaque_ptr")]]);

    extern "C" int decompress_stream(
        stream_write_cb write,
        void* user_data [[clang::annotate("sandbox", "host_opaque_ptr")]]);
  )"));
  SAPI_ASSERT_OK_AND_ASSIGN(const auto inline_form, EmitHostAndSandboxeeSrc(R"(
    [[clang::annotate("sandbox", "lifetime_outer_call")]]
    [[clang::annotate("sandbox", "elem_sized_by", "size")]]
    [[clang::annotate("sandbox", "uninitialized")]]
    typedef unsigned char* (*chunk_alloc_cb)(unsigned long size);

    extern "C"
    [[clang::annotate("sandbox", "alias_callback_return", "alloc")]]
    unsigned char* compress_stream(
        int (*write)(
            void* user_data [[clang::annotate("sandbox", "host_opaque_ptr")]],
            const unsigned char* data
                [[clang::annotate("sandbox", "in_ptr")]]
                [[clang::annotate("sandbox", "elem_sized_by", "len")]],
            unsigned long len,
            unsigned long* written [[clang::annotate("sandbox", "out_ptr")]]),
        chunk_alloc_cb alloc,
        void* user_data [[clang::annotate("sandbox", "host_opaque_ptr")]]);

    extern "C" int decompress_stream(
        int (*write)(
            void* user_data [[clang::annotate("sandbox", "host_opaque_ptr")]],
            const unsigned char* data
                [[clang::annotate("sandbox", "in_ptr")]]
                [[clang::annotate("sandbox", "elem_sized_by", "len")]],
            unsigned long len,
            unsigned long* written [[clang::annotate("sandbox", "out_ptr")]]),
        void* user_data [[clang::annotate("sandbox", "host_opaque_ptr")]]);
  )"));

  const size_t inline_sandboxee_end = inline_form.second.rfind("}\n");
  ASSERT_NE(inline_sandboxee_end, std::string::npos);
  EXPECT_THAT(with_typedef.second, StartsWith(inline_form.second.substr(
                                       0, inline_sandboxee_end + 2)));
  EXPECT_THAT(with_typedef.first,
              HasSubstr("sapi_register_callback_stream_write_cb"));
  EXPECT_THAT(with_typedef.first, HasSubstr("sapi_bind_thunk_stream_write_cb"));
  EXPECT_THAT(with_typedef.second, HasSubstr("sapi_invoke_stream_write_cb"));
  EXPECT_THAT(inline_form.first,
              HasSubstr("std::optional<sapi::v::Callback> sapi_cb_write"));
  EXPECT_THAT(inline_form.first,
              Not(HasSubstr("sapi_bind_thunk_stream_write_cb")));
  EXPECT_THAT(inline_form.second,
              Not(HasSubstr("sapi_invoke_stream_write_cb")));
}

// Verifies that redeclaring an unannotated C header callback `typedef` with
// sandbox annotations generates the same host and sandboxee code as declaring
// the annotated `typedef` once, and emits reverse-callback invokers and thunk
// pools only for reversible (scalar-returning) callback typedefs.
TEST_F(SandboxedLibraryEmitterTest,
       RedeclaringUnannotatedCallbackTypedefAttachesAnnotations) {
  SAPI_ASSERT_OK_AND_ASSIGN(const auto redeclared, EmitHostAndSandboxeeSrc(R"(
    typedef int (*stream_writer)(void* other_ctx, const unsigned char*,
                                 unsigned long, unsigned long*);
    typedef unsigned char* (*chunk_allocator)(unsigned long);

    typedef int (*stream_writer)(
        void* user_data [[clang::annotate("sandbox", "host_opaque_ptr")]],
        const unsigned char* data
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "elem_sized_by", "len")]],
        unsigned long len,
        unsigned long* written [[clang::annotate("sandbox", "out_ptr")]]);

    [[clang::annotate("sandbox", "lifetime_outer_call")]]
    [[clang::annotate("sandbox", "elem_sized_by", "size")]]
    [[clang::annotate("sandbox", "uninitialized")]]
    typedef unsigned char* (*chunk_allocator)(unsigned long size);

    extern "C"
    [[clang::annotate("sandbox", "alias_callback_return", "alloc")]]
    unsigned char* compress_stream(
        stream_writer write,
        chunk_allocator alloc,
        void* user_data [[clang::annotate("sandbox", "host_opaque_ptr")]]);

    extern "C" int decompress_stream(
        stream_writer write,
        void* user_data [[clang::annotate("sandbox", "host_opaque_ptr")]]);
  )"));
  SAPI_ASSERT_OK_AND_ASSIGN(const auto single_decl, EmitHostAndSandboxeeSrc(R"(
    typedef int (*stream_writer)(
        void* user_data [[clang::annotate("sandbox", "host_opaque_ptr")]],
        const unsigned char* data
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "elem_sized_by", "len")]],
        unsigned long len,
        unsigned long* written [[clang::annotate("sandbox", "out_ptr")]]);

    [[clang::annotate("sandbox", "lifetime_outer_call")]]
    [[clang::annotate("sandbox", "elem_sized_by", "size")]]
    [[clang::annotate("sandbox", "uninitialized")]]
    typedef unsigned char* (*chunk_allocator)(unsigned long size);

    extern "C"
    [[clang::annotate("sandbox", "alias_callback_return", "alloc")]]
    unsigned char* compress_stream(
        stream_writer write,
        chunk_allocator alloc,
        void* user_data [[clang::annotate("sandbox", "host_opaque_ptr")]]);

    extern "C" int decompress_stream(
        stream_writer write,
        void* user_data [[clang::annotate("sandbox", "host_opaque_ptr")]]);
  )"));

  EXPECT_EQ(redeclared.first, single_decl.first);
  EXPECT_EQ(redeclared.second, single_decl.second);
  EXPECT_THAT(redeclared.first, HasSubstr("sapi_bind_thunk_stream_writer"));
  EXPECT_THAT(redeclared.second, HasSubstr("sapi_invoke_stream_writer"));
  EXPECT_THAT(redeclared.first,
              Not(HasSubstr("sapi_bind_thunk_chunk_allocator")));
  EXPECT_THAT(redeclared.second, HasSubstr("compress_stream"));
  EXPECT_THAT(redeclared.second, HasSubstr("decompress_stream"));
}

// Verifies that when an unannotated library header declares a function taking
// an inline callback parameter (`void (*)(void*, const unsigned char**, ...)`)
// and the annotation file redeclares that function with an inline callback
// whose inner parameters use a pointee typedef and/or sandbox annotations,
// `ConvertFunctionToIR` upgrades the parameter to the redeclared `ParmVarDecl`
// and generates the same code as a single annotated declaration.
TEST_F(SandboxedLibraryEmitterTest,
       RedeclaringFunctionWithInlineCallbackPointeeTypedefAttachesAnnotations) {
  SAPI_ASSERT_OK_AND_ASSIGN(const auto redeclared, EmitHostAndSandboxeeSrc(R"(
    extern "C" void register_sax(
        void (*on_start)(void*, const unsigned char**, const int*,
                         unsigned long));
    extern "C" void register_pointee_only(
        void (*on_attr)(const unsigned char* const*));

    typedef const unsigned char* xml_str_pointee
        [[clang::annotate("sandbox", "in_ptr")]]
        [[clang::annotate("sandbox", "null_terminated")]];

    extern "C" void register_sax(
        [[clang::annotate("sandbox", "callback_idempotent")]]
        void (*on_start)(
            void* ctx [[clang::annotate("sandbox", "host_opaque_ptr")]],
            xml_str_pointee* atts
                [[clang::annotate("sandbox", "in_ptr")]]
                [[clang::annotate("sandbox", "null_terminated")]],
            const int* spans
                [[clang::annotate("sandbox", "in_ptr")]]
                [[clang::annotate("sandbox", "elem_sized_by", "count")]],
            unsigned long count));
    extern "C" void register_pointee_only(
        void (*on_attr)(const xml_str_pointee* single_str));
  )"));
  SAPI_ASSERT_OK_AND_ASSIGN(const auto single_decl, EmitHostAndSandboxeeSrc(R"(
    typedef const unsigned char* xml_str_pointee
        [[clang::annotate("sandbox", "in_ptr")]]
        [[clang::annotate("sandbox", "null_terminated")]];

    extern "C" void register_sax(
        [[clang::annotate("sandbox", "callback_idempotent")]]
        void (*on_start)(
            void* ctx [[clang::annotate("sandbox", "host_opaque_ptr")]],
            xml_str_pointee* atts
                [[clang::annotate("sandbox", "in_ptr")]]
                [[clang::annotate("sandbox", "null_terminated")]],
            const int* spans
                [[clang::annotate("sandbox", "in_ptr")]]
                [[clang::annotate("sandbox", "elem_sized_by", "count")]],
            unsigned long count));
    extern "C" void register_pointee_only(
        void (*on_attr)(const xml_str_pointee* single_str));
  )"));

  EXPECT_EQ(redeclared.first, single_decl.first);
  EXPECT_EQ(redeclared.second, single_decl.second);

  // The annotated redeclaration is also used when its inline callback
  // parameters have only sandbox attributes and no pointee typedef.
  SAPI_ASSERT_OK_AND_ASSIGN(const auto attrs_only_redeclared,
                            EmitHostAndSandboxeeSrc(R"(
    extern "C" void register_spans(void (*cb)(const int*, unsigned long));
    extern "C" void register_spans(
        void (*cb)(
            const int* spans
                [[clang::annotate("sandbox", "in_ptr")]]
                [[clang::annotate("sandbox", "elem_sized_by", "count")]],
            unsigned long count));
  )"));
  SAPI_ASSERT_OK_AND_ASSIGN(const auto attrs_only_single_decl,
                            EmitHostAndSandboxeeSrc(R"(
    extern "C" void register_spans(
        void (*cb)(
            const int* spans
                [[clang::annotate("sandbox", "in_ptr")]]
                [[clang::annotate("sandbox", "elem_sized_by", "count")]],
            unsigned long count));
  )"));
  EXPECT_EQ(attrs_only_redeclared.first, attrs_only_single_decl.first);
  EXPECT_EQ(attrs_only_redeclared.second, attrs_only_single_decl.second);

  // Unannotated C typedefs in the library header (both pointer typedefs and
  // function-pointer typedefs) must not prevent upgrading parameters or return
  // types to annotated redeclarations.
  SAPI_ASSERT_OK_AND_ASSIGN(const auto upgraded_from_raw_typedefs,
                            EmitHostAndSandboxeeSrc(R"(
    typedef const unsigned char* raw_xml_str;
    typedef void (*raw_spans_cb)(const int*, unsigned long);

    extern "C" void parse_with_raw_typedefs(
        raw_xml_str* attrs,
        void (*on_row)(raw_xml_str* row, const int* spans, unsigned long count),
        raw_spans_cb on_spans);
    extern "C" raw_spans_cb get_spans_cb();

    typedef const unsigned char* ann_xml_str
        [[clang::annotate("sandbox", "in_ptr")]]
        [[clang::annotate("sandbox", "null_terminated")]];
    typedef void (*ann_spans_cb)(
        const int* spans
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "elem_sized_by", "count")]],
        unsigned long count);

    extern "C" void parse_with_raw_typedefs(
        ann_xml_str* attrs
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "null_terminated")]],
        void (*on_row)(
            ann_xml_str* row
                [[clang::annotate("sandbox", "in_ptr")]]
                [[clang::annotate("sandbox", "null_terminated")]],
            const int* spans
                [[clang::annotate("sandbox", "in_ptr")]]
                [[clang::annotate("sandbox", "elem_sized_by", "count")]],
            unsigned long count),
        ann_spans_cb on_spans);
    extern "C" ann_spans_cb get_spans_cb();
  )"));
  SAPI_ASSERT_OK_AND_ASSIGN(const auto single_annotated_typedefs,
                            EmitHostAndSandboxeeSrc(R"(
    typedef const unsigned char* ann_xml_str
        [[clang::annotate("sandbox", "in_ptr")]]
        [[clang::annotate("sandbox", "null_terminated")]];
    typedef void (*ann_spans_cb)(
        const int* spans
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "elem_sized_by", "count")]],
        unsigned long count);

    extern "C" void parse_with_raw_typedefs(
        ann_xml_str* attrs
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "null_terminated")]],
        void (*on_row)(
            ann_xml_str* row
                [[clang::annotate("sandbox", "in_ptr")]]
                [[clang::annotate("sandbox", "null_terminated")]],
            const int* spans
                [[clang::annotate("sandbox", "in_ptr")]]
                [[clang::annotate("sandbox", "elem_sized_by", "count")]],
            unsigned long count),
        ann_spans_cb on_spans);
    extern "C" ann_spans_cb get_spans_cb();
  )"));
  EXPECT_EQ(upgraded_from_raw_typedefs.first, single_annotated_typedefs.first);
  EXPECT_EQ(upgraded_from_raw_typedefs.second,
            single_annotated_typedefs.second);
}

// Verifies that when a library header declares functions with raw function
// pointers (both as parameters and as return values) and the annotation file
// redeclares them in the same translation unit using callback typedefs, the
// emitter preserves each callback typedef's reverse invoker and host thunk pool
// and generates the same code as a single typedef-based declaration.
TEST_F(
    SandboxedLibraryEmitterTest,
    RedeclaringFunctionWithCallbackTypedefAfterRawDeclarationEmitsThunkPool) {
  SAPI_ASSERT_OK_AND_ASSIGN(const auto redeclared, EmitHostAndSandboxeeSrc(R"(
    extern "C" int (*get_adder_fn(int which))(int, int);
    extern "C" int apply_fn(int (*cb)(int, int), int a, int b);

    typedef int (*adder_cb)(int a, int b);
    typedef int (*apply_cb)(int a, int b);

    extern "C" adder_cb get_adder_fn(int which);
    extern "C" int apply_fn(apply_cb cb, int a, int b);
  )"));
  SAPI_ASSERT_OK_AND_ASSIGN(const auto single_decl, EmitHostAndSandboxeeSrc(R"(
    typedef int (*adder_cb)(int a, int b);
    typedef int (*apply_cb)(int a, int b);

    extern "C" adder_cb get_adder_fn(int which);
    extern "C" int apply_fn(apply_cb cb, int a, int b);
  )"));

  EXPECT_EQ(redeclared.first, single_decl.first);
  EXPECT_EQ(redeclared.second, single_decl.second);
  EXPECT_THAT(redeclared.first, HasSubstr("sapi_thunk_pool_adder_cb"));
  EXPECT_THAT(redeclared.second, HasSubstr("sapi_invoke_adder_cb"));
  EXPECT_THAT(redeclared.first, HasSubstr("sapi_thunk_pool_apply_cb"));
  EXPECT_THAT(redeclared.second, HasSubstr("sapi_invoke_apply_cb"));
}

// Verifies that `PostParseAllFiles` reports only callback typedefs in the main
// file that are never referenced by any callback parameter.
TEST_F(SandboxedLibraryEmitterTest, UnusedCallbackTypedefIsReported) {
  GeneratorOptions options;
  options.name = "MyLib";
  options.sandboxed_library_gen = true;
  SandboxedLibraryEmitter emitter;
  ASSERT_THAT(
      RunFrontendAction(R"(
    typedef void (*referenced_cb)(
        const unsigned char* buf [[clang::annotate("sandbox", "in_ptr")]]);

    [[clang::annotate("sandbox", "lifetime_outer_call")]]
    [[clang::annotate("sandbox", "elem_sized_by", "size")]]
    typedef unsigned char* (*unused_cb)(unsigned long size);

    extern "C" void compress(referenced_cb sink);
  )",
                        std::make_unique<GeneratorAction>(&emitter, &options)),
      IsOk());

  EXPECT_THAT(emitter.PostParseAllFiles(),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("unused callback typedefs: unused_cb"),
                             Not(HasSubstr("referenced_cb")))));
}

TEST_F(SandboxedLibraryEmitterTest,
       SelfReferentialStructAnnotationMatchesRealStruct) {
  GeneratorOptions options;
  options.name = "MyLib";
  options.sandboxed_library_gen = true;
  SandboxedLibraryEmitter emitter;
  ASSERT_THAT(
      RunFrontendAction(R"(
    struct Node {
      void (*visit)(Node* self, int val);
      Node* next;
    };

    typedef void (*node_visitor)(
        Node* self [[clang::annotate("sandbox", "sandbox_opaque_ptr")]],
        int val);

    inline void sandbox_annotation_1() {
      struct Node {
        node_visitor visit;
        [[clang::annotate("sandbox", "sandbox_opaque_ptr")]] Node* next;
      };
    }

    extern "C" void run_node(
        const Node* n [[clang::annotate("sandbox", "in_ptr")]]);
  )",
                        std::make_unique<GeneratorAction>(&emitter, &options)),
      IsOk());

  EXPECT_THAT(emitter.PostParseAllFiles(), IsOk());
}

// Verifies that a callback typedef referenced only by a function marked
// `SANDBOX_UNSUPPORTED` is still counted as referenced (does not trigger an
// unused-typedef error), while pruning its reverse invoker and thunk pool.
TEST_F(SandboxedLibraryEmitterTest,
       CallbackTypedefUsedOnlyByUnsupportedFunctionIsNotReported) {
  SAPI_ASSERT_OK_AND_ASSIGN(const auto emitted, EmitHostAndSandboxeeSrc(R"(
    struct ByVal {
      long a;
      long b;
      long c;
    };
    typedef void (*by_val_cb)(ByVal s);
    typedef int (*ignored_reversible_cb)(const int* x);
    typedef int (*active_const_ptr_cb)(const int* x);

    [[clang::annotate("sandbox", "lifetime_outer_call")]]
    [[clang::annotate("sandbox", "elem_sized_by", "size")]]
    typedef unsigned char* (*chunk_allocator)(unsigned long size);

    extern "C" [[clang::annotate("sandbox", "unsupported", "unneeded")]]
    void compress(chunk_allocator alloc);
    extern "C" [[clang::annotate("sandbox", "unsupported", "unneeded")]]
    void ignored_with_cb(ignored_reversible_cb cb);
    extern "C" [[clang::annotate("sandbox", "unsupported", "by-value struct")]]
    void ignored_by_val(by_val_cb cb);
    extern "C" int active_with_cb(active_const_ptr_cb cb);
  )"));

  EXPECT_THAT(emitted.first,
              Not(HasSubstr("sapi_bind_thunk_ignored_reversible_cb")));
  EXPECT_THAT(emitted.second,
              Not(HasSubstr("sapi_invoke_ignored_reversible_cb")));
  EXPECT_THAT(emitted.first, Not(HasSubstr("sapi_bind_thunk_by_val_cb")));
  EXPECT_THAT(emitted.second, Not(HasSubstr("sapi_invoke_by_val_cb")));
  EXPECT_THAT(emitted.first, HasSubstr("sapi_bind_thunk_active_const_ptr_cb"));
  EXPECT_THAT(emitted.second, HasSubstr("sapi_invoke_active_const_ptr_cb"));
}

TEST_F(SandboxedLibraryEmitterTest,
       UnsupportedOverloadInAnnotationFileSkipsMatchingHeaderOverload) {
  GeneratorOptions options;
  options.name = "MyLib";
  options.sandboxed_library_gen = true;
  options.limit_scan_depth = true;
  options.in_files = {"annotations.cc", "header.h"};
  SandboxedLibraryEmitter emitter;
  ASSERT_THAT(
      RunClangTool({"tool", "-fsyntax-only", "--std=c++20", "-I.", "-Wno-error",
                    "annotations.cc"},
                   {{"annotations.cc", R"(
                     union BadUnion { int a; float b; };
                     int overloaded(int x);
                     [[clang::annotate("sandbox", "unsupported", "union arg")]]
                     int overloaded(BadUnion* u);
                   )"}},
                   std::make_unique<GeneratorAction>(&emitter, &options)),
      IsOk());
  ASSERT_THAT(
      RunClangTool({"tool", "-fsyntax-only", "--std=c++20", "-I.", "-Wno-error",
                    "header.h"},
                   {{"header.h", R"(
                     union BadUnion { int a; float b; };
                     int overloaded(int x);
                     int overloaded(BadUnion* u);
                   )"}},
                   std::make_unique<GeneratorAction>(&emitter, &options)),
      IsOk());
  ASSERT_THAT(emitter.PostParseAllFiles(), IsOk());
  SAPI_ASSERT_OK_AND_ASSIGN(std::string host_src, emitter.EmitHostSrc(options));
  EXPECT_THAT(host_src, HasSubstr("_Z10overloadedi(int x)"));
  EXPECT_THAT(host_src, Not(HasSubstr("BadUnion")));
}

TEST_F(SandboxedLibraryEmitterTest,
       UnsupportedRedeclarationAfterHeaderDeclarationSkipsFunction) {
  GeneratorOptions options;
  options.name = "MyLib";
  options.sandboxed_library_gen = true;
  options.limit_scan_depth = true;
  options.in_files = {"annotations.cc", "header.h"};
  SandboxedLibraryEmitter emitter;
  ASSERT_THAT(
      RunClangTool({"tool", "-fsyntax-only", "--std=c++20", "-I.", "-Wno-error",
                    "annotations.cc"},
                   {{"header.h", R"(
                     extern "C" int exported_func(int x);
                     extern "C" int take_raw_fd(int fd);
                     extern "C" void unannotated_ptr(void* p);
                   )"},
                    {"annotations.cc", R"(
                     #include "header.h"
                     extern "C" [[clang::annotate("sandbox", "unsupported", "raw fd")]]
                     int take_raw_fd(int fd);
                     extern "C" [[clang::annotate("sandbox", "unsupported", "raw void*")]]
                     void unannotated_ptr(void* p);
                   )"}},
                   std::make_unique<GeneratorAction>(&emitter, &options)),
      IsOk());
  ASSERT_THAT(emitter.PostParseAllFiles(), IsOk());
  SAPI_ASSERT_OK_AND_ASSIGN(std::string host_src, emitter.EmitHostSrc(options));
  EXPECT_THAT(host_src, HasSubstr("exported_func"));
  EXPECT_THAT(host_src, Not(HasSubstr("take_raw_fd")));
  EXPECT_THAT(host_src, Not(HasSubstr("unannotated_ptr")));
}

TEST_F(SandboxedLibraryEmitterTest, StaticAndInlineHeaderFunctionsAreSkipped) {
  SAPI_ASSERT_OK_AND_ASSIGN(const auto emitted, EmitHostAndSandboxeeSrc(R"(
    static inline int static_inline_helper(int* p) { return *p; }
    inline int inline_helper(int* p) { return *p; }
    extern "C" int forward_declared_inline(int* p);
    inline int forward_declared_inline(int* p) { return *p; }
    static int static_helper(int* p) { return *p; }
    extern "C" int exported_func(int x);
  )"));
  EXPECT_THAT(emitted.first, HasSubstr("exported_func"));
  EXPECT_THAT(emitted.first, Not(HasSubstr("static_inline_helper")));
  EXPECT_THAT(emitted.first, Not(HasSubstr("inline_helper")));
  EXPECT_THAT(emitted.first, Not(HasSubstr("forward_declared_inline")));
  EXPECT_THAT(emitted.first, Not(HasSubstr("static_helper")));
}

TEST_F(SandboxedLibraryEmitterTest,
       MultiLevelPointerWithPointeeContractEmission) {
  GeneratorOptions options;
  options.name = "MyLib";
  options.sandboxed_library_gen = true;
  SandboxedLibraryEmitter emitter;
  ASSERT_THAT(
      RunFrontendAction(R"(
    struct DbHandle;

    typedef DbHandle* db_handle_pointee
        [[clang::annotate("sandbox", "sandbox_opaque_ptr")]];

    typedef int* row_pointee
        [[clang::annotate("sandbox", "inout_ptr")]]
        [[clang::annotate("sandbox", "elem_sized_by", "cols")]];

    typedef row_pointee* matrix_pointee
        [[clang::annotate("sandbox", "inout_ptr")]]
        [[clang::annotate("sandbox", "elem_sized_by", "rows")]];

    extern "C" int open_db(
        db_handle_pointee* out_db
            [[clang::annotate("sandbox", "out_ptr")]]);

    extern "C" void transform_matrix_handle(
        matrix_pointee* matrix_ptr
            [[clang::annotate("sandbox", "inout_ptr")]],
        unsigned long rows,
        unsigned long cols);
  )",
                        std::make_unique<GeneratorAction>(&emitter, &options)),
      IsOk());

  ASSERT_THAT(emitter.PostParseAllFiles(), IsOk());
  SAPI_ASSERT_OK_AND_ASSIGN(std::string host_src, emitter.EmitHostSrc(options));
  EXPECT_THAT(host_src, HasSubstr("sapi_remote_out_db"));
  EXPECT_THAT(host_src, HasSubstr("sapi_owned_matrix_ptr"));
  EXPECT_THAT(host_src, HasSubstr("sapi_tables_matrix_ptr"));
  EXPECT_THAT(host_src, HasSubstr("sapi_sync_out_matrix_ptr"));
}

TEST_F(SandboxedLibraryEmitterTest, UnusedPointeeContractIsReported) {
  GeneratorOptions options;
  options.name = "MyLib";
  options.sandboxed_library_gen = true;
  SandboxedLibraryEmitter emitter;
  ASSERT_THAT(
      RunFrontendAction(R"(
    struct DbHandle;

    typedef DbHandle* referenced_pointee
        [[clang::annotate("sandbox", "sandbox_opaque_ptr")]];

    typedef int* transitive_leaf_pointee
        [[clang::annotate("sandbox", "inout_ptr")]]
        [[clang::annotate("sandbox", "elem_sized_by", "cols")]];

    typedef transitive_leaf_pointee* outer_matrix_pointee
        [[clang::annotate("sandbox", "inout_ptr")]]
        [[clang::annotate("sandbox", "elem_sized_by", "rows")]];

    typedef int* unused_inner_pointee [[clang::annotate("sandbox", "out_ptr")]];
    typedef unused_inner_pointee* unused_outer_pointee
        [[clang::annotate("sandbox", "out_ptr")]];

    extern "C" int open_db(
        referenced_pointee* out_db
            [[clang::annotate("sandbox", "out_ptr")]]);

    extern "C" void transform_matrix(
        outer_matrix_pointee* matrix
            [[clang::annotate("sandbox", "inout_ptr")]],
        unsigned long rows,
        unsigned long cols);
  )",
                        std::make_unique<GeneratorAction>(&emitter, &options)),
      IsOk());

  EXPECT_THAT(
      emitter.PostParseAllFiles(),
      StatusIs(absl::StatusCode::kInvalidArgument,
               AllOf(HasSubstr("unused pointee typedefs: "
                               "unused_inner_pointee, unused_outer_pointee"),
                     Not(HasSubstr("referenced_pointee")),
                     Not(HasSubstr("transitive_leaf_pointee")),
                     Not(HasSubstr("outer_matrix_pointee")))));
}

TEST_F(SandboxedLibraryEmitterTest,
       NonConstAndInPlaceMutableNullTerminatedArrays) {
  GeneratorOptions options;
  options.name = "MyLib";
  options.sandboxed_library_gen = true;
  SandboxedLibraryEmitter emitter;
  ASSERT_THAT(
      RunFrontendAction(R"(
    extern "C" int read_non_const_str(
        char* in_str [[clang::annotate("sandbox", "in_ptr")]]
                     [[clang::annotate("sandbox", "null_terminated")]],
        unsigned char* ustr [[clang::annotate("sandbox", "in_ptr")]]
                            [[clang::annotate("sandbox", "null_terminated")]]);

    extern "C" void munge_in_place_str(
        char* io_str [[clang::annotate("sandbox", "inout_ptr")]]
                     [[clang::annotate("sandbox", "null_terminated")]],
        int* codes [[clang::annotate("sandbox", "inout_ptr")]]
                   [[clang::annotate("sandbox", "null_terminated")]]);
  )",
                        std::make_unique<GeneratorAction>(&emitter, &options)),
      IsOk());

  ASSERT_THAT(emitter.PostParseAllFiles(), IsOk());
  SAPI_ASSERT_OK_AND_ASSIGN(std::string host_src, emitter.EmitHostSrc(options));
  EXPECT_THAT(host_src,
              HasSubstr("sapi::lwbox::NullTerminatedByteSize(in_str)"));
  EXPECT_THAT(host_src, HasSubstr("sapi_tmp_in_str.PtrBefore()"));
  EXPECT_THAT(
      host_src,
      Not(HasSubstr("reinterpret_cast<char*>(in_str) + sapi_tmp_in_str")));
  EXPECT_THAT(host_src, HasSubstr("sapi::lwbox::NullTerminatedByteSize(ustr)"));
  EXPECT_THAT(host_src, HasSubstr("sapi_tmp_io_str.PtrBoth()"));
  EXPECT_THAT(host_src, HasSubstr("sapi_tmp_codes.PtrBoth()"));
  EXPECT_THAT(
      host_src,
      ContainsRegex(
          R"(memset\(reinterpret_cast<char\*>\(io_str\) \+\s*sapi_tmp_io_str\.GetSize\(\)\s*-\s*sizeof\(\*io_str\))"));
  // For `int*`, the restored zero sentinel spans a whole element.
  EXPECT_THAT(
      host_src,
      ContainsRegex(
          R"(memset\(reinterpret_cast<char\*>\(codes\) \+\s*sapi_tmp_codes\.GetSize\(\)\s*-\s*sizeof\(\*codes\),\s*0,\s*sizeof\(\*codes\)\))"));
}

TEST_F(SandboxedLibraryEmitterTest,
       SingleStructPointerInfersStructSyncFromAnnotateStruct) {
  GeneratorOptions options;
  options.name = "MyLib";
  options.sandboxed_library_gen = true;
  SandboxedLibraryEmitter emitter;
  ASSERT_THAT(
      RunFrontendAction(R"(
    struct Packet {
      const char* tag;
      int* values;
      void* raw_payload;
      unsigned long count;
    };

    inline void sandbox_annotation_1() {
      struct Packet {
        [[clang::annotate("sandbox", "null_terminated")]] const char* tag;
        [[clang::annotate("sandbox", "elem_sized_by", "count")]] int* values;
        [[clang::annotate("sandbox", "byte_sized_by", "count")]]
        void* raw_payload;
        unsigned long count;
      };
    }

    extern "C" int inspect_packet(
        const Packet* pkt [[clang::annotate("sandbox", "in_ptr")]]);

    extern "C" int mutate_packet(
        Packet* pkt [[clang::annotate("sandbox", "inout_ptr")]]);
  )",
                        std::make_unique<GeneratorAction>(&emitter, &options)),
      IsOk());

  ASSERT_THAT(emitter.PostParseAllFiles(), IsOk());
  SAPI_ASSERT_OK_AND_ASSIGN(std::string host_src, emitter.EmitHostSrc(options));
  EXPECT_THAT(host_src, HasSubstr("sapi_sb_copy_pkt_tag"));
  EXPECT_THAT(host_src,
              HasSubstr("sapi::lwbox::NullTerminatedByteSize(pkt->tag)"));
  EXPECT_THAT(host_src, HasSubstr("sapi_sb_copy_pkt_values"));
  EXPECT_THAT(host_src, HasSubstr("sapi_sb_copy_pkt_raw_payload"));
  // The in-out `values` pointee is copied back into host memory, but the
  // `const char*` `tag` is never written back.
  EXPECT_THAT(
      host_src,
      ContainsRegex(
          R"(SyncFromSandboxToHost\(\s*\*sandbox,\s*reinterpret_cast<uintptr_t>\(sapi_sb_copy_pkt_values\))"));
  EXPECT_THAT(
      host_src,
      Not(ContainsRegex(
          R"(SyncFromSandboxToHost\(\s*\*sandbox,\s*reinterpret_cast<uintptr_t>\(sapi_sb_copy_pkt_tag\))")));
}

TEST_F(SandboxedLibraryEmitterTest, InOutCountCapacityUsesCapturedPreCallSize) {
  GeneratorOptions options;
  options.name = "MyLib";
  options.sandboxed_library_gen = true;
  SandboxedLibraryEmitter emitter;
  ASSERT_THAT(
      RunFrontendAction(R"(
    extern "C" int compress_buf(
        char* dst [[clang::annotate("sandbox", "out_ptr")]]
                  [[clang::annotate("sandbox", "byte_sized_by_outparam",
                                    "*dst_len", "*dst_len")]],
        unsigned long* dst_len [[clang::annotate("sandbox", "inout_ptr")]]);

    extern "C" int fill_items(
        int* items [[clang::annotate("sandbox", "out_ptr")]]
                   [[clang::annotate("sandbox", "elem_sized_by", "*count")]],
        unsigned long* count [[clang::annotate("sandbox", "inout_ptr")]]);
  )",
                        std::make_unique<GeneratorAction>(&emitter, &options)),
      IsOk());

  ASSERT_THAT(emitter.PostParseAllFiles(), IsOk());
  SAPI_ASSERT_OK_AND_ASSIGN(std::string host_src, emitter.EmitHostSrc(options));
  EXPECT_THAT(host_src,
              HasSubstr("size_t sapi_cap_size = sapi_tmp_dst.GetSize();"));
  EXPECT_THAT(host_src,
              HasSubstr("size_t sapi_cap_size = sapi_tmp_items.GetSize();"));
  EXPECT_THAT(
      host_src,
      ContainsRegex(
          R"(size_t sapi_final_size =\s*\(count == nullptr\s*\?\s*0\s*:\s*sandbox->CheckedMultiply\(\s*sizeof\(\*items\),\s*sapi::lwbox::CheckedToSizeT\(\*count\)\)\);)"));
  EXPECT_THAT(host_src, HasSubstr("sapi::lwbox::CheckedToSizeT(*dst_len)"));
}

TEST_F(SandboxedLibraryEmitterTest, LifetimeMallocEmitsHostCopyAndSandboxFree) {
  GeneratorOptions options;
  options.name = "MyLib";
  options.sandboxed_library_gen = true;
  SandboxedLibraryEmitter emitter;
  ASSERT_THAT(
      RunFrontendAction(R"(
    struct MemIo {
      unsigned long size;
      void* memory;
      int flags;
    };

    inline void sandbox_annotation_1() {
      struct MemIo {
        unsigned long size;
        [[clang::annotate("sandbox", "byte_sized_by", "size")]]
        [[clang::annotate("sandbox", "lifetime_malloc")]] void* memory;
        int flags;
      };
    }

    extern "C" [[clang::annotate("sandbox", "out_ptr")]]
    [[clang::annotate("sandbox", "null_terminated")]]
    [[clang::annotate("sandbox", "lifetime_malloc")]]
    char* alloc_greeting(
        int** out_arr [[clang::annotate("sandbox", "out_ptr")]]
                      [[clang::annotate("sandbox", "elem_sized_by", "*out_n")]]
                      [[clang::annotate("sandbox", "lifetime_malloc")]],
        unsigned long* out_n [[clang::annotate("sandbox", "out_ptr")]],
        MemIo* info [[clang::annotate("sandbox", "out_ptr")]]);

    extern "C" [[clang::annotate("sandbox", "out_ptr")]]
    [[clang::annotate("sandbox", "uninitialized")]]
    [[clang::annotate("sandbox", "elem_sized_by", "n")]]
    [[clang::annotate("sandbox", "lifetime_malloc")]]
    int* alloc_uninit_ints(unsigned long n);
  )",
                        std::make_unique<GeneratorAction>(&emitter, &options)),
      IsOk());

  ASSERT_THAT(emitter.PostParseAllFiles(), IsOk());
  SAPI_ASSERT_OK_AND_ASSIGN(std::string host_src, emitter.EmitHostSrc(options));
  // The host copies each callee-allocated buffer out of the sandboxee and then
  // frees the sandboxee allocation.
  EXPECT_THAT(host_src, HasSubstr("sapi::lwbox::ReadNullTerminatedArray<"));
  EXPECT_THAT(host_src, HasSubstr("sapi::lwbox::SyncFromSandboxToHost("));
  EXPECT_THAT(host_src, HasSubstr("sandbox->rpc_channel()->Free("));
  // The `T**` slot and the `OUT` struct are zeroed and sent to the sandboxee
  // (`PtrBoth()`). Thus an early error return reads back nullptr, and no caller
  // data goes into the sandboxee.
  EXPECT_THAT(host_src, HasSubstr("sapi_tmp_out_arr.PtrBoth()"));
  EXPECT_THAT(host_src, HasSubstr("sapi_tmp_info.PtrBoth()"));
  EXPECT_THAT(host_src,
              ContainsRegex(R"(sapi_tmp_info\(\s*\(struct MemIo\)\{\}\))"));
  // The `uninitialized` buffer of `alloc_uninit_ints` (sized by `n`) is freed
  // without a copy to the host.
  EXPECT_THAT(
      host_src,
      ContainsRegex(R"(CheckedToSizeT\(n\)[^}]*rpc_channel\(\)->Free\()"));
  EXPECT_THAT(
      host_src,
      Not(ContainsRegex(R"(CheckedToSizeT\(n\)[^}]*SyncFromSandboxToHost)")));
}

using SandboxedLibraryEmitterErrorTest = SandboxedLibraryEmitterTest;

TEST_F(SandboxedLibraryEmitterErrorTest, ReturnsIntAnnotatedUninitialized) {
  GeneratorOptions options;
  options.name = "MyLib";
  SandboxedLibraryEmitter emitter;
  EXPECT_THAT(RunFrontendAction(
                  R"cc(
                    extern "C"
                        [[clang::annotate("sandbox", "uninitialized")]] int
                        returns_int_uninitialized(int);
                  )cc",
                  std::make_unique<GeneratorAction>(&emitter, &options)),
              // TODO: update `RunFrontendAction` to include diagnostic detail
              // with a DiagnosticConsumer.
              StatusIs(absl::StatusCode::kUnknown,
                       HasSubstr("Tool invocation failed")));
}

TEST_F(SandboxedLibraryEmitterErrorTest, PointerParamAnnotatedUninitialized) {
  GeneratorOptions options;
  options.name = "MyLib";
  SandboxedLibraryEmitter emitter;
  EXPECT_THAT(RunFrontendAction(
                  R"cc(
                    extern "C" void pointer_param_uninitialized(
                        // raise an error for this case, since the user could
                        // have just changed inout -> out, instead of using
                        // uninitialized
                        int* p [[clang::annotate("sandbox", "inout_ptr")]]
                        [[clang::annotate("sandbox", "uninitialized")]]);
                  )cc",
                  std::make_unique<GeneratorAction>(&emitter, &options)),
              StatusIs(absl::StatusCode::kUnknown,
                       HasSubstr("Tool invocation failed")));
}

TEST_F(SandboxedLibraryEmitterErrorTest,
       CallbackReturnsIntAnnotatedUninitialized) {
  GeneratorOptions options;
  options.name = "MyLib";
  SandboxedLibraryEmitter emitter;
  EXPECT_THAT(
      RunFrontendAction(
          R"cc(
            extern "C" void fp_callback_returns_int_uninitialized(
                [[clang::annotate("sandbox",
                                  "uninitialized")]] int (*callback)(int));
          )cc",
          std::make_unique<GeneratorAction>(&emitter, &options)),
      StatusIs(absl::StatusCode::kUnknown,
               HasSubstr("Tool invocation failed")));
}

TEST_F(SandboxedLibraryEmitterErrorTest, CallbackPointerParamNoDirection) {
  GeneratorOptions options;
  options.name = "MyLib";
  SandboxedLibraryEmitter emitter;
  EXPECT_THAT(RunFrontendAction(
                  R"cc(
                    extern "C" void func_with_cb(void (*cb)(int* out));
                  )cc",
                  std::make_unique<GeneratorAction>(&emitter, &options)),
              StatusIs(absl::StatusCode::kUnknown,
                       HasSubstr("Tool invocation failed")));
}

TEST_F(SandboxedLibraryEmitterErrorTest, CallbackConstOutParam) {
  GeneratorOptions options;
  options.name = "MyLib";
  SandboxedLibraryEmitter emitter;
  EXPECT_THAT(
      RunFrontendAction(
          R"cc(
            extern "C" void func_with_cb(void (*cb)(
                const int* out [[clang::annotate("sandbox", "out_ptr")]]));
          )cc",
          std::make_unique<GeneratorAction>(&emitter, &options)),
      StatusIs(absl::StatusCode::kUnknown,
               HasSubstr("Tool invocation failed")));
}

TEST_F(SandboxedLibraryEmitterErrorTest, CallbackNullTerminatedOutParam) {
  GeneratorOptions options;
  options.name = "MyLib";
  SandboxedLibraryEmitter emitter;
  EXPECT_THAT(
      RunFrontendAction(
          R"cc(
            extern "C" void func_with_cb(void (*cb)(
                char* str [[clang::annotate("sandbox", "null_terminated")]]
                [[clang::annotate("sandbox", "out_ptr")]]));
          )cc",
          std::make_unique<GeneratorAction>(&emitter, &options)),
      StatusIs(absl::StatusCode::kUnknown,
               HasSubstr("Tool invocation failed")));
}

TEST_F(SandboxedLibraryEmitterErrorTest,
       CallbackParamAliasesNonExistentOuterParam) {
  GeneratorOptions options;
  options.name = "MyLib";
  SandboxedLibraryEmitter emitter;
  ASSERT_THAT(
      RunFrontendAction(
          R"cc(
            extern "C" void callback_param_aliases_non_existent(
                void (*cb)(void* cb_closure
                           [[clang::annotate("sandbox", "host_opaque_ptr")]]
                           [[clang::annotate("sandbox", "alias_ptr",
                                             "non_existent")]],
                           int val),
                int val);
          )cc",
          std::make_unique<GeneratorAction>(&emitter, &options)),
      IsOk());

  EXPECT_THAT(emitter.PostParseAllFiles(),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("alias_ptr references non-existent parameter "
                                 "non_existent")));
}

TEST_F(SandboxedLibraryEmitterErrorTest,
       CallbackParamAliasesNonPointerOuterParam) {
  GeneratorOptions options;
  options.name = "MyLib";
  SandboxedLibraryEmitter emitter;
  ASSERT_THAT(
      RunFrontendAction(
          R"cc(
            extern "C" void callback_param_aliases_non_pointer(
                void (*cb)(void* cb_closure
                           [[clang::annotate("sandbox", "host_opaque_ptr")]]
                           [[clang::annotate("sandbox", "alias_ptr",
                                             "not_a_pointer")]],
                           int val),
                int not_a_pointer);
          )cc",
          std::make_unique<GeneratorAction>(&emitter, &options)),
      IsOk());

  EXPECT_THAT(emitter.PostParseAllFiles(),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("alias_ptr references non-pointer parameter "
                                 "not_a_pointer")));
}

TEST_F(SandboxedLibraryEmitterErrorTest, CallbackParamAliasesGlobalVariable) {
  GeneratorOptions options;
  options.name = "MyLib";
  SandboxedLibraryEmitter emitter;
  EXPECT_THAT(
      RunFrontendAction(
          R"cc(
            extern char* optarg;

            extern "C" void callback_param_aliases_libc_global(void (*cb)(
                char* optarg_alias [[clang::annotate("sandbox", "in_ptr")]]
                [[clang::annotate("sandbox", "alias_ptr", "optarg")]],
                int val));
          )cc",
          std::make_unique<GeneratorAction>(&emitter, &options)),
      StatusIs(absl::StatusCode::kUnknown,
               HasSubstr("Tool invocation failed")));
}

TEST_F(SandboxedLibraryEmitterErrorTest,
       CallbackParamAliasesNonHostOpaqueOuterParam) {
  GeneratorOptions options;
  options.name = "MyLib";
  SandboxedLibraryEmitter emitter;
  ASSERT_THAT(
      RunFrontendAction(
          R"cc(
            extern "C" void callback_alias_non_host_opaque(
                void (*cb)(void* cb_closure
                           [[clang::annotate("sandbox", "host_opaque_ptr")]]
                           [[clang::annotate("sandbox", "alias_ptr",
                                             "input_ptr")]],
                           int val),
                const int* input_ptr [[clang::annotate("sandbox", "in_ptr")]]);
          )cc",
          std::make_unique<GeneratorAction>(&emitter, &options)),
      IsOk());

  EXPECT_THAT(emitter.PostParseAllFiles(),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("alias_ptr references parameter input_ptr "
                                 "which is not a host opaque pointer")));
}

TEST_F(SandboxedLibraryEmitterErrorTest,
       CallbackTypedefTakingSyncedStructInStructFieldIsRejected) {
  GeneratorOptions options;
  options.name = "MyLib";
  SandboxedLibraryEmitter emitter;
  ASSERT_THAT(
      RunFrontendAction(
          R"cc(
            struct Payload {
              const char* msg;
            };
            typedef void (*payload_cb)(Payload* p [[clang::annotate(
                "sandbox",
                "in_ptr")]] [[clang::annotate("sandbox", "struct_sync", "b1",
                                              "{p->msg", "in_ptr}", "$")]]);
            struct Holder {
              payload_cb cb;
            };
            inline void sandbox_annotation_1() {
              struct Holder {
                payload_cb cb;
              };
            }
            extern "C" void register_holder(
                Holder* h [[clang::annotate("sandbox", "in_ptr")]]);
          )cc",
          std::make_unique<GeneratorAction>(&emitter, &options)),
      StatusIs(absl::StatusCode::kUnknown,
               HasSubstr("Tool invocation failed")));
}

TEST_F(SandboxedLibraryEmitterErrorTest,
       CallbackSizingExpressionsReferencingPointerParametersAreRejected) {
  int case_idx = 0;
  auto check_rejected = [&](absl::string_view code, absl::string_view substr) {
    set_input_file(absl::StrCat("cb_size_case_", case_idx++, ".cc"));
    GeneratorOptions options;
    options.name = "MyLib";
    SandboxedLibraryEmitter emitter;
    ASSERT_THAT(RunFrontendAction(code, std::make_unique<GeneratorAction>(
                                            &emitter, &options)),
                IsOk());
    EXPECT_THAT(
        emitter.PostParseAllFiles(),
        StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr(substr)));
  };

  check_rejected(
      R"cc(
        extern "C" void run_cb(void (*cb)(
            const int* data [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "elem_sized_by", "*len")]],
            const unsigned long* len [[clang::annotate("sandbox", "in_ptr")]]));
      )cc",
      "callback cb parameter data: callback sizing expression '*len' cannot "
      "reference non-scalar parameter len");

  check_rejected(
      R"cc(
        typedef void (*fill_cb)(
            int* dst
            [[clang::annotate("sandbox", "out_ptr")]] [[clang::annotate(
                "sandbox", "elem_sized_by_outparam", "*len", "*len")]],
            unsigned long* len [[clang::annotate("sandbox", "inout_ptr")]]);
        extern "C" fill_cb get_fill_cb();
      )cc",
      "callback typedef fill_cb parameter dst: callback sizing expression "
      "'*len' cannot reference non-scalar parameter len");

  check_rejected(
      R"cc(
        extern "C" void run_compound_cb(void (*cb)(
            const char* data [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "byte_sized_by", "*len * 4")]],
            const unsigned long* len [[clang::annotate("sandbox", "in_ptr")]]));
      )cc",
      "callback cb parameter data: callback sizing expression '*len * 4' "
      "cannot reference non-scalar parameter len");

  check_rejected(
      R"cc(
        [[clang::annotate("sandbox", "lifetime_outer_call")]] [[clang::annotate(
            "sandbox", "elem_sized_by",
            "*out_len")]] typedef unsigned char* (*alloc_cb)(unsigned long*
                                                                 out_len
                                                             [[clang::annotate(
                                                                 "sandbox",
                                                                 "out_ptr")]]);
        extern "C" void use_alloc(alloc_cb cb);
      )cc",
      "callback cb return value: callback sizing expression '*out_len' cannot "
      "reference non-scalar parameter out_len");

  // Scalar capacity (`cap`) and unevaluated `sizeof(*dst)` remain allowed.
  set_input_file("cb_size_valid.cc");
  GeneratorOptions ok_options;
  ok_options.name = "MyLib";
  SandboxedLibraryEmitter ok_emitter;
  ASSERT_THAT(
      RunFrontendAction(
          R"cc(
            extern "C" void run_valid_cb(void (*cb)(
                int* dst [[clang::annotate("sandbox", "out_ptr")]]
                [[clang::annotate("sandbox", "byte_sized_by_outparam", "*len",
                                  "cap * sizeof(*dst)")]],
                unsigned long* len [[clang::annotate("sandbox", "out_ptr")]],
                unsigned long cap));
          )cc",
          std::make_unique<GeneratorAction>(&ok_emitter, &ok_options)),
      IsOk());
  EXPECT_THAT(ok_emitter.PostParseAllFiles(), IsOk());
}

TEST_F(SandboxedLibraryEmitterTest,
       EmitsNestedStructAnnotationsSizedStructArrayAndElemSizedByBinding) {
  GeneratorOptions options;
  options.name = "MyLib";
  options.out_file = "my_lib.h";
  options.sandboxed_library_gen = true;
  SandboxedLibraryEmitter emitter;

  ASSERT_THAT(
      RunFrontendAction(
          R"cc(
            struct InnerSlice {
              int* data;
              unsigned long len;
            };
            struct OuterPacket {
              const char* tag;
              InnerSlice inner;
            };
            inline void sandbox_annotation_1() {
              struct InnerSlice {
                int* data [[clang::annotate("sandbox", "elem_sized_by", "len")]];
                unsigned long len;
              };
            }
            inline void sandbox_annotation_2() {
              struct OuterPacket {
                const char* tag [[clang::annotate("sandbox",
                                                  "null_"
                                                  "terminated")]];
                InnerSlice inner;
              };
            }
            extern "C" int process_packets(
                OuterPacket* packets [[clang::annotate("sandbox", "inout_ptr")]]
                [[clang::annotate("sandbox", "elem_sized_by", "count")]],
                unsigned long count,
                int* bound_elems
                [[clang::annotate("sandbox", "out_ptr")]] [[clang::annotate(
                    "sandbox", "elem_sized_by_binding", "ctx", "$elem_count")]],
                void* ctx [[clang::annotate("sandbox", "sandbox_opaque_ptr")]]);
          )cc",
          std::make_unique<GeneratorAction>(&emitter, &options)),
      IsOk());
  ASSERT_THAT(emitter.PostParseAllFiles(), IsOk());

  SAPI_ASSERT_OK_AND_ASSIGN(std::string host_src, emitter.EmitHostSrc(options));
  EXPECT_THAT(host_src, HasSubstr("sapi_structs_packets[sapi_i].inner.data"));
  EXPECT_THAT(host_src, HasSubstr("packets[sapi_i].inner.len"));
  EXPECT_THAT(CollapseWhitespace(host_src),
              HasSubstr("sapi::lwbox::ContextBindingRegistry::Instance()"
                        "->GetSize(*sandbox, ctx, \"elem_count\")"));
}

TEST_F(SandboxedLibraryEmitterTest,
       EmitsExplicitStructSyncOnSizedArrayAndMemberSizedByBinding) {
  GeneratorOptions options;
  options.name = "MyLib";
  options.out_file = "my_lib.h";
  options.sandboxed_library_gen = true;
  SandboxedLibraryEmitter emitter;

  ASSERT_THAT(
      RunFrontendAction(
          R"cc(
            struct BoundInner {
              int ncid;
              int varid;
              unsigned long rows;
              int* data;
            };
            struct LabeledPacket {
              char* label;
              const int* retained_data;
              unsigned long retained_len;
              BoundInner bound;
            };
            inline void sandbox_annotation_1() {
              struct BoundInner {
                int ncid;
                int varid;
                unsigned long rows;
                int* data
                    [[clang::annotate("sandbox", "elem_sized_by_binding",
                                      "sapi::lwbox::CompositeKey(ncid, varid)",
                                      "rows * $elem_count")]];
              };
            }
            inline void sandbox_annotation_2() {
              struct LabeledPacket {
                char* label [[clang::annotate("sandbox", "null_terminated")]];
                const int* retained_data [[clang::annotate(
                    "sandbox", "elem_sized_by", "retained_len")]];
                unsigned long retained_len;
                BoundInner bound;
              };
            }
            extern "C"
                [[clang::annotate("sandbox", "sandbox_opaque_ptr")]] void*
                register_and_fill_packets(
                    LabeledPacket* pkts
                    [[clang::annotate("sandbox", "inout_ptr")]]
                    [[clang::annotate("sandbox", "elem_sized_by", "count")]]
                    [[clang::annotate("sandbox", "struct_sync", "L1",
                                      "{pkts->label", "inout_ptr}",
                                      "{pkts->retained_data", "in_ptr",
                                      "retain_and_bind(\"$return\")}",
                                      "{pkts->bound.data", "out_ptr}", "$")]],
                    unsigned long count,
                    LabeledPacket* single_pkt
                    [[clang::annotate("sandbox", "inout_ptr")]]);
          )cc",
          std::make_unique<GeneratorAction>(&emitter, &options)),
      IsOk());
  ASSERT_THAT(emitter.PostParseAllFiles(), IsOk());

  SAPI_ASSERT_OK_AND_ASSIGN(std::string host_src, emitter.EmitHostSrc(options));
  EXPECT_THAT(
      host_src,
      AllOf(
          HasSubstr("memset(reinterpret_cast<char*>(pkts[sapi_i].label)"),
          ContainsRegex(
              R"(RetainPointer\(\s*(\*sandbox,\s*)?sapi_ret_arg\.GetValue\(\),\s*absl::StrCat\("L1_pkts__retained_data_",\s*sapi_i\))"),
          ContainsRegex(
              R"(sapi::lwbox::CompositeKey\(\s*pkts\[sapi_i\]\.bound\.ncid,\s*pkts\[sapi_i\]\.bound\.varid\))"),
          HasSubstr("pkts[sapi_i].bound.rows"),
          ContainsRegex(
              R"(sapi::lwbox::CompositeKey\(\s*single_pkt->bound\.ncid,\s*single_pkt->bound\.varid\))"),
          HasSubstr("single_pkt->bound.rows")));
}

TEST_F(SandboxedLibraryEmitterTest,
       RejectsDuplicateRecordMemberAnnotationsInParseRecordAnnotations) {
  GeneratorOptions options;
  options.name = "MyLib";
  options.sandboxed_library_gen = true;
  SandboxedLibraryEmitter emitter;

  EXPECT_THAT(
      RunFrontendAction(
          R"cc(
            struct DupRec {
              char* buf;
              int len;
            };
            inline void sandbox_annotation_1() {
              struct DupRec {
                char* buf [[clang::annotate(
                    "sandbox", "byte_sized_by",
                    "len")]] [[clang::annotate("sandbox", "null_terminated")]];
                int len;
              };
            }
          )cc",
          std::make_unique<GeneratorAction>(&emitter, &options)),
      StatusIs(absl::StatusCode::kUnknown,
               HasSubstr("Tool invocation failed")));
}

// A redeclaration after the definition of a thunk must not carry sandbox
// annotations: not the same thunk annotation again, not another thunk target,
// and not other sandboxee thunk parameter annotations.
TEST_F(SandboxedLibraryEmitterTest,
       RejectsAnnotatedThunkRedeclarationsAfterDefinition) {
  // Runs `code` as a standalone single-TU library.
  auto run_standalone = [&](absl::string_view file,
                            absl::string_view code) -> absl::Status {
    GeneratorOptions options;
    options.name = "MyLib";
    options.sandboxed_library_gen = true;
    SandboxedLibraryEmitter emitter;
    set_input_file(file);
    ABSL_RETURN_IF_ERROR(RunFrontendAction(
        code, std::make_unique<GeneratorAction>(&emitter, &options)));
    return emitter.PostParseAllFiles();
  };

  constexpr absl::string_view kPostDefHostSame = R"cc(
    extern "C" int pd_target_a(int x);
    extern "C" [[clang::annotate("sandbox", "host_thunk", "pd_target_a")]]
    int pd_helper(int x) {
      return pd_target_a(x) + 1;
    }
    extern "C" [[clang::annotate("sandbox", "host_thunk", "pd_target_a")]]
    int pd_helper(int x);
  )cc";
  constexpr absl::string_view kPostDefHostConflict = R"cc(
    extern "C" int pd_target_a(int x);
    extern "C" int pd_target_b(int x);
    extern "C" [[clang::annotate("sandbox", "host_thunk", "pd_target_a")]]
    int pd_helper(int x) {
      return pd_target_a(x) + 1;
    }
    extern "C" [[clang::annotate("sandbox", "host_thunk", "pd_target_b")]]
    int pd_helper(int x);
  )cc";
  constexpr absl::string_view kPostDefSbParamConflict = R"cc(
    extern "C" int pd_sb_fn(int* p [[clang::annotate("sandbox", "inout_ptr")]]);
    [[clang::annotate("sandbox", "sandboxee_thunk", "pd_sb_fn")]]
    int pd_sb_fn_sb(int* p [[clang::annotate("sandbox", "in_ptr")]]) {
      return pd_sb_fn(p);
    }
    int pd_sb_fn_sb(int* p [[clang::annotate("sandbox", "out_ptr")]]);
  )cc";
  EXPECT_THAT(run_standalone("post_def_host_same.cc", kPostDefHostSame),
              Not(IsOk()));
  EXPECT_THAT(run_standalone("post_def_host_conflict.cc", kPostDefHostConflict),
              Not(IsOk()));
  EXPECT_THAT(
      run_standalone("post_def_sb_conflict.cc", kPostDefSbParamConflict),
      Not(IsOk()));
}

// Under limit_scan_depth, a forward-declared thunk whose definition is in
// an unvisited header still overrides its target.
TEST_F(SandboxedLibraryEmitterTest,
       ForwardDeclaredThunkTakesBodyFromUnvisitedHeader) {
  AddCode("fwd_thunk_def.h", R"cc(
    extern "C" int fwd_inc_helper(int x) {
      return fwd_inc_target(x) + 41;
    }
  )cc");
  GeneratorOptions options;
  options.name = "MyLib";
  options.sandboxed_library_gen = true;
  options.limit_scan_depth = true;
  options.in_files = {"fwd_inc_tu.cc"};
  SandboxedLibraryEmitter emitter;
  set_input_file("fwd_inc_tu.cc");
  ASSERT_THAT(
      RunFrontendAction(
          R"cc(
            extern "C" int fwd_inc_target(int x);
            extern "C"
                [[clang::annotate("sandbox", "host_thunk", "fwd_inc_target")]]
                int fwd_inc_helper(int x);
#include "fwd_thunk_def.h"
          )cc",
          std::make_unique<GeneratorAction>(&emitter, &options)),
      IsOk());
  ASSERT_THAT(emitter.PostParseAllFiles(), IsOk());
  absl::StatusOr<std::string> host_src = emitter.EmitHostSrc(options);
  ASSERT_THAT(host_src, IsOk());
  EXPECT_THAT(*host_src, HasSubstr("fwd_inc_target(x) + 41"));
}

// Declarations that name different annotated callback typedefs for the same
// parameter conflict, also without direct attributes and also when the
// generator does not visit one of them.
TEST_F(SandboxedLibraryEmitterTest,
       RejectsRedeclarationsWithConflictingAnnotatedTypedefs) {
  // Runs `code` as one translation unit. Under `limit_scan_depth`, the
  // generator does not visit the declarations in the included headers.
  auto run = [&](absl::string_view file, absl::string_view code,
                 bool limit_scan_depth) -> absl::Status {
    GeneratorOptions options;
    options.name = "MyLib";
    options.sandboxed_library_gen = true;
    options.limit_scan_depth = limit_scan_depth;
    options.in_files = {std::string(file)};
    SandboxedLibraryEmitter emitter;
    set_input_file(file);
    ABSL_RETURN_IF_ERROR(RunFrontendAction(
        code, std::make_unique<GeneratorAction>(&emitter, &options)));
    return emitter.PostParseAllFiles();
  };
  constexpr absl::string_view kCbIn = R"cc(
    typedef void (*cb_in_t)(int* p [[clang::annotate(
        "sandbox", "in_ptr")]] [[clang::annotate("sandbox", "elem_sized_by",
                                                 "1")]]);
  )cc";
  constexpr absl::string_view kCbOut = R"cc(
    typedef void (*cb_out_t)(int* p [[clang::annotate(
        "sandbox", "out_ptr")]] [[clang::annotate("sandbox", "elem_sized_by",
                                                  "1")]]);
  )cc";

  // Both declarations are visited.
  EXPECT_THAT(run("td_visited.cc",
                  absl::StrCat(kCbIn, kCbOut,
                               "extern \"C\" void reg_td(cb_in_t cb);\n"
                               "extern \"C\" void reg_td(cb_out_t cb);\n"),
                  /*limit_scan_depth=*/false),
              Not(IsOk()));

  // The generator does not visit the header declaration.
  AddCode("td_out.h", "extern \"C\" void reg_td_hdr(cb_out_t cb);\n");
  EXPECT_THAT(run("td_unvisited.cc",
                  absl::StrCat(kCbIn, kCbOut, "#include \"td_out.h\"\n",
                               "extern \"C\" void reg_td_hdr(cb_in_t cb);\n"),
                  /*limit_scan_depth=*/true),
              Not(IsOk()));

  // The same typedef in the header and in the annotation file is fine.
  AddCode("td_in.h", "extern \"C\" void reg_td_same(cb_in_t cb);\n");
  EXPECT_THAT(run("td_same.cc",
                  absl::StrCat(kCbIn, "#include \"td_in.h\"\n",
                               "extern \"C\" void reg_td_same(cb_in_t cb);\n"),
                  /*limit_scan_depth=*/true),
              IsOk());

  // An inline callback with own annotations conflicts with an annotated
  // callback typedef, in both orders.
  constexpr absl::string_view kInlineIn =
      "extern \"C\" void reg_mixed(void (*cb)(int* p "
      "[[clang::annotate(\"sandbox\", \"in_ptr\")]] "
      "[[clang::annotate(\"sandbox\", \"elem_sized_by\", \"1\")]]));\n";
  constexpr absl::string_view kTypedefOut =
      "extern \"C\" void reg_mixed(cb_out_t cb);\n";
  EXPECT_THAT(
      run("td_inline_first.cc", absl::StrCat(kCbOut, kInlineIn, kTypedefOut),
          /*limit_scan_depth=*/false),
      Not(IsOk()));
  EXPECT_THAT(
      run("td_typedef_first.cc", absl::StrCat(kCbOut, kTypedefOut, kInlineIn),
          /*limit_scan_depth=*/false),
      Not(IsOk()));

  // An inline callback that only names an annotated pointee typedef conflicts
  // with an annotated callback typedef.
  constexpr absl::string_view kRowsCb = R"cc(
    typedef const int* pt_b_t
        [[clang::annotate("sandbox", "in_ptr")]] [[clang::annotate(
            "sandbox", "elem_sized_by", "2")]];
    typedef void (*cb_b_t)(const pt_b_t* rows
                           [[clang::annotate("sandbox", "in_ptr")]]);
    extern "C" void reg_rows(cb_b_t cb);
  )cc";
  ASSERT_THAT(run("td_rows_alone.cc", kRowsCb, /*limit_scan_depth=*/false),
              IsOk());
  EXPECT_THAT(
      run("td_rows_inline.cc",
          absl::StrCat(
              kRowsCb,
              "typedef const int* pt_a_t [[clang::annotate(\"sandbox\", "
              "\"in_ptr\")]];\n"
              "extern \"C\" void reg_rows(void (*cb)(const pt_a_t* "
              "rows));\n"),
          /*limit_scan_depth=*/false),
      Not(IsOk()));
}

// A function is annotated in one place: at most one declaration carries own
// sandbox attributes, also if two would carry the same ones. The conversion of
// the whole function can take a parameter from another redeclaration, so it
// does not show these conflicts.
TEST_F(SandboxedLibraryEmitterTest,
       RejectsRedeclarationsWithConflictingOwnParameterAnnotations) {
  // Runs `code` as a standalone single-TU library.
  auto run_standalone = [&](absl::string_view file,
                            absl::string_view code) -> absl::Status {
    GeneratorOptions options;
    options.name = "MyLib";
    options.sandboxed_library_gen = true;
    SandboxedLibraryEmitter emitter;
    set_input_file(file);
    ABSL_RETURN_IF_ERROR(RunFrontendAction(
        code, std::make_unique<GeneratorAction>(&emitter, &options)));
    return emitter.PostParseAllFiles();
  };
  constexpr absl::string_view kPointeeTypedef = R"cc(
    typedef int* in_int_ptr_t [[clang::annotate("sandbox", "in_ptr")]];
  )cc";
  constexpr absl::string_view kInWithTypedef =
      "extern \"C\" void own_f(in_int_ptr_t* pp "
      "[[clang::annotate(\"sandbox\", \"in_ptr\")]]);\n";
  constexpr absl::string_view kOutMalloc =
      "extern \"C\" void own_f(int** pp [[clang::annotate(\"sandbox\", "
      "\"out_ptr\")]] [[clang::annotate(\"sandbox\", "
      "\"lifetime_malloc\")]]);\n";
  EXPECT_THAT(
      run_standalone("own_typedef_first.cc",
                     absl::StrCat(kPointeeTypedef, kInWithTypedef, kOutMalloc)),
      Not(IsOk()));
  EXPECT_THAT(
      run_standalone("own_raw_first.cc",
                     absl::StrCat(kPointeeTypedef, kOutMalloc, kInWithTypedef)),
      Not(IsOk()));

  // An outer callback attribute conflicts with an inline callback prototype
  // without it.
  EXPECT_THAT(
      run_standalone("own_callback.cc", R"cc(
        extern "C" void own_g(
            void (*cb)(const int* p [[clang::annotate("sandbox", "in_ptr")]]));
        extern "C" void own_g([[clang::annotate(
            "sandbox", "callback_idempotent")]] void (*cb)(const int* p));
      )cc"),
      Not(IsOk()));

  // The same annotations again, and the same size annotation that names
  // another parameter when the parameters are in another order.
  constexpr absl::string_view kLenCap =
      "extern \"C\" void own_h(char* buf [[clang::annotate(\"sandbox\", "
      "\"out_ptr\")]] [[clang::annotate(\"sandbox\", \"elem_sized_by\", "
      "\"len\")]], int len, int cap);\n";
  constexpr absl::string_view kCapLen =
      "extern \"C\" void own_h(char* buf [[clang::annotate(\"sandbox\", "
      "\"out_ptr\")]] [[clang::annotate(\"sandbox\", \"elem_sized_by\", "
      "\"len\")]], int cap, int len);\n";
  ASSERT_THAT(run_standalone("own_len_cap.cc", kLenCap), IsOk());
  EXPECT_THAT(
      run_standalone("own_len_cap_twice.cc", absl::StrCat(kLenCap, kLenCap)),
      Not(IsOk()));
  EXPECT_THAT(run_standalone("own_swapped.cc", absl::StrCat(kLenCap, kCapLen)),
              Not(IsOk()));
}

// The annotated declaration (the one with own sandbox attributes) must name
// each annotated typedef that another declaration names. Otherwise the
// conversion takes the parameter of the other declaration, which inherits only
// the first sandbox attribute of the annotated one (or none, if it comes
// first), and drops the others without an error.
TEST_F(SandboxedLibraryEmitterTest,
       RejectsAnnotatedTypedefsThatTheAnnotatedDeclarationDoesNotName) {
  // Runs `code` as a standalone single-TU library.
  auto run_standalone = [&](absl::string_view file,
                            absl::string_view code) -> absl::Status {
    GeneratorOptions options;
    options.name = "MyLib";
    options.sandboxed_library_gen = true;
    SandboxedLibraryEmitter emitter;
    set_input_file(file);
    ABSL_RETURN_IF_ERROR(RunFrontendAction(
        code, std::make_unique<GeneratorAction>(&emitter, &options)));
    return emitter.PostParseAllFiles();
  };
  constexpr absl::string_view kSugarTypedef = R"cc(
    typedef int* sugar_ptr_t [[clang::annotate("sandbox", "in_ptr")]];
  )cc";
  // The later header declaration inherits only `in_ptr`.
  EXPECT_THAT(
      run_standalone(
          "sugar_header_last.cc",
          absl::StrCat(kSugarTypedef,
                       "extern \"C\" void sugar_f(int** pp "
                       "[[clang::annotate(\"sandbox\", \"in_ptr\")]] "
                       "[[clang::annotate(\"sandbox\", \"elem_sized_by\", "
                       "\"n\")]], int n);\n"
                       "extern \"C\" void sugar_f(sugar_ptr_t* pp, int n);\n")),
      Not(IsOk()));
  // The earlier header declaration has no attributes, and `const` makes the
  // pointer an input.
  EXPECT_THAT(
      run_standalone(
          "sugar_header_first.cc",
          absl::StrCat(kSugarTypedef,
                       "extern \"C\" void sugar_g(const sugar_ptr_t* pp, int "
                       "n);\n"
                       "extern \"C\" void sugar_g(int* const* pp "
                       "[[clang::annotate(\"sandbox\", \"in_ptr\")]] "
                       "[[clang::annotate(\"sandbox\", \"elem_sized_by\", "
                       "\"n\")]], int n);\n")),
      Not(IsOk()));
  // An earlier header declaration names an annotated callback typedef, and the
  // annotated declaration puts an outer attribute on an inline prototype.
  EXPECT_THAT(
      run_standalone("callback_header_first.cc", R"cc(
        typedef void (*ptr_cb_t)(const int* p
                                 [[clang::annotate("sandbox", "in_ptr")]]);
        extern "C" void cb_f(ptr_cb_t cb);
        extern "C" void cb_f([[clang::annotate(
            "sandbox", "callback_idempotent")]] void (*cb)(const int* p));
      )cc"),
      Not(IsOk()));
}

// A library header declaration that only names annotated typedefs (and has
// unannotated pointer parameters) is not a conflict if the annotated
// declaration names the same typedefs: in a later translation unit, and in the
// same translation unit before the annotated declaration.
TEST_F(SandboxedLibraryEmitterTest,
       AcceptsTypedefOnlyHeaderDeclarationsOfAnnotatedFunctions) {
  // Runs the translation units in order and parses all files.
  auto run_tus = [&](std::vector<std::pair<std::string, std::string>> tus)
      -> absl::Status {
    GeneratorOptions options;
    options.name = "MyLib";
    options.sandboxed_library_gen = true;
    for (const auto& [file, code] : tus) {
      options.in_files.insert(file);
    }
    SandboxedLibraryEmitter emitter;
    for (const auto& [file, code] : tus) {
      set_input_file(file);
      ABSL_RETURN_IF_ERROR(RunFrontendAction(
          code, std::make_unique<GeneratorAction>(&emitter, &options)));
    }
    return emitter.PostParseAllFiles();
  };
  AddCode("shared_lib.h",
          "typedef void (*shared_cb_t)(int* p);\n"
          "extern \"C\" void shared_f(int* ctx, shared_cb_t cb);\n");
  constexpr absl::string_view kAnnotated = R"cc(
#include "shared_lib.h"
    typedef void (*shared_cb_t)(int* p [[clang::annotate(
        "sandbox", "in_ptr")]] [[clang::annotate("sandbox", "elem_sized_by",
                                                 "1")]]);
    extern "C" void shared_f(int* ctx [[clang::annotate("sandbox", "in_ptr")]],
                             shared_cb_t cb);
  )cc";
  EXPECT_THAT(run_tus({{"shared_ann.cc", std::string(kAnnotated)},
                       {"shared_lib.cc", "#include \"shared_lib.h\"\n"}}),
              IsOk());
  EXPECT_THAT(run_tus({{"shared_one_tu.cc", std::string(kAnnotated)}}), IsOk());

  // The library header declares an inline callback whose parameter names a
  // library pointer typedef. The annotation file annotates the typedef with a
  // redeclaration and adds a bound to the callback parameter.
  constexpr absl::string_view kRowsAnnotated = R"cc(
    typedef int* row_t [[clang::annotate("sandbox", "in_ptr")]];
    extern "C" void rows_f(void (*cb)(
        const row_t* rows [[clang::annotate("sandbox", "elem_sized_by", "2")]],
        int n));
  )cc";
  ASSERT_THAT(run_tus({{"rows_ann.cc", std::string(kRowsAnnotated)}}), IsOk());
  EXPECT_THAT(
      run_tus({{"rows_one_tu.cc",
                absl::StrCat("typedef int* row_t;\n"
                             "extern \"C\" void rows_f(void (*cb)(const row_t* "
                             "rows, int n));\n",
                             kRowsAnnotated)}}),
      IsOk());
}

// A thunk declaration (here, a `static` forward declaration) can precede its
// target.
TEST_F(SandboxedLibraryEmitterTest, AcceptsThunkDeclaredBeforeItsTarget) {
  GeneratorOptions options;
  options.name = "MyLib";
  options.sandboxed_library_gen = true;
  SandboxedLibraryEmitter emitter;
  ASSERT_THAT(RunFrontendAction(
                  R"cc(
                    static int early_helper(int x);
                    extern "C" int early_target(int x);
                    [[clang::annotate("sandbox", "host_thunk", "early_target")]]
                    static int early_helper(int x) {
                      return early_target(x) + 3;
                    }
                  )cc",
                  std::make_unique<GeneratorAction>(&emitter, &options)),
              IsOk());
  ASSERT_THAT(emitter.PostParseAllFiles(), IsOk());
  absl::StatusOr<std::string> host_src = emitter.EmitHostSrc(options);
  ASSERT_THAT(host_src, IsOk());
  EXPECT_THAT(*host_src, HasSubstr("early_target(x) + 3"));
}

// A thunk annotation on a later redeclaration applies to the function, and
// conflicting thunk targets across redeclarations are rejected.
TEST_F(SandboxedLibraryEmitterTest,
       AppliesThunkAnnotationOfLaterRedeclaration) {
  // Runs `code` under `limit_scan_depth` and returns the host source.
  auto run = [&](absl::string_view file,
                 absl::string_view code) -> absl::StatusOr<std::string> {
    GeneratorOptions options;
    options.name = "MyLib";
    options.sandboxed_library_gen = true;
    options.limit_scan_depth = true;
    options.in_files = {std::string(file)};
    SandboxedLibraryEmitter emitter;
    set_input_file(file);
    ABSL_RETURN_IF_ERROR(RunFrontendAction(
        code, std::make_unique<GeneratorAction>(&emitter, &options)));
    ABSL_RETURN_IF_ERROR(emitter.PostParseAllFiles());
    return emitter.EmitHostSrc(options);
  };

  absl::StatusOr<std::string> host_src = run("late_thunk_tu.cc", R"cc(
    extern "C" int lt_target(int x);
    extern "C" int lt_helper(int x);
    extern "C" [[clang::annotate("sandbox", "host_thunk", "lt_target")]]
    int lt_helper(int x) {
      return lt_target(x) + 7;
    }
  )cc");
  ASSERT_THAT(host_src, IsOk());
  EXPECT_THAT(*host_src, HasSubstr("lt_target(x) + 7"));

  EXPECT_THAT(run("late_thunk_conflict_tu.cc", R"cc(
                extern "C" int ltc_a(int x);
                extern "C" int ltc_b(int x);
                extern "C" [[clang::annotate("sandbox", "host_thunk", "ltc_a")]]
                int ltc_helper(int x);
                extern "C" [[clang::annotate("sandbox", "host_thunk", "ltc_b")]]
                int ltc_helper(int x) {
                  return ltc_b(x);
                }
              )cc"),
              Not(IsOk()));
}

// A redeclaration of a sandboxee thunk that only inherits its annotations (an
// out-of-line definition or a later redeclaration) can use other parameter
// names.
TEST_F(SandboxedLibraryEmitterTest,
       AcceptsThunkRedeclarationsWithOtherParameterNames) {
  // Runs `code` as a standalone single-TU library.
  auto run_standalone = [&](absl::string_view file,
                            absl::string_view code) -> absl::Status {
    GeneratorOptions options;
    options.name = "MyLib";
    options.sandboxed_library_gen = true;
    SandboxedLibraryEmitter emitter;
    set_input_file(file);
    ABSL_RETURN_IF_ERROR(RunFrontendAction(
        code, std::make_unique<GeneratorAction>(&emitter, &options)));
    return emitter.PostParseAllFiles();
  };
  EXPECT_THAT(
      run_standalone("sb_fwd_then_def.cc", R"cc(
        extern "C" int sbr_fn(int* p
                              [[clang::annotate("sandbox", "inout_ptr")]]);
        [[clang::annotate("sandbox", "sandboxee_thunk", "sbr_fn")]]
        int sbr_fn_sb(int* p [[clang::annotate("sandbox", "inout_ptr")]]);
        int sbr_fn_sb(int* ptr) { return sbr_fn(ptr); }
      )cc"),
      IsOk());
  EXPECT_THAT(
      run_standalone("sb_def_then_redecl.cc", R"cc(
        extern "C" int sbd_fn(int* p
                              [[clang::annotate("sandbox", "inout_ptr")]]);
        [[clang::annotate("sandbox", "sandboxee_thunk", "sbd_fn")]]
        int sbd_fn_sb(int* p [[clang::annotate("sandbox", "inout_ptr")]]) {
          return sbd_fn(p);
        }
        int sbd_fn_sb(int* ptr);
      )cc"),
      IsOk());
}

// A thunk must be annotated in one place, and it needs its definition in each
// translation unit that declares it.
TEST_F(SandboxedLibraryEmitterTest, RejectsSplitOrUndefinedThunks) {
  // Runs `code` as a standalone single-TU library.
  auto run_standalone = [&](absl::string_view file,
                            absl::string_view code) -> absl::Status {
    GeneratorOptions options;
    options.name = "MyLib";
    options.sandboxed_library_gen = true;
    SandboxedLibraryEmitter emitter;
    set_input_file(file);
    ABSL_RETURN_IF_ERROR(RunFrontendAction(
        code, std::make_unique<GeneratorAction>(&emitter, &options)));
    return emitter.PostParseAllFiles();
  };
  // The definition repeats only the thunk annotation. Clang does not merge the
  // parameter annotations into a declaration with own sandbox attributes, so
  // the thunk is annotated in two places.
  EXPECT_THAT(
      run_standalone("sb_split.cc", R"cc(
        extern "C" int sbs_fn(int* p
                              [[clang::annotate("sandbox", "inout_ptr")]]);
        [[clang::annotate("sandbox", "sandboxee_thunk", "sbs_fn")]]
        int sbs_fn_sb(int* p [[clang::annotate("sandbox", "inout_ptr")]]);
        [[clang::annotate("sandbox", "sandboxee_thunk", "sbs_fn")]]
        int sbs_fn_sb(int* p) {
          return sbs_fn(p);
        }
      )cc"),
      Not(IsOk()));
  // A thunk declaration without a definition has no body to emit.
  EXPECT_THAT(
      run_standalone("sb_undefined.cc", R"cc(
        extern "C" int sbu_fn(int* p
                              [[clang::annotate("sandbox", "inout_ptr")]]);
        [[clang::annotate("sandbox", "sandboxee_thunk", "sbu_fn")]]
        int sbu_fn_sb(int* p [[clang::annotate("sandbox", "inout_ptr")]]);
      )cc"),
      Not(IsOk()));
  EXPECT_THAT(run_standalone("host_undefined.cc", R"cc(
                extern "C" int hu_fn(int x);
                [[clang::annotate("sandbox", "host_thunk", "hu_fn")]]
                int hu_fn_host(int x);
              )cc"),
              Not(IsOk()));
}

// All sandbox annotations must be in the first input file. A later input file
// (for example a library header that `scan_library_headers` adds) must not
// carry any, also not the same annotations again.
TEST_F(SandboxedLibraryEmitterTest, RejectsAnnotationsInLaterInputFiles) {
  // Runs the translation units in order and parses all files.
  auto run_tus = [&](std::vector<std::pair<std::string, std::string>> tus)
      -> absl::Status {
    GeneratorOptions options;
    options.name = "MyLib";
    options.sandboxed_library_gen = true;
    for (const auto& [file, code] : tus) {
      options.in_files.insert(file);
    }
    SandboxedLibraryEmitter emitter;
    for (const auto& [file, code] : tus) {
      set_input_file(file);
      ABSL_RETURN_IF_ERROR(RunFrontendAction(
          code, std::make_unique<GeneratorAction>(&emitter, &options)));
    }
    return emitter.PostParseAllFiles();
  };
  constexpr absl::string_view kFillBuf = R"cc(
    extern "C" void fill_buf(int* out [[clang::annotate("sandbox", "out_ptr")]]
                             [[clang::annotate("sandbox", "elem_sized_by",
                                               "n")]],
                             int n);
  )cc";
  constexpr absl::string_view kNumCb = R"cc(
    typedef void (*num_cb_t
                  [[clang::annotate("sandbox", "callback_idempotent")]])(int v);
    extern "C" void reg_num(num_cb_t cb);
  )cc";
  constexpr absl::string_view kPacket = R"cc(
    struct Packet {
      char* data;
      int len;
    };
    inline void sandbox_annotation_1() {
      struct Packet {
        char* data [[clang::annotate("sandbox", "byte_sized_by", "len")]];
        int len;
      };
    }
  )cc";
  constexpr absl::string_view kHostCode = R"cc(
    [[clang::annotate("sandbox", "host_code")]]
    static constexpr char host_code[] = "// host";
  )cc";
  const std::vector<std::pair<std::string, absl::string_view>> cases = {
      {"fill_buf", kFillBuf},
      {"num_cb", kNumCb},
      {"packet", kPacket},
      {"host_code", kHostCode},
  };
  for (const auto& [name, code] : cases) {
    SCOPED_TRACE(name);
    ASSERT_THAT(run_tus({{absl::StrCat(name, "_alone.cc"), std::string(code)}}),
                IsOk());
    EXPECT_THAT(run_tus({{absl::StrCat(name, "_first.cc"),
                          "extern \"C\" void unrelated(int x);\n"},
                         {absl::StrCat(name, "_later.cc"), std::string(code)}}),
                Not(IsOk()));
    EXPECT_THAT(
        run_tus({{absl::StrCat(name, "_again1.cc"), std::string(code)},
                 {absl::StrCat(name, "_again2.cc"), std::string(code)}}),
        Not(IsOk()));
  }
}

// Headers must not carry sandbox annotations either, also when the generator
// does not visit their declarations (`--sapi_limit_scan_depth`).
TEST_F(SandboxedLibraryEmitterTest, RejectsAnnotationsInHeaders) {
  // Runs `code` as the only input file under `limit_scan_depth`.
  auto run = [&](absl::string_view file,
                 absl::string_view code) -> absl::Status {
    GeneratorOptions options;
    options.name = "MyLib";
    options.sandboxed_library_gen = true;
    options.limit_scan_depth = true;
    options.in_files = {std::string(file)};
    SandboxedLibraryEmitter emitter;
    set_input_file(file);
    ABSL_RETURN_IF_ERROR(RunFrontendAction(
        code, std::make_unique<GeneratorAction>(&emitter, &options)));
    return emitter.PostParseAllFiles();
  };
  // A function annotation that the redeclaration in the input file inherits.
  constexpr absl::string_view kAnnotatedFill =
      "extern \"C\" void hdr_fill(int* out [[clang::annotate(\"sandbox\", "
      "\"out_ptr\")]] [[clang::annotate(\"sandbox\", \"elem_sized_by\", "
      "\"n\")]], int n);\n";
  ASSERT_THAT(run("hdr_fill_alone.cc", kAnnotatedFill), IsOk());
  AddCode("hdr_fill.h", kAnnotatedFill);
  EXPECT_THAT(run("hdr_fill_tu.cc",
                  "#include \"hdr_fill.h\"\n"
                  "extern \"C\" void hdr_fill(int* out, int n);\n"),
              Not(IsOk()));
  // `SANDBOX_UNSUPPORTED` in a header.
  AddCode("hdr_unsup.h",
          "extern \"C\" [[clang::annotate(\"sandbox\", \"unsupported\", "
          "\"reason\")]] int hdr_unsup(int x);\n");
  EXPECT_THAT(run("hdr_unsup_tu.cc",
                  "#include \"hdr_unsup.h\"\n"
                  "extern \"C\" int hdr_unsup(int x);\n"),
              Not(IsOk()));
  // Annotated callback and pointee typedefs in a header.
  AddCode("hdr_cb.h",
          "typedef void (*hdr_cb_t [[clang::annotate(\"sandbox\", "
          "\"callback_idempotent\")]])(int v);\n");
  EXPECT_THAT(run("hdr_cb_tu.cc",
                  "#include \"hdr_cb.h\"\n"
                  "extern \"C\" void hdr_reg(hdr_cb_t cb);\n"),
              Not(IsOk()));
  AddCode("hdr_pt.h",
          "typedef int* hdr_pt_t [[clang::annotate(\"sandbox\", "
          "\"in_ptr\")]];\n");
  EXPECT_THAT(run("hdr_pt_tu.cc",
                  "#include \"hdr_pt.h\"\n"
                  "extern \"C\" void hdr_take(hdr_pt_t* pp [[clang::annotate("
                  "\"sandbox\", \"in_ptr\")]]);\n"),
              Not(IsOk()));
  // A field of a header struct, which the generator does not read.
  constexpr absl::string_view kAnnotatedField =
      "struct HdrPacket { char* data [[clang::annotate(\"sandbox\", "
      "\"null_terminated\")]]; };\n";
  ASSERT_THAT(run("hdr_field_alone.cc", kAnnotatedField), IsOk());
  AddCode("hdr_field.h", kAnnotatedField);
  EXPECT_THAT(run("hdr_field_tu.cc", "#include \"hdr_field.h\"\n"),
              Not(IsOk()));
  // A struct annotation without sandbox attributes: its only field names a
  // callback typedef.
  constexpr absl::string_view kCallbackHolder =
      "typedef void (*holder_cb_t)(int v);\n"
      "struct Holder { holder_cb_t cb; };\n"
      "inline void sandbox_annotation_1() {\n"
      "  struct Holder { holder_cb_t cb; };\n"
      "}\n";
  ASSERT_THAT(run("holder_alone.cc", kCallbackHolder), IsOk());
  AddCode("holder.h", kCallbackHolder);
  EXPECT_THAT(run("holder_tu.cc", "#include \"holder.h\"\n"), Not(IsOk()));
  // Attributes that a header supplies to a declaration in the input file.
  AddCode("fill_attrs.h",
          "[[clang::annotate(\"sandbox\", \"out_ptr\")]] "
          "[[clang::annotate(\"sandbox\", \"elem_sized_by\", \"n\")]]\n");
  EXPECT_THAT(run("attr_fill_tu.cc",
                  "extern \"C\" void attr_fill(int* out\n"
                  "#include \"fill_attrs.h\"\n"
                  ", int n);\n"),
              Not(IsOk()));

  // Header redeclarations after the annotated declarations only inherit the
  // annotations.
  AddCode("hdr_redecl.h",
          "typedef void (*redecl_cb_t)(int v);\n"
          "extern \"C\" void redecl_fill(int* out, int n, redecl_cb_t cb);\n");
  EXPECT_THAT(run("hdr_redecl_tu.cc", R"cc(
                typedef void (*redecl_cb_t [[clang::annotate(
                    "sandbox", "callback_idempotent")]])(int v);
                extern "C" void redecl_fill(
                    int* out [[clang::annotate("sandbox", "out_ptr")]]
                    [[clang::annotate("sandbox", "elem_sized_by", "n")]],
                    int n, redecl_cb_t cb);
#include "hdr_redecl.h"
              )cc"),
              IsOk());
}

// A later input file can declare the functions of the first one again without
// annotations, and add unannotated functions that name typedefs that the first
// one annotates. Conflicting signatures of one symbol are still rejected.
TEST_F(SandboxedLibraryEmitterTest,
       AcceptsUnannotatedDeclarationsInLaterInputFiles) {
  // Runs the translation units in order and parses all files.
  auto run_tus = [&](std::vector<std::pair<std::string, std::string>> tus)
      -> absl::Status {
    GeneratorOptions options;
    options.name = "MyLib";
    options.sandboxed_library_gen = true;
    for (const auto& [file, code] : tus) {
      options.in_files.insert(file);
    }
    SandboxedLibraryEmitter emitter;
    for (const auto& [file, code] : tus) {
      set_input_file(file);
      ABSL_RETURN_IF_ERROR(RunFrontendAction(
          code, std::make_unique<GeneratorAction>(&emitter, &options)));
    }
    return emitter.PostParseAllFiles();
  };
  EXPECT_THAT(
      run_tus(
          {{"later_first.cc", R"cc(
              typedef void (*sum_cb_t
                            [[clang::annotate("sandbox",
                                              "callback_idempotent")]])(int v);
              extern "C" void reg_sum(sum_cb_t cb);
              extern "C"
                  [[clang::annotate("sandbox", "unsupported", "not supported")]]
                  int compute_val(int x);
              extern "C" int c_target(int x);
              [[clang::annotate("sandbox", "sandboxee_thunk", "c_target")]]
              int cpp_thunk(int x) {
                return c_target(x);
              }
            )cc"},
           {"later_lib.cc", R"cc(
              typedef void (*sum_cb_t)(int v);
              extern "C" void reg_sum(sum_cb_t cb);
              extern "C" void reg_other_sum(sum_cb_t cb);
              extern "C" int compute_val(int x);
              int cpp_thunk(int x);
            )cc"}}),
      IsOk());
  EXPECT_THAT(run_tus({{"overloads.cc",
                        "int cpp_overload(int x);\n"
                        "int cpp_overload(int x, int y);\n"}}),
              IsOk());
  EXPECT_THAT(
      run_tus({{"c_sig_tu1.cc", "extern \"C\" int c_api_fn(int x);\n"},
               {"c_sig_tu2.cc", "extern \"C\" int c_api_fn(double x);\n"}}),
      Not(IsOk()));
}

// A later input file can name typedefs that the first one annotates. They count
// as annotated there too. So all declarations of a function, also in different
// input files, must name the same annotated typedef at each position. A
// declaration in a later input file can name no annotated typedef at a
// position.
TEST_F(SandboxedLibraryEmitterTest,
       ComparesTypedefsThatTheFirstInputFileAnnotates) {
  // Runs the translation units in order and parses all files.
  auto run_tus = [&](std::vector<std::pair<std::string, std::string>> tus)
      -> absl::Status {
    GeneratorOptions options;
    options.name = "MyLib";
    options.sandboxed_library_gen = true;
    for (const auto& [file, code] : tus) {
      options.in_files.insert(file);
    }
    SandboxedLibraryEmitter emitter;
    for (const auto& [file, code] : tus) {
      set_input_file(file);
      ABSL_RETURN_IF_ERROR(RunFrontendAction(
          code, std::make_unique<GeneratorAction>(&emitter, &options)));
    }
    return emitter.PostParseAllFiles();
  };
  AddCode("cb_types.h",
          "typedef void (*cb_a_t)(int v);\n"
          "typedef void (*cb_b_t)(int v);\n"
          "typedef void (*cb_plain_t)(int v);\n");
  constexpr absl::string_view kAnnotations = R"cc(
#include "cb_types.h"
    typedef void (*cb_a_t
                  [[clang::annotate("sandbox", "callback_idempotent")]])(int v);
    typedef void (*cb_b_t
                  [[clang::annotate("sandbox", "callback_idempotent")]])(int v);
  )cc";
  EXPECT_THAT(run_tus({{"typedefs_same_ann.cc", std::string(kAnnotations)},
                       {"typedefs_same.cc",
                        "#include \"cb_types.h\"\n"
                        "extern \"C\" void run_a(cb_a_t cb);\n"
                        "extern \"C\" void run_a(cb_a_t cb);\n"
                        "extern \"C\" void run_b(cb_b_t cb);\n"}}),
              IsOk());
  EXPECT_THAT(run_tus({{"typedefs_mixed_ann.cc", std::string(kAnnotations)},
                       {"typedefs_mixed.cc",
                        "#include \"cb_types.h\"\n"
                        "extern \"C\" void run_a(cb_a_t cb);\n"
                        "extern \"C\" void run_a(cb_b_t cb);\n"}}),
              Not(IsOk()));

  constexpr absl::string_view kRunA = "extern \"C\" void run_a(cb_a_t cb);\n";
  constexpr absl::string_view kRunB = "extern \"C\" void run_b(cb_b_t cb);\n";
  constexpr absl::string_view kRunAWithB =
      "extern \"C\" void run_a(cb_b_t cb);\n";
  constexpr absl::string_view kRunAPlain =
      "extern \"C\" void run_a(cb_plain_t cb);\n";
  // Returns a later input file with the declarations `decls`.
  auto later = [](absl::string_view decls) {
    return absl::StrCat("#include \"cb_types.h\"\n", decls);
  };
  EXPECT_THAT(
      run_tus({{"tus_same_ann.cc", absl::StrCat(kAnnotations, kRunA, kRunB)},
               {"tus_same_a.cc", later(kRunA)},
               {"tus_same_plain.cc", later(kRunAPlain)}}),
      IsOk());
  // Two later input files disagree.
  EXPECT_THAT(
      run_tus({{"tus_two_ann.cc", std::string(kAnnotations)},
               {"tus_two_a.cc", later(kRunA)},
               {"tus_two_b.cc", later(absl::StrCat(kRunAWithB, kRunB))}}),
      Not(IsOk()));
  // A later input file disagrees with the annotation file.
  EXPECT_THAT(
      run_tus({{"tus_ann_ann.cc", absl::StrCat(kAnnotations, kRunA, kRunB)},
               {"tus_ann_b.cc", later(kRunAWithB)}}),
      Not(IsOk()));
  // A later input file names an annotated typedef where the annotation file
  // names none.
  EXPECT_THAT(run_tus({{"tus_plain_ann.cc",
                        absl::StrCat(kAnnotations, kRunAPlain, kRunB)},
                       {"tus_plain_a.cc", later(kRunA)}}),
              Not(IsOk()));
}

// The annotated declaration of a callback parameter is used as written, also if
// an earlier library header declaration names an unannotated callback typedef
// for the parameter.
TEST_F(SandboxedLibraryEmitterTest,
       KeepsOwnAttributesOfInlineCallbackParameter) {
  AddCode("cb_lib.h",
          "typedef void (*cb_t)(int v);\n"
          "extern \"C\" void register_cb(cb_t cb);\n");
  // Returns the host source for `code` as the only input file.
  auto host_src = [&](absl::string_view file,
                      absl::string_view code) -> absl::StatusOr<std::string> {
    GeneratorOptions options;
    options.name = "MyLib";
    options.sandboxed_library_gen = true;
    options.limit_scan_depth = true;
    options.in_files = {std::string(file)};
    SandboxedLibraryEmitter emitter;
    set_input_file(file);
    ABSL_RETURN_IF_ERROR(RunFrontendAction(
        code, std::make_unique<GeneratorAction>(&emitter, &options)));
    ABSL_RETURN_IF_ERROR(emitter.PostParseAllFiles());
    return emitter.EmitHostSrc(options);
  };
  SAPI_ASSERT_OK_AND_ASSIGN(
      const std::string plain,
      host_src("plain_cb.cc",
               "#include \"cb_lib.h\"\n"
               "extern \"C\" void register_cb(void (*cb)(int v));\n"));
  EXPECT_THAT(plain, HasSubstr("sapi_register_callback_cb_t"));
  SAPI_ASSERT_OK_AND_ASSIGN(const std::string annotated, host_src("own_cb.cc",
                                                                  R"cc(
#include "cb_lib.h"
                                                                    extern "C" void register_cb(
            void (*cb [[clang::annotate("sandbox", "callback_idempotent")]])(int v));
                                                                  )cc"));
  EXPECT_THAT(annotated, Not(HasSubstr("sapi_register_callback_cb_t")));
}

// Checks in the annotation file itself: one `SANDBOX_ANNOTATE_STRUCT` per
// record, host code as an ordinary string literal, and unique `extern "C"`
// names for sandboxee thunks. A struct annotation can follow functions that
// use the record.
TEST_F(SandboxedLibraryEmitterTest,
       ChecksStructAnnotationsHostCodeAndThunkSymbols) {
  // Runs `code` as a standalone single-TU library.
  auto run_standalone = [&](absl::string_view file,
                            absl::string_view code) -> absl::Status {
    GeneratorOptions options;
    options.name = "MyLib";
    options.sandboxed_library_gen = true;
    SandboxedLibraryEmitter emitter;
    set_input_file(file);
    ABSL_RETURN_IF_ERROR(RunFrontendAction(
        code, std::make_unique<GeneratorAction>(&emitter, &options)));
    return emitter.PostParseAllFiles();
  };
  constexpr absl::string_view kPacket = R"cc(
    struct Packet {
      char* data;
      int len;
    };
    inline void sandbox_annotation_1() {
      struct Packet {
        char* data [[clang::annotate("sandbox", "byte_sized_by", "len")]];
        int len;
      };
    }
  )cc";
  ASSERT_THAT(run_standalone("packet_once.cc", kPacket), IsOk());
  EXPECT_THAT(run_standalone("packet_twice.cc", absl::StrCat(kPacket, R"cc(
                               inline void sandbox_annotation_2() {
                                 struct Packet {
                                   char* data [[clang::annotate("sandbox", "byte_sized_by", "len")]];
                                   int len;
                                 };
                               }
                             )cc")),
              Not(IsOk()));

  EXPECT_THAT(run_standalone("wide_host_code.cc", R"cc(
                [[clang::annotate("sandbox", "host_code")]]
                static constexpr wchar_t kWideHostCode[] = L"int wide_x = 0;";
              )cc"),
              Not(IsOk()));

  constexpr absl::string_view kCppThunk = R"cc(
    extern "C" int c_target(int x);
    [[clang::annotate("sandbox", "sandboxee_thunk", "c_target")]]
    int cpp_thunk(int x) {
      return c_target(x);
    }
  )cc";
  ASSERT_THAT(run_standalone("cpp_thunk_once.cc", kCppThunk), IsOk());
  EXPECT_THAT(
      run_standalone(
          "cpp_thunk_overload.cc", absl::StrCat(kCppThunk, R"cc(
            extern "C" int c_target2(double x);
            [[clang::annotate("sandbox", "sandboxee_thunk", "c_target2")]]
            int cpp_thunk(double x) {
              return c_target2(x);
            }
          )cc")),
      Not(IsOk()));

  EXPECT_THAT(run_standalone("opaque_before_struct_ann.cc", R"cc(
                struct Packet {
                  char* data;
                  int len;
                };
                struct Context {
                  Packet* pkt;
                  void* internal;
                };
                struct Outer {
                  int tag;
                  Packet* unsynced_pkt;
                };
                extern "C" [[clang::annotate("sandbox", "sandbox_opaque_ptr")]]
                Context* create_ctx(void);
                extern "C" void touch_outer(
                    Outer* o [[clang::annotate("sandbox", "inout_ptr")]]
                    [[clang::annotate("sandbox", "shallow_struct_sync")]]);
                inline void sandbox_annotation_1() {
                  struct Packet {
                    char* data [[clang::annotate("sandbox", "byte_sized_by", "len")]];
                    int len;
                  };
                }
                inline void sandbox_annotation_2() {
                  struct Context {
                    void* internal [[clang::annotate("sandbox",
                                                     "sandbox_"
                                                     "opaque_ptr")]];
                  };
                }
              )cc"),
              IsOk());
}

TEST_F(SandboxedLibraryEmitterTest,
       UpgradesReturnCallbackTypedefFromHeaderTypedefToAnnotatedTypedef) {
  GeneratorOptions options;
  options.name = "MyLib";
  options.out_file = "my_lib.h";
  options.sandboxed_library_gen = true;
  SandboxedLibraryEmitter emitter;

  ASSERT_THAT(
      RunFrontendAction(
          R"cc(
            typedef int (*hdr_cb)(const char* s);
            extern "C" hdr_cb get_handler();

            typedef int (*annotated_cb)(const char* s [[clang::annotate(
                "sandbox", "in_ptr")]] [[clang::annotate("sandbox",
                                                         "null_terminated")]]);
            extern "C" annotated_cb get_handler();
          )cc",
          std::make_unique<GeneratorAction>(&emitter, &options)),
      IsOk());
  ASSERT_THAT(emitter.PostParseAllFiles(), IsOk());
  SAPI_ASSERT_OK_AND_ASSIGN(std::string host_src, emitter.EmitHostSrc(options));
  EXPECT_THAT(host_src, AllOf(HasSubstr("sapi_bind_thunk_annotated_cb("),
                              Not(HasSubstr("sapi_bind_thunk_hdr_cb"))));
}

struct GeneratedLibraryOutputs {
  std::string host_src;
  std::string sandboxee_src;
  std::string sandboxee_hdr;
  std::string sandboxee_main;
};

absl::StatusOr<GeneratedLibraryOutputs> EmitLibraryAcrossTranslationUnits(
    absl::string_view header_code, absl::string_view annotations_code) {
  GeneratorOptions options;
  options.name = "MyLib";
  options.out_file = "my_lib.sapi.h";
  options.sandboxed_library_gen = true;
  options.in_files = {"annotations.cc", "lib.h"};
  SandboxedLibraryEmitter emitter;
  const absl::flat_hash_map<std::string, std::string> vfs = {
      {"lib.h", std::string(header_code)},
      {"annotations.cc", std::string(annotations_code)},
  };
  // All sandbox annotations must be in the first input file.
  for (const std::string& tu : {"annotations.cc", "lib.h"}) {
    ABSL_RETURN_IF_ERROR(RunClangTool(
        {"tool", "-fsyntax-only", "-xc++", "--std=c++20", "-I.", "-Wno-error",
         tu},
        vfs, std::make_unique<GeneratorAction>(&emitter, &options)));
  }
  ABSL_RETURN_IF_ERROR(emitter.PostParseAllFiles());
  GeneratedLibraryOutputs outputs;
  ABSL_ASSIGN_OR_RETURN(outputs.host_src, emitter.EmitHostSrc(options));
  ABSL_ASSIGN_OR_RETURN(outputs.sandboxee_src,
                        emitter.EmitSandboxeeSrc(options));
  ABSL_ASSIGN_OR_RETURN(outputs.sandboxee_hdr,
                        emitter.EmitSandboxeeHdr(options));
  ABSL_ASSIGN_OR_RETURN(outputs.sandboxee_main,
                        emitter.EmitSandboxeeMain(options));
  return outputs;
}

TEST_F(SandboxedLibraryEmitterTest,
       SkipsInternalLinkageAndHeaderDefinedHelpersWithoutSandboxFuncs) {
  SAPI_ASSERT_OK_AND_ASSIGN(
      const auto generated, EmitHostAndSandboxeeSrc(R"cc(
        extern "C" int exported_api(int* out
                                    [[clang::annotate("sandbox", "out_ptr")]]);

        static int static_c_helper(int* unannotated_ptr) { return *unannotated_ptr; }

        static int static_forward_helper(int* unannotated_ptr);

        namespace {
        int anon_ns_helper(void* raw_ctx, int (*raw_cb)(void*)) {
          return raw_cb(raw_ctx);
        }
        }  // namespace

        extern "C" inline int inline_c_helper(int* unannotated_ptr) {
          return *unannotated_ptr + 1;
        }

        inline int inline_redecl_helper(int* unannotated_ptr);
        int inline_redecl_helper(int* unannotated_ptr);
      )cc"));

  EXPECT_THAT(generated.first, HasSubstr("exported_api("));
  EXPECT_THAT(generated.second, HasSubstr("sapi_wrapper_exported_api("));
  for (absl::string_view skipped : {
           "static_c_helper",
           "static_forward_helper",
           "anon_ns_helper",
           "inline_c_helper",
           "inline_redecl_helper",
       }) {
    EXPECT_THAT(generated.first, Not(HasSubstr(skipped)));
    EXPECT_THAT(generated.second, Not(HasSubstr(skipped)));
  }
}

TEST_F(SandboxedLibraryEmitterTest,
       RejectsExternalNonInlineDefinitionInAnnotationFile) {
  // Forgetting `SANDBOX_HOST_THUNK` / `SANDBOX_SANDBOXEE_THUNK` or defining a
  // non-`static` helper in the annotation file must fail instead of silently
  // dropping the function (even when the signature has no pointer parameters).
  EXPECT_THAT(EmitHostAndSandboxeeSrc(R"cc(
                extern "C" int forgotten_thunk(int x) {
                  return x + 1;
                }
              )cc"),
              StatusIs(absl::StatusCode::kUnknown,
                       HasSubstr("Tool invocation failed")));
}

TEST_F(SandboxedLibraryEmitterTest,
       SkipsUnannotatedNonInlineDefinitionInIncludedHeader) {
  constexpr absl::string_view kHeader = R"cc(
    extern "C" int exported_api(int x);
    extern "C" int header_defined_helper(int* unannotated_ptr) {
      return *unannotated_ptr + 2;
    }
  )cc";
  constexpr absl::string_view kAnnotations = R"cc(
#include "lib.h"
    extern "C" int exported_api(int x);
  )cc";

  SAPI_ASSERT_OK_AND_ASSIGN(
      const auto outputs,
      EmitLibraryAcrossTranslationUnits(kHeader, kAnnotations));
  EXPECT_THAT(outputs.host_src, HasSubstr("exported_api("));
  EXPECT_THAT(outputs.host_src, Not(HasSubstr("header_defined_helper")));
  EXPECT_THAT(outputs.sandboxee_src, Not(HasSubstr("header_defined_helper")));
}

TEST_F(SandboxedLibraryEmitterTest,
       RejectsAnnotatedNonInlineDefinitionInIncludedHeader) {
  constexpr absl::string_view kHeader = R"cc(
    extern "C" int header_defined_helper(int* ptr) {
      return *ptr;
    }
  )cc";
  constexpr absl::string_view kAnnotations = R"cc(
#include "lib.h"
    extern "C" int header_defined_helper(
        int* ptr [[clang::annotate("sandbox", "in_ptr")]]);
  )cc";

  EXPECT_THAT(EmitLibraryAcrossTranslationUnits(kHeader, kAnnotations),
              StatusIs(absl::StatusCode::kUnknown,
                       HasSubstr("Tool invocation failed")));
}

TEST_F(SandboxedLibraryEmitterTest,
       PreservesInternalLinkageHostAndSandboxeeThunks) {
  SAPI_ASSERT_OK_AND_ASSIGN(
      const auto generated, EmitHostAndSandboxeeSrc(R"cc(
        struct RawUnion {
          union {
            int* a;
            char* b;
          } u;
        };

        extern "C" int process_union(RawUnion* raw);

        namespace {
        [[clang::annotate("sandbox", "sandboxee_thunk", "process_union")]]
        int process_union_sandbox(int x) {
          return x + 1;
        }

        [[clang::annotate("sandbox", "host_thunk", "process_union")]]
        int process_union_host(RawUnion* raw) {
          return raw != nullptr ? process_union_sandbox(1) : 0;
        }
        }  // namespace
      )cc"));

  EXPECT_THAT(generated.first,
              HasSubstr("extern \"C\" int process_union(RawUnion* raw)"));
  EXPECT_THAT(generated.first, HasSubstr("process_union_sandbox(1)"));
  EXPECT_THAT(generated.second,
              HasSubstr("extern \"C\" int process_union_sandbox(int x)"));
}

TEST_F(SandboxedLibraryEmitterTest,
       HostThunkAllowsUnannotatedParamsReturnAndExcessArgsAcrossTus) {
  constexpr absl::string_view kHeader = R"cc(
#ifndef MY_LIB_H_
#define MY_LIB_H_
    struct RawPacket {
      int tag;
      union {
        int* ints;
        char* bytes;
      } payload;
    };

    extern "C" RawPacket* complex_c_api(RawPacket* pkt, int (*raw_cb)(void*),
                                        void* ctx, int a0, int a1, int a2,
                                        int a3, int a4, int a5, int a6, int a7,
                                        int a8, int a9, int a10, int a11,
                                        int a12, int a13, int a14, int a15,
                                        int a16);
#endif
  )cc";
  constexpr absl::string_view kAnnotations = R"cc(
#include "lib.h"

    [[clang::annotate("sandbox", "sandboxee_thunk", "complex_c_api")]]
    int complex_c_api_sandbox(int tag) {
      return tag + 1;
    }

    [[clang::annotate("sandbox", "host_thunk", "complex_c_api")]]
    RawPacket* complex_c_api_host(RawPacket* pkt, int (*raw_cb)(void*),
                                  void* ctx, int a0, int a1, int a2, int a3,
                                  int a4, int a5, int a6, int a7, int a8,
                                  int a9, int a10, int a11, int a12, int a13,
                                  int a14, int a15, int a16) {
      if (pkt != nullptr) {
        pkt->tag = complex_c_api_sandbox(pkt->tag + a0 + a16);
      }
      return pkt;
    }
  )cc";

  SAPI_ASSERT_OK_AND_ASSIGN(
      GeneratedLibraryOutputs outputs,
      EmitLibraryAcrossTranslationUnits(kHeader, kAnnotations));
  EXPECT_THAT(outputs.host_src,
              HasSubstr("extern \"C\" RawPacket* complex_c_api("));
  EXPECT_THAT(outputs.host_src, HasSubstr("complex_c_api_sandbox("));
  EXPECT_THAT(outputs.sandboxee_hdr,
              HasSubstr("sapi_wrapper_complex_c_api_sandbox("));
  EXPECT_THAT(outputs.sandboxee_hdr,
              Not(HasSubstr("sapi_wrapper_complex_c_api(")));
  EXPECT_THAT(outputs.sandboxee_src, HasSubstr("int (*raw_cb)(void*)"));
  EXPECT_THAT(outputs.sandboxee_src,
              HasSubstr("extern \"C\" int complex_c_api_sandbox(int tag)"));
}

TEST_F(SandboxedLibraryEmitterTest,
       HostOnlyThunkSkipsSandboxeeWrapperGeneration) {
  constexpr absl::string_view kHeader = R"cc(
    extern "C" void custom_free(void* ptr);
  )cc";
  constexpr absl::string_view kAnnotations = R"cc(
#include "lib.h"

    [[clang::annotate("sandbox", "host_thunk", "custom_free")]]
    void custom_free_host(void* ptr) {
      (void)ptr;
    }
  )cc";

  SAPI_ASSERT_OK_AND_ASSIGN(
      GeneratedLibraryOutputs outputs,
      EmitLibraryAcrossTranslationUnits(kHeader, kAnnotations));
  EXPECT_THAT(outputs.host_src,
              HasSubstr("extern \"C\" void custom_free(void* ptr)"));
  EXPECT_THAT(outputs.sandboxee_hdr,
              Not(HasSubstr("sapi_wrapper_custom_free")));
  EXPECT_THAT(outputs.sandboxee_src, Not(HasSubstr("custom_free")));
  EXPECT_THAT(outputs.sandboxee_main, Not(HasSubstr("custom_free")));
}

TEST_F(SandboxedLibraryEmitterTest,
       RejectsConflictingHostOrSandboxeeThunksTargetingSameFunction) {
  EXPECT_THAT(EmitHostAndSandboxeeSrc(R"cc(
                extern "C" int target_fn(int x);
                [[clang::annotate("sandbox", "host_thunk", "target_fn")]]
                int target_fn_host_a(int x) {
                  return x + 1;
                }
                [[clang::annotate("sandbox", "host_thunk", "target_fn")]]
                int target_fn_host_b(int x) {
                  return x + 2;
                }
              )cc"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("Function target_fn has conflicting "
                                 "SANDBOX_HOST_THUNK definitions")));

  EXPECT_THAT(EmitHostAndSandboxeeSrc(R"cc(
                extern "C" int target_fn(int x);
                [[clang::annotate("sandbox", "sandboxee_thunk", "target_fn")]]
                int target_fn_sb_a(int x) {
                  return x + 1;
                }
                [[clang::annotate("sandbox", "sandboxee_thunk", "target_fn")]]
                int target_fn_sb_b(int x) {
                  return x + 2;
                }
              )cc"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("Function target_fn has conflicting "
                                 "SANDBOX_SANDBOXEE_THUNK definitions")));
}

TEST_F(SandboxedLibraryEmitterTest,
       RejectsUnannotatedPointerParamWithoutHostThunkSingleTu) {
  EXPECT_THAT(EmitHostAndSandboxeeSrc(R"cc(
                extern "C" int unthunked_api(int* raw_ptr);
              )cc"),
              Not(IsOk()));
}

TEST_F(SandboxedLibraryEmitterTest,
       RejectsUnannotatedPointerParamWithoutHostThunkAcrossTranslationUnits) {
  constexpr absl::string_view kHeader = R"cc(
    extern "C" int unthunked_api(int* raw_ptr);
    extern "C" int thunked_api(void* opaque);
  )cc";
  constexpr absl::string_view kAnnotations = R"cc(
    [[clang::annotate("sandbox", "host_thunk", "thunked_api")]]
    int thunked_api_host(void* opaque) {
      return opaque != nullptr ? 1 : 0;
    }
  )cc";

  EXPECT_THAT(EmitLibraryAcrossTranslationUnits(kHeader, kAnnotations),
              Not(IsOk()));
  // The host thunk covers `thunked_api`, so only `unthunked_api` fails.
  EXPECT_THAT(
      EmitLibraryAcrossTranslationUnits(
          "extern \"C\" int thunked_api(void* opaque);\n", kAnnotations),
      IsOk());
}

TEST_F(SandboxedLibraryEmitterTest,
       RejectsUnannotatedTargetWithOnlySandboxeeThunk) {
  constexpr absl::string_view kHeader = R"cc(
    extern "C" int half_thunked(int* raw_ptr);
  )cc";
  constexpr absl::string_view kAnnotations = R"cc(
    [[clang::annotate("sandbox", "sandboxee_thunk", "half_thunked")]]
    int half_thunked_sandbox(int x) {
      return x;
    }
  )cc";

  EXPECT_THAT(EmitLibraryAcrossTranslationUnits(kHeader, kAnnotations),
              Not(IsOk()));
}

TEST_F(SandboxedLibraryEmitterTest,
       RejectsUnannotatedPointerParamOnSandboxeeThunk) {
  constexpr absl::string_view kHeader = R"cc(
    extern "C" int target_fn(void* raw);
  )cc";
  constexpr absl::string_view kAnnotations = R"cc(
#include "lib.h"

    [[clang::annotate("sandbox", "sandboxee_thunk", "target_fn")]]
    int target_fn_sandbox(int* unannotated_thunk_param) {
      return *unannotated_thunk_param;
    }

    [[clang::annotate("sandbox", "host_thunk", "target_fn")]]
    int target_fn_host(void* raw) {
      return raw != nullptr ? 1 : 0;
    }
  )cc";

  EXPECT_THAT(EmitLibraryAcrossTranslationUnits(kHeader, kAnnotations),
              Not(IsOk()));
}

TEST_F(SandboxedLibraryEmitterTest, RejectsHostThunkForMissingTargetFunction) {
  EXPECT_THAT(
      EmitHostAndSandboxeeSrc(R"cc(
        [[clang::annotate("sandbox", "host_thunk", "nonexistent_fn")]]
        void missing_host() {}
      )cc"),
      StatusIs(absl::StatusCode::kNotFound,
               HasSubstr("Function nonexistent_fn is not found, but has a host "
                         "thunk.")));
}

TEST_F(SandboxedLibraryEmitterTest,
       RejectsSameNamedNamespacedCppFunctionAlongsideHostThunk) {
  constexpr absl::string_view kAnnotations = R"cc(
    [[clang::annotate("sandbox", "host_thunk", "target_fn")]]
    int target_fn_host(int* raw) {
      return raw != nullptr ? *raw : 0;
    }
  )cc";
  // A C host thunk on `extern "C" target_fn` must not relax annotation checks
  // on a same-named C++ function in another namespace (parameter or return).
  EXPECT_THAT(
      EmitLibraryAcrossTranslationUnits(R"cc(
                                          extern "C" int target_fn(int* raw);
                                          namespace other {
                                          int target_fn(int* unannotated_ptr);
                                          }  // namespace other
                                        )cc",
                                        kAnnotations),
      Not(IsOk()));
  constexpr absl::string_view kReturnHeader = R"cc(
    extern "C" int target_fn(int* raw);
    struct RawResult {
      int* ptr;
    };
    namespace other {
    RawResult target_fn();
    }  // namespace other
  )cc";
  EXPECT_THAT(EmitLibraryAcrossTranslationUnits(kReturnHeader, kAnnotations),
              Not(IsOk()));
}

TEST_F(SandboxedLibraryEmitterTest,
       RejectsSameNamedGlobalCppOverloadAlongsideHostThunk) {
  constexpr absl::string_view kAnnotations = R"cc(
    [[clang::annotate("sandbox", "host_thunk", "target_fn")]]
    int target_fn_host(int* raw) {
      return raw != nullptr ? *raw : 0;
    }
  )cc";
  // A global-scope C++ overload shares the qualified name `target_fn` but has a
  // mangled linkage name, so it must not match the C host thunk.
  EXPECT_THAT(
      EmitLibraryAcrossTranslationUnits(R"cc(
                                          extern "C" int target_fn(int* raw);
                                          int target_fn(double* unannotated_overload);
                                        )cc",
                                        kAnnotations),
      Not(IsOk()));
}

}  // namespace
}  // namespace sapi
