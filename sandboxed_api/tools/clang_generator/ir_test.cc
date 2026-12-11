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

#include "sandboxed_api/tools/clang_generator/ir.h"

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/container/flat_hash_map.h"
#include "absl/functional/overload.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "clang/AST/ASTConsumer.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclBase.h"
#include "clang/AST/RecursiveASTVisitor.h"
#include "clang/AST/Stmt.h"
#include "clang/Basic/LLVM.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Frontend/FrontendAction.h"
#include "clang/Frontend/FrontendActions.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Casting.h"
#include "sandboxed_api/call.h"
#include "sandboxed_api/testing.h"
#include "sandboxed_api/tools/clang_generator/annotations.h"
#include "sandboxed_api/tools/clang_generator/arg_converter.h"
#include "sandboxed_api/tools/clang_generator/codegen.h"
#include "sandboxed_api/tools/clang_generator/frontend_action_test_util.h"
#include "sandboxed_api/tools/clang_generator/generator.h"

namespace sapi {
namespace ir {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;
using ::testing::AllOf;
using ::testing::HasSubstr;

TEST(IrTest, LibraryFindFunction) {
  Library lib{
      .name = "MyLib",
      .functions = {Function{.name = "foo"}, Function{.name = "bar"}},
  };
  EXPECT_NE(lib.FindFunction("foo"), nullptr);
  EXPECT_EQ(lib.FindFunction("foo")->name, "foo");
  EXPECT_NE(lib.FindFunction("bar"), nullptr);
  EXPECT_EQ(lib.FindFunction("baz"), nullptr);

  const Library& const_lib = lib;
  EXPECT_NE(const_lib.FindFunction("foo"), nullptr);
  EXPECT_EQ(const_lib.FindFunction("baz"), nullptr);
}

TEST(IrTest, FunctionFindParameter) {
  Function func{
      .name = "my_func",
      .parameters = {Parameter{.name = "p1"}, Parameter{.name = "p2"}},
  };
  EXPECT_NE(func.FindParameter("p1"), nullptr);
  EXPECT_EQ(func.FindParameter("p1")->name, "p1");
  EXPECT_NE(func.FindParameter("p2"), nullptr);
  EXPECT_EQ(func.FindParameter("p3"), nullptr);

  const Function& const_func = func;
  EXPECT_NE(const_func.FindParameter("p1"), nullptr);
  EXPECT_EQ(const_func.FindParameter("p3"), nullptr);
}

TEST(IrTest, ParameterSemanticQueries) {
  Parameter in_ptr{
      .name = "src",
      .type = {.kind = TypeKind::kPointer},
      .payload = BufferParam{.direction = PointerDir::kIn,
                             .bounds = bounds::ElemCount{.size_expr = "n"}},
  };
  EXPECT_TRUE(in_ptr.IsInput());
  EXPECT_FALSE(in_ptr.IsOutput());
  EXPECT_FALSE(in_ptr.IsOpaque());
  EXPECT_EQ(in_ptr.direction(), PointerDir::kIn);
  ASSERT_TRUE(in_ptr.Is<BufferParam>());
  EXPECT_EQ(
      std::get<bounds::ElemCount>(in_ptr.As<BufferParam>()->bounds).size_expr,
      "n");

  Parameter out_ptr{
      .name = "dst",
      .type = {.kind = TypeKind::kPointer},
      .payload = BufferParam{.direction = PointerDir::kOut,
                             .bounds = bounds::ElemCount{.size_expr = "n"}},
  };
  EXPECT_FALSE(out_ptr.IsInput());
  EXPECT_TRUE(out_ptr.IsOutput());
  EXPECT_FALSE(out_ptr.IsOpaque());

  Parameter inout_ptr{
      .name = "buf",
      .type = {.kind = TypeKind::kPointer},
      .payload = BufferParam{.direction = PointerDir::kInOut,
                             .bounds = bounds::ElemCount{.size_expr = "n"}},
  };
  EXPECT_TRUE(inout_ptr.IsInput());
  EXPECT_TRUE(inout_ptr.IsOutput());
  EXPECT_TRUE(inout_ptr.IsInOut());
  EXPECT_FALSE(inout_ptr.IsOpaque());

  Parameter opaque_ptr{
      .name = "handle",
      .type = {.kind = TypeKind::kPointer},
      .payload = OpaquePointerParam{.direction = PointerDir::kSandboxOpaque},
  };
  EXPECT_FALSE(opaque_ptr.IsInput());
  EXPECT_FALSE(opaque_ptr.IsOutput());
  EXPECT_TRUE(opaque_ptr.IsOpaque());
  ASSERT_TRUE(opaque_ptr.Is<OpaquePointerParam>());

  Parameter host_opaque_ptr{
      .name = "host_h",
      .type = {.kind = TypeKind::kPointer},
      .payload = OpaquePointerParam{.direction = PointerDir::kHostOpaque},
  };
  EXPECT_FALSE(host_opaque_ptr.IsInput());
  EXPECT_FALSE(host_opaque_ptr.IsOutput());
  EXPECT_TRUE(host_opaque_ptr.IsOpaque());

  // CppStringParam
  Parameter cpp_str_in{
      .name = "s_in",
      .type = {.kind = TypeKind::kString},
      .payload = CppStringParam{.direction = PointerDir::kIn},
  };
  EXPECT_TRUE(cpp_str_in.IsInput());
  EXPECT_FALSE(cpp_str_in.IsOutput());
  EXPECT_EQ(cpp_str_in.direction(), PointerDir::kIn);

  Parameter cpp_str_out{
      .name = "s_out",
      .type = {.kind = TypeKind::kString},
      .payload = CppStringParam{.direction = PointerDir::kOut},
  };
  EXPECT_FALSE(cpp_str_out.IsInput());
  EXPECT_TRUE(cpp_str_out.IsOutput());
  EXPECT_EQ(cpp_str_out.direction(), PointerDir::kOut);

  // Null-terminated C-string buffer.
  Parameter cstr{
      .name = "cstr",
      .type = {.kind = TypeKind::kPointer},
      .payload = BufferParam{.direction = PointerDir::kIn,
                             .bounds = bounds::NullTerminated{}},
  };
  EXPECT_TRUE(cstr.IsInput());
  EXPECT_FALSE(cstr.IsOutput());
  EXPECT_EQ(cstr.direction(), PointerDir::kIn);

  // StructSyncParam
  Parameter sync{
      .name = "sync",
      .type = {.kind = TypeKind::kPointer},
      .payload = StructSyncParam{.direction = PointerDir::kOut},
  };
  EXPECT_FALSE(sync.IsInput());
  EXPECT_TRUE(sync.IsOutput());
  EXPECT_EQ(sync.direction(), PointerDir::kOut);

  // ScalarParam
  Parameter scalar_param{
      .name = "count",
      .type = {.kind = TypeKind::kScalar},
      .payload = ScalarParam{},
  };
  EXPECT_FALSE(scalar_param.IsInput());
  EXPECT_FALSE(scalar_param.IsOutput());
  EXPECT_EQ(scalar_param.direction(), std::nullopt);
  EXPECT_FALSE(scalar_param.uninitialized());

  // VoidParam
  Parameter void_param{
      .name = "sapi_ret_arg",
      .type = {.kind = TypeKind::kVoid},
      .is_return_value = true,
      .payload = VoidParam{},
  };
  EXPECT_FALSE(void_param.IsInput());
  EXPECT_FALSE(void_param.IsOutput());
  EXPECT_EQ(void_param.direction(), std::nullopt);
  EXPECT_FALSE(void_param.uninitialized());
}

TEST(IrTest, VisitorPatternDispatch) {
  Parameter scalar{.name = "val", .payload = ScalarParam{}};
  Parameter buf{.name = "buf",
                .payload = BufferParam{
                    .direction = PointerDir::kIn,
                    .bounds = bounds::ElemCount{.size_expr = "10"},
                }};
  Parameter cpp_str{.name = "str", .payload = CppStringParam{}};

  auto describe = [](const Parameter& p) {
    return std::visit(
        absl::Overload{
            [](const ScalarParam&) { return "scalar"; },
            [](const BufferParam&) { return "buffer"; },
            [](const CppStringParam&) { return "cpp_string"; },
            [](const OpaquePointerParam&) { return "opaque"; },
            [](const StructSyncParam&) { return "struct_sync"; },
            [](const CallbackParam&) { return "callback"; },
            [](const SandboxeeCallbackParam&) { return "sandboxee_callback"; },
            [](const VoidParam&) { return "void"; },
        },
        p.payload);
  };

  EXPECT_EQ(describe(scalar), "scalar");
  EXPECT_EQ(describe(buf), "buffer");
  EXPECT_EQ(describe(cpp_str), "cpp_string");
}

class IrConvertTest : public ::sapi::FrontendActionTest {
 protected:
  static constexpr absl::string_view kStdStubs = R"cc(
    namespace std {
    template <typename CharT>
    class basic_string {
     public:
      ~basic_string();
    };
    using string = basic_string<char>;

    template <typename CharT>
    class basic_string_view {
     public:
      ~basic_string_view();
    };
    using string_view = basic_string_view<char>;

    template <typename T>
    class function;
    template <typename R, typename... Args>
    class function<R(Args...)> {
     public:
      ~function();
    };
    }  // namespace std
  )cc";

  absl::StatusOr<Function> ConvertSnippetToIR(
      absl::string_view code, absl::string_view target_name = "",
      const absl::flat_hash_map<std::string, RecordAnnotations>&
          record_annotations = {},
      const absl::flat_hash_map<std::string, CallbackTypedef>&
          callback_typedefs = {}) {
    std::optional<Function> result_func;
    absl::Status conversion_status = absl::NotFoundError(
        absl::StrCat("Target function '", target_name, "' not found"));
    absl::flat_hash_map<std::string, RecordAnnotations> records =
        record_annotations;
    absl::flat_hash_map<std::string, CallbackTypedef> typedefs =
        callback_typedefs;
    absl::flat_hash_map<std::string, PointeeContract> pointee_contracts;
    // Outlives the frontend action below, which only holds a reference.
    const ConversionContext conv_ctx{
        .record_annotations = records,
        .callback_typedefs = typedefs,
        .pointee_contracts = pointee_contracts,
    };

    class ExtractAction : public clang::ASTFrontendAction {
     public:
      ExtractAction(
          absl::string_view target_name, const ConversionContext& conv_ctx,
          absl::flat_hash_map<std::string, RecordAnnotations>& records,
          absl::flat_hash_map<std::string, CallbackTypedef>& callback_typedefs,
          absl::flat_hash_map<std::string, PointeeContract>& pointee_contracts,
          std::optional<Function>& out_func, absl::Status& out_status)
          : target_name_(target_name),
            conv_ctx_(conv_ctx),
            records_(records),
            callback_typedefs_(callback_typedefs),
            pointee_contracts_(pointee_contracts),
            out_func_(out_func),
            out_status_(out_status) {}

      std::unique_ptr<clang::ASTConsumer> CreateASTConsumer(
          clang::CompilerInstance&, llvm::StringRef) override {
        class Consumer : public clang::ASTConsumer,
                         public clang::RecursiveASTVisitor<Consumer> {
         public:
          Consumer(absl::string_view target_name,
                   const ConversionContext& conv_ctx,
                   absl::flat_hash_map<std::string, RecordAnnotations>& records,
                   absl::flat_hash_map<std::string, CallbackTypedef>&
                       callback_typedefs,
                   absl::flat_hash_map<std::string, PointeeContract>&
                       pointee_contracts,
                   std::optional<Function>& out_func, absl::Status& out_status)
              : target_name_(target_name),
                conv_ctx_(conv_ctx),
                records_(records),
                callback_typedefs_(callback_typedefs),
                pointee_contracts_(pointee_contracts),
                out_func_(out_func),
                out_status_(out_status) {}

          void HandleTranslationUnit(clang::ASTContext& context) override {
            TraverseDecl(context.getTranslationUnitDecl());
            for (const clang::RecordDecl* rec : annotated_records_) {
              absl::StatusOr<RecordAnnotations> rec_ann =
                  ParseRecordAnnotations(*rec);
              if (!rec_ann.ok()) {
                out_status_ = rec_ann.status();
                return;
              }
              std::string rec_name = rec_ann->name;
              records_.insert_or_assign(std::move(rec_name),
                                        *std::move(rec_ann));
            }
            for (const clang::TypedefNameDecl* td : typedefs_) {
              if (td != td->getMostRecentDecl() &&
                  !HasSandboxAnnotations(*td)) {
                continue;
              }
              absl::StatusOr<CallbackTypedef> cb_typedef =
                  ParseCallbackTypedef(*td);
              if (!cb_typedef.ok()) {
                out_status_ = cb_typedef.status();
                return;
              }
              std::string typedef_name = cb_typedef->name;
              auto [it, inserted] = callback_typedefs_.try_emplace(
                  std::move(typedef_name), *std::move(cb_typedef));
              if (!inserted) {
                out_status_ = absl::InvalidArgumentError(
                    absl::StrCat("callback typedef ", it->first,
                                 " is annotated more than once"));
                return;
              }
              if (absl::StatusOr<InvokerConversion> conversion =
                      ConvertCallbackTypedefToInvokerIR(*td, it->second,
                                                        conv_ctx_);
                  conversion.ok() && !conversion->invoker.has_value()) {
                it->second.no_reverse_reason =
                    std::move(conversion->no_reverse_reason);
              }
            }
            for (const clang::TypedefNameDecl* td : pointee_typedefs_) {
              absl::StatusOr<PointeeContract> contract =
                  ParsePointeeContract(*td);
              if (!contract.ok()) {
                out_status_ = contract.status();
                return;
              }
              if (contract->annotations.pointee_contract.has_value() &&
                  !pointee_contracts_.contains(
                      *contract->annotations.pointee_contract)) {
                contract->annotations.pointee_contract = std::nullopt;
              }
              std::string contract_name = contract->name;
              auto [it, inserted] = pointee_contracts_.try_emplace(
                  std::move(contract_name), *std::move(contract));
              if (!inserted) {
                out_status_ = absl::InvalidArgumentError(
                    absl::StrCat("pointee typedef ", it->first,
                                 " is annotated more than once"));
                return;
              }
            }
            for (const clang::FunctionDecl* func_decl : functions_) {
              if (target_name_.empty() ||
                  func_decl->getNameAsString() == target_name_ ||
                  func_decl->getNameAsString() == "Target" ||
                  func_decl->getNameAsString() == "target") {
                absl::StatusOr<Function> converted =
                    ConvertFunctionToIR(func_decl, conv_ctx_);
                if (!converted.ok()) {
                  out_status_ = converted.status();
                } else {
                  out_func_ = *std::move(converted);
                  out_status_ = absl::OkStatus();
                }
                return;
              }
            }
          }

          bool VisitTypedefNameDecl(clang::TypedefNameDecl* td) {
            if (GetCallbackTypedefProto(*td) != nullptr) {
              typedefs_.push_back(td);
            } else if (HasSandboxAnnotations(*td)) {
              pointee_typedefs_.push_back(td);
            }
            return true;
          }

          bool VisitFunctionDecl(clang::FunctionDecl* func_decl) {
            if (func_decl->getIdentifier() != nullptr &&
                func_decl->getName().starts_with("sandbox_annotation_")) {
              if (const auto* body =
                      llvm::dyn_cast_or_null<clang::CompoundStmt>(
                          func_decl->getBody());
                  body != nullptr && body->size() == 1) {
                if (const auto* ds =
                        llvm::dyn_cast<clang::DeclStmt>(body->body_front());
                    ds != nullptr && ds->isSingleDecl()) {
                  if (const auto* rec = llvm::dyn_cast<clang::RecordDecl>(
                          ds->getSingleDecl())) {
                    annotated_records_.push_back(rec);
                  }
                }
              }
              return true;
            }
            functions_.push_back(func_decl);
            return true;
          }

         private:
          std::string target_name_;
          const ConversionContext& conv_ctx_;
          absl::flat_hash_map<std::string, RecordAnnotations>& records_;
          absl::flat_hash_map<std::string, CallbackTypedef>& callback_typedefs_;
          absl::flat_hash_map<std::string, PointeeContract>& pointee_contracts_;
          std::optional<Function>& out_func_;
          absl::Status& out_status_;
          std::vector<const clang::RecordDecl*> annotated_records_;
          std::vector<const clang::TypedefNameDecl*> typedefs_;
          std::vector<const clang::TypedefNameDecl*> pointee_typedefs_;
          std::vector<const clang::FunctionDecl*> functions_;
        };
        return std::make_unique<Consumer>(
            target_name_, conv_ctx_, records_, callback_typedefs_,
            pointee_contracts_, out_func_, out_status_);
      }

     private:
      std::string target_name_;
      const ConversionContext& conv_ctx_;
      absl::flat_hash_map<std::string, RecordAnnotations>& records_;
      absl::flat_hash_map<std::string, CallbackTypedef>& callback_typedefs_;
      absl::flat_hash_map<std::string, PointeeContract>& pointee_contracts_;
      std::optional<Function>& out_func_;
      absl::Status& out_status_;
    };

    absl::Status run_status = RunFrontendAction(
        code, std::make_unique<ExtractAction>(target_name, conv_ctx, records,
                                              typedefs, pointee_contracts,
                                              result_func, conversion_status));
    if (!run_status.ok()) return run_status;
    if (!conversion_status.ok()) return conversion_status;
    return *std::move(result_func);
  }
};

TEST_F(IrConvertTest, ASTToFunctionIRConversion) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    extern "C" void process_buffer(
        const char* src [[clang::annotate("sandbox", "in_ptr")]]
        [[clang::annotate("sandbox", "elem_sized_by", "n")]],
        char* dst [[clang::annotate("sandbox", "out_ptr")]]
        [[clang::annotate("sandbox", "elem_sized_by", "n")]],
        unsigned long n);
  )",
                                               "process_buffer"));
  EXPECT_EQ(func.name, "process_buffer");
  EXPECT_EQ(func.parameters.size(), 3);
  EXPECT_EQ(func.parameters[0].name, "src");
  EXPECT_EQ(func.parameters[0].direction(), PointerDir::kIn);
  ASSERT_TRUE(func.parameters[0].Is<BufferParam>());
  const auto* src = func.parameters[0].As<BufferParam>();
  ASSERT_TRUE(std::holds_alternative<bounds::ElemCount>(src->bounds));
  EXPECT_EQ(std::get<bounds::ElemCount>(src->bounds).size_expr, "n");

  EXPECT_EQ(func.parameters[1].name, "dst");
  EXPECT_EQ(func.parameters[1].direction(), PointerDir::kOut);
  ASSERT_TRUE(func.parameters[1].Is<BufferParam>());
  const auto* dst = func.parameters[1].As<BufferParam>();
  ASSERT_TRUE(std::holds_alternative<bounds::ElemCount>(dst->bounds));
  EXPECT_EQ(std::get<bounds::ElemCount>(dst->bounds).size_expr, "n");

  EXPECT_EQ(func.parameters[2].name, "n");
  ASSERT_TRUE(func.parameters[2].Is<ScalarParam>());
}

TEST_F(IrConvertTest, ASTToFunctionIRConversionWithDereferencedPointerSize) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    extern "C" void read_data(
        char* buf [[clang::annotate("sandbox", "inout_ptr")]]
        [[clang::annotate("sandbox", "elem_sized_by", "*len")]],
        int* len [[clang::annotate("sandbox", "inout_ptr")]],
        char* other [[clang::annotate("sandbox", "in_ptr")]]
        [[clang::annotate("sandbox", "elem_sized_by", " *len ")]]);
  )",
                                               "read_data"));
  ASSERT_EQ(func.parameters.size(), 3);
  const auto* buf0 = func.parameters[0].As<BufferParam>();
  ASSERT_NE(buf0, nullptr);
  ASSERT_TRUE(std::holds_alternative<bounds::ElemCount>(buf0->bounds));
  EXPECT_EQ(std::get<bounds::ElemCount>(buf0->bounds).size_expr, "*len");
  const auto* buf2 = func.parameters[2].As<BufferParam>();
  ASSERT_NE(buf2, nullptr);
  ASSERT_TRUE(std::holds_alternative<bounds::ElemCount>(buf2->bounds));
  EXPECT_EQ(std::get<bounds::ElemCount>(buf2->bounds).size_expr, " *len ");
  // Both spellings have to resolve to the sibling `len`, which validation is
  // what now observes: an unresolvable name would be rejected here.
  Library lib{.name = "MyLib", .functions = {func}};
  EXPECT_THAT(ValidateAndLinkLibraryIR(lib), IsOk());
}

TEST_F(IrConvertTest, ASTToFunctionIRConversionWithCallback) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    extern "C" void register_handler(int (*handler)(int code, const char* msg));
  )",
                                               "register_handler"));
  EXPECT_EQ(func.name, "register_handler");
  ASSERT_EQ(func.parameters.size(), 1);
  const Parameter& cb_param = func.parameters[0];
  EXPECT_EQ(cb_param.name, "handler");
  EXPECT_EQ(cb_param.type.kind, TypeKind::kCallback);
  ASSERT_TRUE(cb_param.Is<CallbackParam>());
  const auto* cb = cb_param.As<CallbackParam>();
  ASSERT_NE(cb->return_value, nullptr);
  EXPECT_EQ(cb->return_value->type.canonical_name, "int");
  EXPECT_TRUE(cb->return_value->Is<ScalarParam>());
  ASSERT_EQ(cb->callback_parameters.size(), 2);
  EXPECT_EQ(cb->callback_parameters[0].name, "code");
  EXPECT_TRUE(cb->callback_parameters[0].Is<ScalarParam>());
  EXPECT_EQ(cb->callback_parameters[1].name, "msg");
  EXPECT_TRUE(cb->callback_parameters[1].Is<BufferParam>());
}

// C++ functors (`std::function`, `absl::AnyInvocable`) are recognized as
// callbacks just like plain function pointers, and record the template they
// came from so the emitter can reconstruct the host-side type.
TEST_F(IrConvertTest, ASTToFunctionIRConversionWithFunctorCallback) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(absl::StrCat(kStdStubs, R"(
    extern "C" void register_functor(
        std::function<int(int code, const char* msg)> handler);
  )"),
                                               "register_functor"));
  ASSERT_EQ(func.parameters.size(), 1);
  const Parameter& cb_param = func.parameters[0];
  EXPECT_EQ(cb_param.name, "handler");
  EXPECT_EQ(cb_param.type.kind, TypeKind::kCallback);
  ASSERT_TRUE(cb_param.Is<CallbackParam>());
  const auto* cb = cb_param.As<CallbackParam>();
  EXPECT_EQ(cb->functor_template_name, "std::function");
  ASSERT_NE(cb->return_value, nullptr);
  EXPECT_EQ(cb->return_value->type.canonical_name, "int");
  ASSERT_EQ(cb->callback_parameters.size(), 2);
  EXPECT_EQ(cb->callback_parameters[0].name, "code");
  EXPECT_TRUE(cb->callback_parameters[0].Is<ScalarParam>());
  EXPECT_EQ(cb->callback_parameters[1].name, "msg");
  EXPECT_TRUE(cb->callback_parameters[1].Is<BufferParam>());
}

// Verifies that a callback `typedef` supplies the return-buffer bounds,
// lifetime, `uninitialized` flag, and parameter names for a pointer-returning
// callback, and composes with `alias_callback_return` on the outer function.
TEST_F(IrConvertTest,
       CallbackTypedefReturnedBufferWithSizeExprAndUninitialized) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    typedef unsigned char* (*chunk_allocator)(unsigned long other_count,
                                              unsigned long);

    [[clang::annotate("sandbox", "lifetime_outer_call")]]
    [[clang::annotate("sandbox", "elem_sized_by", "count * elem_size")]]
    [[clang::annotate("sandbox", "uninitialized")]]
    typedef unsigned char* (*chunk_allocator)(unsigned long count,
                                              unsigned long elem_size);

    extern "C"
    [[clang::annotate("sandbox", "alias_callback_return", "alloc")]]
    unsigned char* compress(chunk_allocator alloc);
  )",
                                               "compress"));
  Library lib{.name = "MyLib", .functions = {func}};
  ASSERT_THAT(ValidateAndLinkLibraryIR(lib), IsOk());

  const Function& linked = lib.functions[0];
  ASSERT_TRUE(linked.return_value.has_value());
  ASSERT_TRUE(linked.return_value->Is<BufferParam>());
  EXPECT_TRUE(std::holds_alternative<lifetime::AliasCallbackReturn>(
      linked.return_value->As<BufferParam>()->lifetime));

  ASSERT_EQ(linked.parameters.size(), 1);
  ASSERT_TRUE(linked.parameters[0].Is<CallbackParam>());
  const CallbackParam* cb = linked.parameters[0].As<CallbackParam>();
  EXPECT_TRUE(cb->uninitialized);
  EXPECT_TRUE(cb->is_callback_return_aliased);

  ASSERT_NE(cb->return_value, nullptr);
  ASSERT_TRUE(cb->return_value->Is<BufferParam>());
  const BufferParam* returned = cb->return_value->As<BufferParam>();
  EXPECT_EQ(returned->direction, PointerDir::kOut);
  EXPECT_TRUE(std::holds_alternative<lifetime::ScopedCall>(returned->lifetime));
  ASSERT_TRUE(std::holds_alternative<bounds::ElemCount>(returned->bounds));
  EXPECT_EQ(std::get<bounds::ElemCount>(returned->bounds).size_expr,
            "count * elem_size");

  // Redeclared typedef parameter names override both conflicting
  // (`other_count`) and omitted parameter names from the original declaration.
  ASSERT_EQ(cb->callback_parameters.size(), 2);
  EXPECT_EQ(cb->callback_parameters[0].name, "count");
  EXPECT_EQ(cb->callback_parameters[1].name, "elem_size");
}

// Verifies that an annotated callback `typedef` redeclaration can annotate an
// unannotated C `typedef` callback with a `host_opaque_ptr` closure parameter
// and `in_ptr`, `out_ptr`, and `inout_ptr` buffers, and that sibling
// references resolve against the redeclared typedef's parameter names.
TEST_F(IrConvertTest, CallbackTypedefWithRedeclarationsAndInputOutputBuffers) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    typedef int (*transform_chunk_cb)(void* ctx, const unsigned char* src,
                                      unsigned long n, unsigned char* dst,
                                      unsigned long* total_written);

    typedef int (*transform_chunk_cb)(
        void* user_data [[clang::annotate("sandbox", "host_opaque_ptr")]],
        const unsigned char* in
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "elem_sized_by", "len")]],
        unsigned long len,
        unsigned char* out
            [[clang::annotate("sandbox", "out_ptr")]]
            [[clang::annotate("sandbox", "elem_sized_by", "len")]],
        unsigned long* written [[clang::annotate("sandbox", "inout_ptr")]]);

    extern "C" int run_pipeline(transform_chunk_cb cb);
  )",
                                               "run_pipeline"));
  Library lib{.name = "MyLib", .functions = {func}};
  ASSERT_THAT(ValidateAndLinkLibraryIR(lib), IsOk());

  ASSERT_EQ(func.parameters.size(), 1);
  ASSERT_TRUE(func.parameters[0].Is<CallbackParam>());
  const CallbackParam* cb = func.parameters[0].As<CallbackParam>();
  ASSERT_NE(cb->return_value, nullptr);
  EXPECT_TRUE(cb->return_value->Is<ScalarParam>());
  ASSERT_EQ(cb->callback_parameters.size(), 5);

  EXPECT_EQ(cb->callback_parameters[0].name, "user_data");
  ASSERT_TRUE(cb->callback_parameters[0].Is<OpaquePointerParam>());
  EXPECT_EQ(cb->callback_parameters[0].direction(), PointerDir::kHostOpaque);

  EXPECT_EQ(cb->callback_parameters[1].name, "in");
  ASSERT_TRUE(cb->callback_parameters[1].Is<BufferParam>());
  const BufferParam* in_buf = cb->callback_parameters[1].As<BufferParam>();
  EXPECT_EQ(in_buf->direction, PointerDir::kIn);
  ASSERT_TRUE(std::holds_alternative<bounds::ElemCount>(in_buf->bounds));
  EXPECT_EQ(std::get<bounds::ElemCount>(in_buf->bounds).size_expr, "len");

  EXPECT_EQ(cb->callback_parameters[2].name, "len");
  EXPECT_TRUE(cb->callback_parameters[2].Is<ScalarParam>());

  EXPECT_EQ(cb->callback_parameters[3].name, "out");
  ASSERT_TRUE(cb->callback_parameters[3].Is<BufferParam>());
  const BufferParam* out_buf = cb->callback_parameters[3].As<BufferParam>();
  EXPECT_EQ(out_buf->direction, PointerDir::kOut);
  ASSERT_TRUE(std::holds_alternative<bounds::ElemCount>(out_buf->bounds));
  EXPECT_EQ(std::get<bounds::ElemCount>(out_buf->bounds).size_expr, "len");

  EXPECT_EQ(cb->callback_parameters[4].name, "written");
  ASSERT_TRUE(cb->callback_parameters[4].Is<BufferParam>());
  const BufferParam* written_buf = cb->callback_parameters[4].As<BufferParam>();
  EXPECT_EQ(written_buf->direction, PointerDir::kInOut);
  EXPECT_TRUE(std::holds_alternative<bounds::Singleton>(written_buf->bounds));
}

// Verifies that a `std::function` functor parameter can reference a function
// `typedef` (`std::function<string_consumer_fn>`) and share the same
// `CallbackTypedef` as a function pointer (`string_consumer_fn*`).
TEST_F(IrConvertTest, CallbackTypedefWorksWithStdFunction) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(absl::StrCat(kStdStubs, R"(
    typedef int string_consumer_fn(
        const char* str [[clang::annotate("sandbox", "in_ptr")]]
                        [[clang::annotate("sandbox", "elem_sized_by", "len")]],
        unsigned long len);

    extern "C" void subscribe(std::function<string_consumer_fn> on_message);
  )"),
                                               "subscribe"));
  ASSERT_EQ(func.parameters.size(), 1);
  ASSERT_TRUE(func.parameters[0].Is<CallbackParam>());
  const CallbackParam* cb = func.parameters[0].As<CallbackParam>();
  EXPECT_EQ(cb->functor_template_name, "std::function");
  ASSERT_NE(cb->return_value, nullptr);
  EXPECT_TRUE(cb->return_value->Is<ScalarParam>());
  ASSERT_EQ(cb->callback_parameters.size(), 2);
  EXPECT_EQ(cb->callback_parameters[0].name, "str");
  ASSERT_TRUE(cb->callback_parameters[0].Is<BufferParam>());
  EXPECT_EQ(cb->callback_parameters[0].direction(), PointerDir::kIn);
  EXPECT_EQ(cb->callback_parameters[1].name, "len");
  EXPECT_TRUE(cb->callback_parameters[1].Is<ScalarParam>());
}

TEST_F(IrConvertTest,
       CallbackTypedefReturningPointerWithoutLifetimeIsRejected) {
  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    [[clang::annotate("sandbox", "elem_sized_by", "size")]]
    typedef unsigned char* (*chunk_allocator)(unsigned long size);
    extern "C" void compress(chunk_allocator alloc);
  )",
                         "compress"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("chunk_allocator: callback typedef returns a "
                         "pointer, which requires lifetime_outer_call")));
}

TEST_F(IrConvertTest, CallbackTypedefWithPointerDirectionOnReturnIsRejected) {
  EXPECT_THAT(ConvertSnippetToIR(R"(
    [[clang::annotate("sandbox", "out_ptr")]]
    [[clang::annotate("sandbox", "lifetime_outer_call")]]
    [[clang::annotate("sandbox", "elem_sized_by", "size")]]
    typedef unsigned char* (*chunk_allocator)(unsigned long size);
    extern "C" void compress(chunk_allocator alloc);
  )",
                                 "compress"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("chunk_allocator: a pointer direction "
                                 "annotation is not supported on a callback "
                                 "typedef")));
}

TEST_F(IrConvertTest,
       CallbackTypedefWithSandboxGlobalLifetimeOnReturnIsRejected) {
  EXPECT_THAT(ConvertSnippetToIR(R"(
    [[clang::annotate("sandbox", "lifetime_sandbox_global")]]
    typedef unsigned char* (*chunk_allocator)(unsigned long size);
    extern "C" void compress(chunk_allocator alloc);
  )",
                                 "compress"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("chunk_allocator: lifetime_sandbox_global is "
                                 "not supported on a callback typedef")));
}

TEST_F(IrConvertTest,
       CallbackTypedefWithSizeAnnotationOnNonPointerReturnIsRejected) {
  EXPECT_THAT(ConvertSnippetToIR(R"(
    [[clang::annotate("sandbox", "elem_sized_by", "size")]]
    typedef int (*bad_typedef)(unsigned long size);
    extern "C" void compress(bad_typedef cb);
  )",
                                 "compress"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("bad_typedef: size annotations on a callback "
                                 "typedef are only supported when the "
                                 "callback returns a pointer")));
}

TEST_F(IrConvertTest, CallbackTypedefWithSizeBindingOnReturnIsRejected) {
  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    [[clang::annotate("sandbox", "lifetime_outer_call")]]
    [[clang::annotate("sandbox", "elem_sized_by_binding", "ctx", "$count")]]
    typedef unsigned char* (*chunk_allocator)(
        void* ctx [[clang::annotate("sandbox", "host_opaque_ptr")]]);
    extern "C" void compress(chunk_allocator alloc);
  )",
                         "compress"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("callback typedef chunk_allocator, return value: the "
                         "elem_sized_by_binding annotation describes one "
                         "particular call site")));
}

TEST_F(IrConvertTest, CallbackTypedefWithUnnamedParameterDefaultsName) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    typedef void (*unnamed_param_cb)(unsigned long);
    extern "C" void compress(unnamed_param_cb cb);
  )",
                                               "compress"));
  ASSERT_EQ(func.parameters.size(), 1);
  ASSERT_TRUE(func.parameters[0].Is<CallbackParam>());
  const CallbackParam* cb = func.parameters[0].As<CallbackParam>();
  ASSERT_EQ(cb->callback_parameters.size(), 1);
  EXPECT_EQ(cb->callback_parameters[0].name, "cb_arg0");
}

TEST_F(IrConvertTest, DuplicateAnnotatedCallbackTypedefIsRejected) {
  EXPECT_THAT(ConvertSnippetToIR(R"(
    typedef void (*byte_sink)(
        const unsigned char* buf [[clang::annotate("sandbox", "in_ptr")]],
        unsigned long size);
    typedef void (*byte_sink)(
        const unsigned char* buf [[clang::annotate("sandbox", "in_ptr")]],
        unsigned long size);

    extern "C" void compress(byte_sink sink);
  )",
                                 "compress"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("callback typedef byte_sink is annotated more "
                                 "than once")));
}

TEST_F(IrConvertTest, ASTToFunctionIRConversionWithUninitialized) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    [[clang::annotate("sandbox", "uninitialized")]]
    [[clang::annotate("sandbox", "lifetime_outer_call")]]
    typedef char* (*chunk_allocator)(int len);

    extern "C" [[clang::annotate("sandbox", "uninitialized")]]
    char* process_data(
        int size,
        chunk_allocator get_chunk);
  )",
                                               "process_data"));
  EXPECT_EQ(func.name, "process_data");
  ASSERT_TRUE(func.return_value.has_value());
  EXPECT_TRUE(func.return_value->uninitialized());
  ASSERT_TRUE(func.return_value->Is<BufferParam>());
  EXPECT_TRUE(func.return_value->As<BufferParam>()->uninitialized);
  // No direction is spelled anywhere, but a buffer handed back through a
  // return value travels out of the callee.
  EXPECT_EQ(func.return_value->As<BufferParam>()->direction, PointerDir::kOut);

  ASSERT_EQ(func.parameters.size(), 2);
  EXPECT_FALSE(func.parameters[0].uninitialized());
  EXPECT_TRUE(func.parameters[1].uninitialized());
  ASSERT_TRUE(func.parameters[1].Is<CallbackParam>());
  const CallbackParam* cb = func.parameters[1].As<CallbackParam>();
  EXPECT_TRUE(cb->uninitialized);
  // The callback's return value inherits `uninitialized` from its callback
  // typedef.
  ASSERT_NE(cb->return_value, nullptr);
  ASSERT_TRUE(cb->return_value->Is<BufferParam>());
  EXPECT_EQ(cb->return_value->As<BufferParam>()->direction, PointerDir::kOut);
}

TEST_F(IrConvertTest, ASTToFunctionIRConversionWithStructSync) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations img_ann{.name = "Image"};
  DataMemberAnnotations pixels_ann{
      .name = "pixels",
      .size_type = ElemSizedBy{"size"},
      .ptr_dir = PointerDir::kIn,
  };
  img_ann.member_annotations.push_back(std::move(pixels_ann));
  record_annotations["Image"] = std::move(img_ann);

  SAPI_ASSERT_OK_AND_ASSIGN(
      const Function func,
      ConvertSnippetToIR(R"(
    struct Image {
      char* pixels;
      int size;
    };
    extern "C" void render_image(
        Image* img [[clang::annotate("sandbox", "in_ptr")]]
        [[clang::annotate("sandbox", "struct_sync", "binding_1",
                           "{img->pixels", "in_ptr}", "$")]]);
  )",
                         "render_image", record_annotations));
  ASSERT_EQ(func.parameters.size(), 1);
  const Parameter& img_param = func.parameters[0];
  ASSERT_TRUE(img_param.Is<StructSyncParam>());
  const auto* sync_param = img_param.As<StructSyncParam>();
  ASSERT_EQ(sync_param->members.size(), 1);
  const StructMemberSync& sync = sync_param->members[0];
  EXPECT_EQ(sync.access_path(), "img->pixels");
  EXPECT_EQ(sync.member_name, "pixels");
  EXPECT_EQ(sync.parent_prefix, "img->");
  EXPECT_EQ(sync.direction, PointerDir::kIn);
  ASSERT_TRUE(std::holds_alternative<bounds::ElemCount>(sync.bounds));
  EXPECT_EQ(std::get<bounds::ElemCount>(sync.bounds).size_expr, "img->size");
}

TEST_F(IrConvertTest,
       StructSyncResolvesMultiFieldAndConstantAndNestedSizeExprs) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    using uint32_t = unsigned int;
    struct Limits {
      static constexpr int kExtra = 4;
    };
    struct GifImageDesc {
      int Width;
      int Height;
    };
    struct BaseHeader {
      int base_len;
    };
    struct SavedImage : BaseHeader {
      GifImageDesc ImageDesc;
      struct {
        int anon_len;
      };
      int count;
      unsigned char* RasterBits;
      unsigned char* Palette;
      uint32_t* Words;
    };
    inline void sandbox_annotation_1() {
      struct SavedImage {
        unsigned char* RasterBits [[clang::annotate(
            "sandbox", "elem_sized_by",
            "ImageDesc.Width * ImageDesc.Height")]];
        unsigned char* Palette
            [[clang::annotate("sandbox", "byte_sized_by", "256")]];
        uint32_t* Words [[clang::annotate(
            "sandbox", "byte_sized_by",
            "(count + anon_len + base_len) * sizeof(uint32_t) + Limits::kExtra")]];
      };
    }
    extern "C" void GifApplyTranslation(
        SavedImage* Image [[clang::annotate("sandbox", "inout_ptr")]]
        [[clang::annotate("sandbox", "struct_sync", "binding_1",
                           "{Image->RasterBits", "inout_ptr}",
                           "{Image->Palette", "in_ptr}",
                           "{Image->Words", "in_ptr}", "$")]]);
  )",
                                               "GifApplyTranslation"));
  ASSERT_EQ(func.parameters.size(), 1);
  const auto* sync_param = func.parameters[0].As<StructSyncParam>();
  ASSERT_NE(sync_param, nullptr);
  ASSERT_EQ(sync_param->members.size(), 3);

  ASSERT_TRUE(
      std::holds_alternative<bounds::ElemCount>(sync_param->members[0].bounds));
  EXPECT_EQ(
      std::get<bounds::ElemCount>(sync_param->members[0].bounds).size_expr,
      "Image->ImageDesc.Width * Image->ImageDesc.Height");

  ASSERT_TRUE(
      std::holds_alternative<bounds::ByteCount>(sync_param->members[1].bounds));
  EXPECT_EQ(
      std::get<bounds::ByteCount>(sync_param->members[1].bounds).size_expr,
      "256");

  ASSERT_TRUE(
      std::holds_alternative<bounds::ByteCount>(sync_param->members[2].bounds));
  EXPECT_EQ(
      std::get<bounds::ByteCount>(sync_param->members[2].bounds).size_expr,
      "(Image->count + Image->anon_len + Image->base_len) * sizeof(uint32_t) + "
      "Limits::kExtra");
}

TEST_F(IrConvertTest, ParseRecordAnnotationsRejectsUnknownMemberInSizeExpr) {
  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    struct GifImageDesc {
      int Width;
      int Height;
    };
    struct SavedImage {
      GifImageDesc ImageDesc;
      unsigned char* RasterBits;
    };
    inline void sandbox_annotation_1() {
      struct SavedImage {
        unsigned char* RasterBits [[clang::annotate(
            "sandbox", "elem_sized_by",
            "TypoDesc.Width * ImageDesc.Height")]];
      };
    }
    extern "C" void GifApplyTranslation(
        SavedImage* Image [[clang::annotate("sandbox", "inout_ptr")]]);
  )",
                         "GifApplyTranslation"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("field RasterBits in record SavedImage: size "
                         "expression 'TypoDesc.Width * ImageDesc.Height' "
                         "references unknown member 'TypoDesc'")));
}

TEST_F(IrConvertTest, RejectsNonStringSandboxAnnotationArgument) {
  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    extern "C" void non_string_arg(
        int* buf [[clang::annotate("sandbox", "in_ptr", 1)]]
                 [[clang::annotate("sandbox", "elem_sized_by", "4")]]);
  )",
                         "non_string_arg"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("arg buf: invalid sandbox annotation in_ptr")));
}

TEST_F(IrConvertTest,
       ParseRecordAnnotationsRejectsDuplicateMemberSizeAnnotation) {
  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    struct DupSize {
      char* buf;
      int len;
    };
    inline void sandbox_annotation_1() {
      struct DupSize {
        char* buf [[clang::annotate("sandbox", "byte_sized_by", "len")]]
                  [[clang::annotate("sandbox", "elem_sized_by", "len")]];
        int len;
      };
    }
    extern "C" void use_dup_size(
        DupSize* rec [[clang::annotate("sandbox", "in_ptr")]]);
  )",
                         "use_dup_size"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("Cannot be sized by multiple types: elem_sized_by "
                         "and other")));
}

TEST_F(IrConvertTest,
       StructSyncPrefixesSiblingFieldsInSizedByBindingForStructAndArray) {
  SAPI_ASSERT_OK_AND_ASSIGN(
      const Function func,
      ConvertSnippetToIR(
          R"cc(
            struct SliceHdr {
              int ctx_id;
            };
            struct MatrixSlice {
              int ncid;
              int varid;
              int rows;
              int stride;
              SliceHdr hdr;
              const char* raw_bytes;
              const int* cells;
              const char* sole_key_buf;
            };
            inline void sandbox_annotation_1() {
              struct MatrixSlice {
                const char* raw_bytes
                    [[clang::annotate("sandbox", "sized_by_binding",
                                      "sapi::lwbox::CompositeKey(ncid, varid)",
                                      "rows * $stride")]];
                const int* cells [[clang::annotate(
                    "sandbox", "elem_sized_by_binding",
                    "::sapi::lwbox::CompositeKey(ncid, varid)",
                    "rows * $stride")]];
                const char* sole_key_buf [[clang::annotate(
                    "sandbox", "sized_by_binding",
                    "sapi::lwbox::ContextKey(hdr.ctx_id)", "stride")]];
              };
            }
            extern "C" void ProcessSlices(
                MatrixSlice* single [[clang::annotate("sandbox", "inout_ptr")]],
                const MatrixSlice* table
                [[clang::annotate("sandbox", "in_ptr")]] [[clang::annotate(
                    "sandbox", "null_terminated")]]);
          )cc",
          "ProcessSlices"));
  ASSERT_EQ(func.parameters.size(), 2u);

  const auto* single_sync = func.parameters[0].As<StructSyncParam>();
  ASSERT_NE(single_sync, nullptr);
  ASSERT_EQ(single_sync->members.size(), 3u);

  const auto* single_raw =
      std::get_if<bounds::SizedByBinding>(&single_sync->members[0].bounds);
  ASSERT_NE(single_raw, nullptr);
  EXPECT_FALSE(single_raw->is_elem_sized);
  EXPECT_EQ(single_raw->context_expr,
            "sapi::lwbox::CompositeKey(single->ncid, single->varid)");
  EXPECT_EQ(single_raw->binding_name, "single->rows * $stride");

  const auto* single_cells =
      std::get_if<bounds::SizedByBinding>(&single_sync->members[1].bounds);
  ASSERT_NE(single_cells, nullptr);
  EXPECT_TRUE(single_cells->is_elem_sized);
  EXPECT_EQ(single_cells->context_expr,
            "::sapi::lwbox::CompositeKey(single->ncid, single->varid)");
  EXPECT_EQ(single_cells->binding_name, "single->rows * $stride");

  const auto* single_sole =
      std::get_if<bounds::SizedByBinding>(&single_sync->members[2].bounds);
  ASSERT_NE(single_sole, nullptr);
  EXPECT_EQ(single_sole->context_expr,
            "sapi::lwbox::ContextKey(single->hdr.ctx_id)");
  EXPECT_EQ(single_sole->binding_name, "stride");

  const auto* table_sync = func.parameters[1].As<StructSyncParam>();
  ASSERT_NE(table_sync, nullptr);
  ASSERT_EQ(table_sync->members.size(), 3u);
  const auto* table_raw =
      std::get_if<bounds::SizedByBinding>(&table_sync->members[0].bounds);
  ASSERT_NE(table_raw, nullptr);
  EXPECT_EQ(
      table_raw->context_expr,
      "sapi::lwbox::CompositeKey(table[sapi_i].ncid, table[sapi_i].varid)");
  EXPECT_EQ(table_raw->binding_name, "table[sapi_i].rows * $stride");
}

TEST_F(IrConvertTest,
       ParseRecordAnnotationsRejectsInvalidSizedByBindingMemberExpressions) {
  EXPECT_THAT(ConvertSnippetToIR(
                  R"cc(
                    struct MatrixSlice {
                      int ncid;
                      int* cells;
                    };
                    inline void sandbox_annotation_1() {
                      struct MatrixSlice {
                        int* cells [[clang::annotate(
                            "sandbox", "elem_sized_by_binding",
                            "sapi::lwbox::CompositeKey(ncid, missing_varid)",
                            "$cols")]];
                      };
                    }
                    extern "C" void ProcessSlice(
                        MatrixSlice* s
                        [[clang::annotate("sandbox", "inout_ptr")]]);
                  )cc",
                  "ProcessSlice"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("context expression"),
                             HasSubstr("unknown member 'missing_varid'"))));

  // `ConvertSnippetToIR` appends to the current virtual file, so use a new one.
  set_input_file("invalid_binding_expr.cc");
  EXPECT_THAT(
      ConvertSnippetToIR(
          R"cc(
            struct MatrixSlice {
              int ncid;
              int varid;
              int* cells;
            };
            inline void sandbox_annotation_1() {
              struct MatrixSlice {
                int* cells
                    [[clang::annotate("sandbox", "sized_by_binding",
                                      "sapi::lwbox::CompositeKey(ncid, varid)",
                                      "missing_rows * $cols")]];
              };
            }
            extern "C" void ProcessSlice(
                MatrixSlice* s [[clang::annotate("sandbox", "inout_ptr")]]);
          )cc",
          "ProcessSlice"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               AllOf(HasSubstr("binding expression"),
                     HasSubstr("unknown member 'missing_rows'"))));
}

TEST_F(IrConvertTest,
       ParseRecordAnnotationsRejectsSizedByBindingOnLifetimeMallocMember) {
  EXPECT_THAT(ConvertSnippetToIR(
                  R"cc(
                    struct MatrixSlice {
                      int ncid;
                      int* cells;
                    };
                    inline void sandbox_annotation_1() {
                      struct MatrixSlice {
                        int* cells [[clang::annotate(
                            "sandbox", "elem_sized_by_binding",
                            "sapi::lwbox::ContextKey(ncid)",
                            "$count")]] [[clang::annotate("sandbox",
                                                          "lifetime_malloc")]];
                      };
                    }
                    extern "C" void ProcessSlice(
                        MatrixSlice* s
                        [[clang::annotate("sandbox", "out_ptr")]]);
                  )cc",
                  "ProcessSlice"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("lifetime_malloc on a record member cannot be "
                                 "combined with sized_by_binding")));
}

TEST_F(IrConvertTest,
       ExplicitStructSyncRejectsLifetimeMallocOnSizedByBindingMember) {
  EXPECT_THAT(
      ConvertSnippetToIR(
          R"cc(
            struct MatrixSlice {
              int ncid;
              int* cells;
            };
            inline void sandbox_annotation_1() {
              struct MatrixSlice {
                int* cells [[clang::annotate("sandbox", "elem_sized_by_binding",
                                             "sapi::lwbox::ContextKey(ncid)",
                                             "$count")]];
              };
            }
            extern "C" void ProcessSlice(
                MatrixSlice* s
                [[clang::annotate("sandbox", "out_ptr")]] [[clang::annotate(
                    "sandbox", "struct_sync", "binding_1", "{s->cells",
                    "out_ptr", "lifetime_malloc}", "$")]]);
          )cc",
          "ProcessSlice"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("lifetime_malloc cannot be combined with "
                         "sized_by_binding")));
}

// A `typedef struct { ... } Image;` declares an *anonymous* record, so
// `RecordDecl::getName()` is empty. Such a struct can never have record
// annotations, because ParseRecordAnnotations rejects an empty record name, so
// the lookup simply misses and the members keep their default bounds. This is
// idiomatic C, so it must convert rather than error.
TEST_F(IrConvertTest, StructSyncOnAnonymousTypedefStruct) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations img_ann{.name = "Image"};
  img_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "pixels",
      .size_type = ElemSizedBy{"size"},
      .ptr_dir = PointerDir::kIn,
  });
  record_annotations["Image"] = std::move(img_ann);

  SAPI_ASSERT_OK_AND_ASSIGN(
      const Function func,
      ConvertSnippetToIR(R"(
    typedef struct {
      char* pixels;
      int size;
    } Image;
    extern "C" void render_image(
        Image* img [[clang::annotate("sandbox", "in_ptr")]]
        [[clang::annotate("sandbox", "struct_sync", "binding_1",
                           "{img->pixels", "in_ptr}", "$")]]);
  )",
                         "render_image", record_annotations));
  ASSERT_EQ(func.parameters.size(), 1);
  ASSERT_TRUE(func.parameters[0].Is<StructSyncParam>());
  const auto* sync_param = func.parameters[0].As<StructSyncParam>();
  ASSERT_EQ(sync_param->members.size(), 1);
  const StructMemberSync& sync = sync_param->members[0];
  EXPECT_EQ(sync.member_name, "pixels");
  // The "Image" entry above is keyed by the typedef name, which the anonymous
  // record does not carry, so its member annotations do not apply here.
  EXPECT_TRUE(std::holds_alternative<bounds::Singleton>(sync.bounds));
}

TEST_F(IrConvertTest, ASTToFunctionIRConversionWithStructAndEnum) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    enum Color { RED, GREEN, BLUE };
    struct Point { int x; int y; };
    extern "C" Point transform_point(Point pt, Color color);
  )",
                                               "transform_point"));
  EXPECT_EQ(func.name, "transform_point");
  ASSERT_TRUE(func.return_value.has_value());
  EXPECT_EQ(func.return_value->type.kind, TypeKind::kStruct);
  ASSERT_EQ(func.parameters.size(), 2);
  EXPECT_EQ(func.parameters[0].name, "pt");
  EXPECT_EQ(func.parameters[0].type.kind, TypeKind::kStruct);
  EXPECT_EQ(func.parameters[1].name, "color");
  EXPECT_EQ(func.parameters[1].type.kind, TypeKind::kScalar);
}

TEST_F(IrConvertTest, RejectsPointerReferences) {
  auto result = ConvertSnippetToIR(R"(
    extern "C" void process_ptrs(int*& ptr_ref);
  )",
                                   "process_ptrs");
  EXPECT_THAT(result, StatusIs(absl::StatusCode::kInvalidArgument,
                               HasSubstr("unsupported reference type")));
}

// A struct passed by reference lives in the caller's address space, so it
// needs a copy the generator does not emit today. Only functors are supported
// by reference.
TEST_F(IrConvertTest, RejectsStructReferences) {
  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct Point { int x; int y; };
    extern "C" void take_point(const Point& pt);
  )",
                                 "take_point"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("unsupported reference type")));
}

TEST_F(IrConvertTest, ASTToFunctionIRConversionWithStrings) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(absl::StrCat(kStdStubs, R"(
    extern "C" std::string process_strings(
        std::string val, std::string_view view, const std::string& ref);
  )"),
                                               "process_strings"));
  EXPECT_EQ(func.name, "process_strings");
  ASSERT_TRUE(func.return_value.has_value());
  EXPECT_EQ(func.return_value->type.kind, TypeKind::kString);
  ASSERT_TRUE(func.return_value->Is<CppStringParam>());
  EXPECT_EQ(func.return_value->As<CppStringParam>()->form,
            CppStringParam::Form::kValue);

  ASSERT_EQ(func.parameters.size(), 3);
  EXPECT_EQ(func.parameters[0].name, "val");
  EXPECT_EQ(func.parameters[0].type.kind, TypeKind::kString);
  ASSERT_TRUE(func.parameters[0].Is<CppStringParam>());
  EXPECT_EQ(func.parameters[0].As<CppStringParam>()->form,
            CppStringParam::Form::kValue);

  EXPECT_EQ(func.parameters[1].name, "view");
  EXPECT_EQ(func.parameters[1].type.kind, TypeKind::kString);
  ASSERT_TRUE(func.parameters[1].Is<CppStringParam>());
  EXPECT_EQ(func.parameters[1].As<CppStringParam>()->form,
            CppStringParam::Form::kView);

  EXPECT_EQ(func.parameters[2].name, "ref");
  EXPECT_EQ(func.parameters[2].type.kind, TypeKind::kString);
  ASSERT_TRUE(func.parameters[2].Is<CppStringParam>());
  EXPECT_EQ(func.parameters[2].As<CppStringParam>()->form,
            CppStringParam::Form::kReference);
}

// A mutable `std::string&` shares Form::kReference with the const form; the
// two are told apart only by `is_const`, which is what decides whether the
// value has to be synced back out of the sandbox after the call.
TEST_F(IrConvertTest, ASTToFunctionIRConversionWithMutableStringRef) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(absl::StrCat(kStdStubs, R"(
    extern "C" void fill_string(std::string& out, const std::string& in);
  )"),
                                               "fill_string"));
  ASSERT_EQ(func.parameters.size(), 2);

  EXPECT_EQ(func.parameters[0].name, "out");
  EXPECT_EQ(func.parameters[0].type.kind, TypeKind::kString);
  EXPECT_EQ(func.parameters[0].type.canonical_name, "std::string&");
  EXPECT_FALSE(func.parameters[0].type.is_const);
  ASSERT_TRUE(func.parameters[0].Is<CppStringParam>());
  EXPECT_EQ(func.parameters[0].As<CppStringParam>()->form,
            CppStringParam::Form::kReference);
  EXPECT_FALSE(func.parameters[0].As<CppStringParam>()->is_const);
  EXPECT_EQ(func.parameters[0].direction(), PointerDir::kInOut);

  EXPECT_EQ(func.parameters[1].name, "in");
  EXPECT_EQ(func.parameters[1].type.kind, TypeKind::kString);
  EXPECT_EQ(func.parameters[1].type.canonical_name, "const std::string&");
  EXPECT_TRUE(func.parameters[1].type.is_const);
  ASSERT_TRUE(func.parameters[1].Is<CppStringParam>());
  EXPECT_TRUE(func.parameters[1].As<CppStringParam>()->is_const);
  EXPECT_EQ(func.parameters[1].direction(), PointerDir::kIn);
}

// Clang spells cv-qualifiers into the canonical type name, so `const
// std::string` prints as "const class std::basic_string<char>". Matching that
// name against the unqualified spelling alone would file these parameters
// under TypeKind::kStruct and marshal them as opaque records.
TEST_F(IrConvertTest, ASTToFunctionIRConversionWithConstQualifiedStrings) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(absl::StrCat(kStdStubs, R"(
    extern "C" void take_const_strings(const std::string val,
                                       const std::string_view view);
  )"),
                                               "take_const_strings"));
  ASSERT_EQ(func.parameters.size(), 2);

  EXPECT_EQ(func.parameters[0].name, "val");
  EXPECT_EQ(func.parameters[0].type.kind, TypeKind::kString);
  EXPECT_EQ(func.parameters[0].type.canonical_name, "std::string");
  ASSERT_TRUE(func.parameters[0].Is<CppStringParam>());
  EXPECT_EQ(func.parameters[0].As<CppStringParam>()->form,
            CppStringParam::Form::kValue);
  EXPECT_EQ(func.parameters[0].direction(), PointerDir::kIn);

  EXPECT_EQ(func.parameters[1].name, "view");
  EXPECT_EQ(func.parameters[1].type.kind, TypeKind::kString);
  EXPECT_EQ(func.parameters[1].type.canonical_name, "std::string_view");
  ASSERT_TRUE(func.parameters[1].Is<CppStringParam>());
  EXPECT_EQ(func.parameters[1].As<CppStringParam>()->form,
            CppStringParam::Form::kView);
  EXPECT_EQ(func.parameters[1].direction(), PointerDir::kIn);
}

// A `std::string*` is marshalled through Form::kPointer. The pointee's
// const-ness, not the pointer's, decides whether the string has to be copied
// back out of the sandbox after the call.
TEST_F(IrConvertTest, ASTToFunctionIRConversionWithStringPointers) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(absl::StrCat(kStdStubs, R"(
    extern "C" void copy_string(
        const std::string* in [[clang::annotate("sandbox", "in_ptr")]],
        std::string* out [[clang::annotate("sandbox", "out_ptr")]]);
  )"),
                                               "copy_string"));
  ASSERT_EQ(func.parameters.size(), 2);

  EXPECT_EQ(func.parameters[0].name, "in");
  EXPECT_EQ(func.parameters[0].type.kind, TypeKind::kPointer);
  EXPECT_TRUE(func.parameters[0].type.is_pointee_string());
  ASSERT_TRUE(func.parameters[0].Is<CppStringParam>());
  EXPECT_EQ(func.parameters[0].As<CppStringParam>()->form,
            CppStringParam::Form::kPointer);
  EXPECT_TRUE(func.parameters[0].As<CppStringParam>()->is_const);
  EXPECT_EQ(func.parameters[0].direction(), PointerDir::kIn);

  EXPECT_EQ(func.parameters[1].name, "out");
  EXPECT_EQ(func.parameters[1].type.kind, TypeKind::kPointer);
  EXPECT_TRUE(func.parameters[1].type.is_pointee_string());
  ASSERT_TRUE(func.parameters[1].Is<CppStringParam>());
  EXPECT_EQ(func.parameters[1].As<CppStringParam>()->form,
            CppStringParam::Form::kPointer);
  EXPECT_FALSE(func.parameters[1].As<CppStringParam>()->is_const);
  EXPECT_EQ(func.parameters[1].direction(), PointerDir::kOut);
}

// `is_const` on a string pointer is the *pointee's* const-ness: `const
// std::string*` is const, `std::string* const` is not. Top-level const on a
// parameter says nothing about whether the string may be written back, and is
// not even part of the function's type. Forms that do not carry an explicit
// direction fall back to kInOut only when the callee could write through them.
TEST_F(IrConvertTest, ASTToFunctionIRConversionWithStringConstPlacement) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(absl::StrCat(kStdStubs, R"(
    extern "C" void take_strings(
        const std::string* ptr_to_const
            [[clang::annotate("sandbox", "in_ptr")]],
        std::string* const const_ptr [[clang::annotate("sandbox", "in_ptr")]],
        std::string& ref,
        const std::string& const_ref);
  )"),
                                               "take_strings"));
  ASSERT_EQ(func.parameters.size(), 4);

  // Pointer to const: the string cannot be written back.
  ASSERT_TRUE(func.parameters[0].Is<CppStringParam>());
  EXPECT_TRUE(func.parameters[0].As<CppStringParam>()->is_const);

  // Const pointer to mutable string: writable through, so not const.
  ASSERT_TRUE(func.parameters[1].Is<CppStringParam>());
  EXPECT_FALSE(func.parameters[1].As<CppStringParam>()->is_const);

  // A mutable reference defaults to kInOut.
  ASSERT_TRUE(func.parameters[2].Is<CppStringParam>());
  EXPECT_EQ(func.parameters[2].As<CppStringParam>()->form,
            CppStringParam::Form::kReference);
  EXPECT_FALSE(func.parameters[2].As<CppStringParam>()->is_const);
  EXPECT_EQ(func.parameters[2].direction(), PointerDir::kInOut);

  // A const reference defaults to kIn.
  ASSERT_TRUE(func.parameters[3].Is<CppStringParam>());
  EXPECT_TRUE(func.parameters[3].As<CppStringParam>()->is_const);
  EXPECT_EQ(func.parameters[3].direction(), PointerDir::kIn);
}

// Writing back through a pointer-to-const is a contradiction. Accepting it
// would emit glue that copies out into a const std::string.
TEST_F(IrConvertTest, RejectsConstStringWithOutDirection) {
  EXPECT_THAT(
      ConvertSnippetToIR(absl::StrCat(kStdStubs, R"(
    extern "C" void write_const_string(
        const std::string* out [[clang::annotate("sandbox", "out_ptr")]]);
  )"),
                         "write_const_string"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("a const C++ string cannot be an output parameter")));
}

TEST_F(IrConvertTest,
       ASTToFunctionIRConversionWithBufferBoundsVariantsAndUnnamedParams) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    extern "C" void various_bounds(
        int,
        const char* cstr [[clang::annotate("sandbox", "in_ptr")]]
        [[clang::annotate("sandbox", "null_terminated")]],
        void* raw [[clang::annotate("sandbox", "in_ptr")]]
        [[clang::annotate("sandbox", "byte_sized_by", "128")]],
        char* out_data [[clang::annotate("sandbox", "out_ptr")]]
        [[clang::annotate("sandbox", "elem_sized_by_outparam", "*written_len",
                           "1024")]],
        int* out_bytes_data [[clang::annotate("sandbox", "out_ptr")]]
        [[clang::annotate("sandbox", "byte_sized_by_outparam", "*written_bytes",
                           "2048")]],
        void* bound_data [[clang::annotate("sandbox", "in_ptr")]]
        [[clang::annotate("sandbox", "sized_by_binding", "ctx",
                          "len_binding")]]);
  )",
                                               "various_bounds"));
  EXPECT_EQ(func.name, "various_bounds");
  EXPECT_FALSE(func.return_value.has_value());
  ASSERT_EQ(func.parameters.size(), 6);
  // Unnamed param 0 -> sapi_arg0
  EXPECT_EQ(func.parameters[0].name, "sapi_arg0");
  EXPECT_EQ(func.parameters[0].type.kind, TypeKind::kScalar);
  ASSERT_TRUE(func.parameters[0].Is<ScalarParam>());

  // Null terminated C-string
  EXPECT_EQ(func.parameters[1].name, "cstr");
  ASSERT_TRUE(func.parameters[1].Is<BufferParam>());
  EXPECT_TRUE(std::holds_alternative<bounds::NullTerminated>(
      func.parameters[1].As<BufferParam>()->bounds));
  EXPECT_EQ(func.parameters[1].direction(), PointerDir::kIn);

  // Byte sized buffer
  EXPECT_EQ(func.parameters[2].name, "raw");
  ASSERT_TRUE(func.parameters[2].Is<BufferParam>());
  const auto* raw_buf = func.parameters[2].As<BufferParam>();
  ASSERT_TRUE(std::holds_alternative<bounds::ByteCount>(raw_buf->bounds));
  EXPECT_EQ(std::get<bounds::ByteCount>(raw_buf->bounds).size_expr, "128");

  // Element sized by outparam
  EXPECT_EQ(func.parameters[3].name, "out_data");
  ASSERT_TRUE(func.parameters[3].Is<BufferParam>());
  const auto* out_buf = func.parameters[3].As<BufferParam>();
  ASSERT_TRUE(
      std::holds_alternative<bounds::ElemSizedByOutparam>(out_buf->bounds));
  const auto& out_bounds =
      std::get<bounds::ElemSizedByOutparam>(out_buf->bounds);
  EXPECT_EQ(out_bounds.outparam_name, "written_len");
  EXPECT_EQ(out_bounds.capacity_expr, "1024");

  // Byte sized by outparam on a typed pointer (int*)
  EXPECT_EQ(func.parameters[4].name, "out_bytes_data");
  ASSERT_TRUE(func.parameters[4].Is<BufferParam>());
  const auto* out_bytes_buf = func.parameters[4].As<BufferParam>();
  ASSERT_TRUE(std::holds_alternative<bounds::ByteSizedByOutparam>(
      out_bytes_buf->bounds));
  const auto& out_bytes_bounds =
      std::get<bounds::ByteSizedByOutparam>(out_bytes_buf->bounds);
  EXPECT_EQ(out_bytes_bounds.outparam_name, "written_bytes");
  EXPECT_EQ(out_bytes_bounds.capacity_expr, "2048");

  // Sized by binding
  EXPECT_EQ(func.parameters[5].name, "bound_data");
  ASSERT_TRUE(func.parameters[5].Is<BufferParam>());
  const auto* bound_buf = func.parameters[5].As<BufferParam>();
  ASSERT_TRUE(
      std::holds_alternative<bounds::SizedByBinding>(bound_buf->bounds));
  const auto& bound_bounds =
      std::get<bounds::SizedByBinding>(bound_buf->bounds);
  EXPECT_EQ(bound_bounds.context_expr, "ctx");
  EXPECT_EQ(bound_bounds.binding_name, "len_binding");
}

// `clear_bindings` is stored on ContextBoundAnnotations, which only
// BufferParam carries. Null-terminated strings must therefore also be
// represented as buffers so the annotation is not silently dropped.
TEST_F(IrConvertTest, ASTToFunctionIRConversionWithClearBindingsCString) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    extern "C" void reset_with_str(
        const char* str [[clang::annotate("sandbox", "in_ptr")]]
                        [[clang::annotate("sandbox", "null_terminated")]]
                        [[clang::annotate("sandbox", "clear_bindings")]]);
  )",
                                               "reset_with_str"));
  ASSERT_EQ(func.parameters.size(), 1);
  EXPECT_EQ(func.parameters[0].name, "str");
  ASSERT_TRUE(func.parameters[0].Is<BufferParam>());
  const auto* buf = func.parameters[0].As<BufferParam>();
  EXPECT_TRUE(std::holds_alternative<bounds::NullTerminated>(buf->bounds));
  EXPECT_TRUE(buf->context_bound.clear_bindings);
}

TEST_F(IrConvertTest, ASTToFunctionIRConversionWithMultiLevelPointers) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    typedef unsigned char JSAMPLE;
    typedef JSAMPLE* JSAMPROW;
    typedef JSAMPROW* JSAMPARRAY;

    extern "C" void process_multi_ptrs(
        int** double_ptr,
        const char* const* argv,
        JSAMPARRAY samples,
        void** opaque_handle_ptr,
        char*** triple_ptr);
  )",
                                               "process_multi_ptrs"));
  EXPECT_EQ(func.name, "process_multi_ptrs");
  ASSERT_EQ(func.parameters.size(), 5);

  // Param 0: int** (depth 2)
  const auto& p0 = func.parameters[0].type;
  EXPECT_EQ(p0.kind, TypeKind::kPointer);
  EXPECT_TRUE(p0.is_pointer());
  EXPECT_EQ(p0.indirection_depth(), 2);
  EXPECT_TRUE(p0.is_pointee_pointer());
  ASSERT_NE(p0.pointee, nullptr);
  EXPECT_EQ(p0.pointee_type_name(), "int *");
  EXPECT_EQ(p0.pointee->indirection_depth(), 1);
  ASSERT_NE(p0.base_type(), nullptr);
  EXPECT_EQ(p0.base_type()->canonical_name, "int");
  EXPECT_EQ(p0.base_type()->kind, TypeKind::kScalar);

  // Param 1: const char* const* (depth 2, const qualifiers)
  const auto& p1 = func.parameters[1].type;
  EXPECT_EQ(p1.indirection_depth(), 2);
  EXPECT_TRUE(p1.is_pointee_pointer());
  ASSERT_NE(p1.pointee, nullptr);
  EXPECT_TRUE(p1.pointee->is_const);
  ASSERT_NE(p1.base_type(), nullptr);
  EXPECT_EQ(p1.base_type()->canonical_name, "const char");

  // Param 2: JSAMPARRAY / unsigned char** (depth 2)
  const auto& p2 = func.parameters[2].type;
  EXPECT_EQ(p2.indirection_depth(), 2);
  EXPECT_TRUE(p2.is_pointee_pointer());
  ASSERT_NE(p2.base_type(), nullptr);
  EXPECT_EQ(p2.base_type()->canonical_name, "unsigned char");
  EXPECT_EQ(p2.base_type()->kind, TypeKind::kScalar);

  // Param 3: void** (depth 2, base is void)
  const auto& p3 = func.parameters[3].type;
  EXPECT_EQ(p3.indirection_depth(), 2);
  EXPECT_TRUE(p3.is_pointee_pointer());
  ASSERT_NE(p3.pointee, nullptr);
  EXPECT_TRUE(p3.pointee->is_pointee_void());
  ASSERT_NE(p3.base_type(), nullptr);
  EXPECT_EQ(p3.base_type()->kind, TypeKind::kVoid);

  // Param 4: char*** (depth 3)
  const auto& p4 = func.parameters[4].type;
  EXPECT_EQ(p4.indirection_depth(), 3);
  EXPECT_TRUE(p4.is_pointee_pointer());
  ASSERT_NE(p4.pointee, nullptr);
  EXPECT_EQ(p4.pointee->indirection_depth(), 2);
  ASSERT_NE(p4.base_type(), nullptr);
  EXPECT_EQ(p4.base_type()->canonical_name, "char");
}

TEST_F(IrConvertTest, RejectsUnsupportedReferenceType) {
  auto result = ConvertSnippetToIR(R"(
    extern "C" void take_ref(int& r);
  )",
                                   "take_ref");
  EXPECT_THAT(result, StatusIs(absl::StatusCode::kInvalidArgument,
                               HasSubstr("unsupported reference type")));
}

TEST_F(IrConvertTest, RejectsMissingPointerAnnotation) {
  auto result = ConvertSnippetToIR(R"(
    extern "C" void raw_ptr(int* p);
  )",
                                   "raw_ptr");
  EXPECT_THAT(result, StatusIs(absl::StatusCode::kInvalidArgument,
                               HasSubstr("missing sandbox annotation")));
}

TEST(IrTypeInfoTest, IndirectionDepthAndBaseTypeQueries) {
  // Scalar (depth 0)
  TypeInfo scalar_type{.kind = TypeKind::kScalar, .canonical_name = "int"};
  EXPECT_EQ(scalar_type.indirection_depth(), 0);
  EXPECT_EQ(scalar_type.base_type()->canonical_name, "int");
  EXPECT_FALSE(scalar_type.is_pointee_pointer());
  EXPECT_FALSE(scalar_type.is_pointee_void());

  // Single pointer (depth 1)
  TypeInfo ptr1{.kind = TypeKind::kPointer,
                .canonical_name = "int*",
                .pointee = std::make_shared<TypeInfo>(scalar_type)};
  EXPECT_EQ(ptr1.indirection_depth(), 1);
  EXPECT_EQ(ptr1.pointee_type_name(), "int");
  EXPECT_EQ(ptr1.base_type()->canonical_name, "int");
  EXPECT_FALSE(ptr1.is_pointee_pointer());

  // Double pointer (depth 2)
  TypeInfo ptr2{.kind = TypeKind::kPointer,
                .canonical_name = "int**",
                .pointee = std::make_shared<TypeInfo>(ptr1)};
  EXPECT_EQ(ptr2.indirection_depth(), 2);
  EXPECT_EQ(ptr2.pointee_type_name(), "int*");
  EXPECT_EQ(ptr2.base_type()->canonical_name, "int");
  EXPECT_TRUE(ptr2.is_pointee_pointer());

  // Void pointer (depth 1 to void)
  TypeInfo void_type{.kind = TypeKind::kVoid, .canonical_name = "void"};
  TypeInfo void_ptr{.kind = TypeKind::kPointer,
                    .canonical_name = "void*",
                    .pointee = std::make_shared<TypeInfo>(void_type)};
  EXPECT_EQ(void_ptr.indirection_depth(), 1);
  EXPECT_EQ(void_ptr.pointee_type_name(), "void");
  EXPECT_TRUE(void_ptr.is_pointee_void());
  EXPECT_EQ(void_ptr.base_type()->kind, TypeKind::kVoid);

  // String pointer (depth 1 to string)
  TypeInfo string_type{.kind = TypeKind::kString,
                       .canonical_name = "std::string"};
  TypeInfo str_ptr{.kind = TypeKind::kPointer,
                   .canonical_name = "std::string*",
                   .pointee = std::make_shared<TypeInfo>(string_type)};
  EXPECT_EQ(str_ptr.indirection_depth(), 1);
  EXPECT_EQ(str_ptr.pointee_type_name(), "std::string");
  EXPECT_TRUE(str_ptr.is_pointee_string());
  EXPECT_FALSE(str_ptr.is_pointee_arithmetic());
}

TEST(IrTypeInfoTest, ValueTypeNameStripsTopLevelConstOnly) {
  TypeInfo plain_int{.kind = TypeKind::kScalar, .canonical_name = "int"};
  EXPECT_EQ(plain_int.value_type_name(), "int");

  TypeInfo const_int{
      .kind = TypeKind::kScalar,
      .canonical_name = "const int",
      .is_const = true,
  };
  EXPECT_EQ(const_int.value_type_name(), "int");

  TypeInfo const_struct{
      .kind = TypeKind::kStruct,
      .canonical_name = "const struct Foo",
      .is_const = true,
  };
  EXPECT_EQ(const_struct.value_type_name(), "struct Foo");

  TypeInfo const_char{
      .kind = TypeKind::kScalar,
      .canonical_name = "const char",
      .is_const = true,
  };
  TypeInfo ptr_to_const{
      .kind = TypeKind::kPointer,
      .canonical_name = "const char *",
      .is_const = false,
      .pointee = std::make_shared<TypeInfo>(const_char),
  };
  EXPECT_EQ(ptr_to_const.value_type_name(), "const char *");

  TypeInfo const_ptr_to_const{
      .kind = TypeKind::kPointer,
      .canonical_name = "const char *const",
      .is_const = true,
      .pointee = std::make_shared<TypeInfo>(const_char),
  };
  EXPECT_EQ(const_ptr_to_const.value_type_name(), "const char *");

  TypeInfo const_ptr_to_mut{
      .kind = TypeKind::kPointer,
      .canonical_name = "int *const",
      .is_const = true,
      .pointee = std::make_shared<TypeInfo>(plain_int),
  };
  EXPECT_EQ(const_ptr_to_mut.value_type_name(), "int *");
}

// Callback parameters annotated with alias_ptr are linked to the enclosing
// function's host opaque parameters as part of ValidateAndLinkLibraryIR. Each
// distinct outer parameter gets its own handle, and two callback parameters
// aliasing the same outer parameter share one. Mirrors `with_host_opaque` in
// the replaced_library_callbacks test library.
TEST_F(IrConvertTest, ValidateAndLinkLibraryIRLinksAliasPtrToHostOpaque) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    extern "C" int with_host_opaque(
        int (*combiner)(
            void* closure1 [[clang::annotate("sandbox", "host_opaque_ptr")]]
                [[clang::annotate("sandbox", "alias_ptr", "outer1")]],
            int val,
            void* closure2 [[clang::annotate("sandbox", "host_opaque_ptr")]]
                [[clang::annotate("sandbox", "alias_ptr", "outer2")]],
            void* closure3 [[clang::annotate("sandbox", "host_opaque_ptr")]]
                [[clang::annotate("sandbox", "alias_ptr", "outer1")]]),
        void* outer1 [[clang::annotate("sandbox", "host_opaque_ptr")]],
        void* outer2 [[clang::annotate("sandbox", "host_opaque_ptr")]]);
  )",
                                               "with_host_opaque"));

  Library lib{.name = "MyLib", .functions = {func}};
  ASSERT_THAT(ValidateAndLinkLibraryIR(lib), IsOk());

  Function& linked = lib.functions[0];
  const auto* outer1 = linked.FindParameter("outer1")->As<OpaquePointerParam>();
  const auto* outer2 = linked.FindParameter("outer2")->As<OpaquePointerParam>();
  const auto* cb = linked.FindParameter("combiner")->As<CallbackParam>();
  ASSERT_NE(outer1, nullptr);
  ASSERT_NE(outer2, nullptr);
  ASSERT_NE(cb, nullptr);

  EXPECT_EQ(outer1->host_opaque_handle, 1);
  EXPECT_EQ(outer2->host_opaque_handle, 2);
  ASSERT_EQ(cb->callback_parameters.size(), 4);
  EXPECT_EQ(
      cb->callback_parameters[0].As<OpaquePointerParam>()->host_opaque_handle,
      1);
  EXPECT_EQ(
      cb->callback_parameters[2].As<OpaquePointerParam>()->host_opaque_handle,
      2);
  // closure3 aliases outer1, so it reuses the handle already assigned to it.
  EXPECT_EQ(
      cb->callback_parameters[3].As<OpaquePointerParam>()->host_opaque_handle,
      1);
}

TEST_F(IrConvertTest, ValidateAndLinkLibraryIRAliasPtrMissingOuterParamError) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    extern "C" void with_err(
        void (*cb)(
            void* closure [[clang::annotate("sandbox", "host_opaque_ptr")]]
                [[clang::annotate("sandbox", "alias_ptr", "missing")]]));
  )",
                                               "with_err"));

  Library lib{.name = "MyLib", .functions = {func}};
  EXPECT_THAT(ValidateAndLinkLibraryIR(lib),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("references non-existent parameter missing")));
}

// Only a by-value std::string return can own the bytes copied out of the
// sandbox; the other forms would have to refer to a temporary.
TEST_F(IrConvertTest, RejectsIndirectStringReturn) {
  EXPECT_THAT(ConvertSnippetToIR(absl::StrCat(kStdStubs, R"(
    extern "C" const std::string& borrow_string();
  )"),
                                 "borrow_string"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("returns a C++ string indirectly")));
}

// Retaining a buffer records its size so later calls can size it from the
// binding. A null-terminated string has no size to record.
TEST_F(IrConvertTest, RejectsRetainedNullTerminated) {
  EXPECT_THAT(ConvertSnippetToIR(R"(
    extern "C" void retain_str(
        const char* str [[clang::annotate("sandbox", "in_ptr")]]
                        [[clang::annotate("sandbox", "null_terminated")]]
                        [[clang::annotate("sandbox", "retain_and_bind",
                                          "ctx", "str_id")]]);
  )",
                                 "retain_str"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("cannot combine retain_and_bind with "
                                 "null_terminated")));
}

// alias_ptr names the outer parameter whose handle an opaque callback
// parameter reuses. On a regular parameter there is no outer scope to name,
// so the combination is rejected rather than silently ignored.
TEST_F(IrConvertTest, RejectsAliasPtrOnNonCallbackOpaqueParam) {
  EXPECT_THAT(ConvertSnippetToIR(R"(
    extern "C" void with_bad_alias(
        void* owner [[clang::annotate("sandbox", "host_opaque_ptr")]],
        void* handle [[clang::annotate("sandbox", "sandbox_opaque_ptr")]]
                     [[clang::annotate("sandbox", "alias_ptr", "owner")]]);
  )",
                                 "with_bad_alias"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("is opaque and should not have a lifetime")));
}

// A callback handed back out of the sandbox has no `ParmVarDecl` anywhere to
// read its parameter names and annotations from, which is the gap a callback
// typedef fills.
TEST_F(IrConvertTest, RejectsReturnedCallbackWithoutCallbackTypedef) {
  EXPECT_THAT(ConvertSnippetToIR(R"(
    extern "C" void (*get_handler())(int);
  )",
                                 "get_handler"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("hands back a callback, so its return type "
                                 "must be a callback typedef")));
}

TEST_F(IrConvertTest, ConvertsReturnedCallbackNamingACallbackTypedef) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    typedef void (*handler_cb)(int value);
    extern "C" handler_cb get_handler();
  )",
                                               "get_handler"));
  ASSERT_TRUE(func.return_value.has_value());
  const auto* returned =
      std::get_if<SandboxeeCallbackParam>(&func.return_value->payload);
  ASSERT_NE(returned, nullptr);
  EXPECT_EQ(returned->typedef_name, "handler_cb");
}

TEST_F(IrConvertTest,
       ConvertsRedeclaredReturnedCallbackAfterRawFunctionPointerDeclaration) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    extern "C" void (*get_handler(int which))(int);
    typedef void (*handler_cb)(int value);
    extern "C" handler_cb get_handler(int which);
  )",
                                               "get_handler"));
  ASSERT_TRUE(func.return_value.has_value());
  const auto* returned =
      std::get_if<SandboxeeCallbackParam>(&func.return_value->payload);
  ASSERT_NE(returned, nullptr);
  EXPECT_EQ(returned->typedef_name, "handler_cb");
}

// Only a callback typedef that can be called in the reverse direction has an
// invoker for a host thunk to route through. Saying so at the use site is what
// keeps the alternative from being a link error against a thunk pool that was
// never emitted.
TEST_F(IrConvertTest, RejectsReturnedCallbackWhoseTypedefHasNoReverse) {
  EXPECT_THAT(ConvertSnippetToIR(
                  R"(
    [[clang::annotate("sandbox", "lifetime_outer_call")]]
    [[clang::annotate("sandbox", "elem_sized_by", "n")]]
    typedef char* (*alloc_cb)(int n);
    extern "C" alloc_cb get_allocator();
  )",
                  "get_allocator"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("hands back a callback, but callback typedef "
                                 "alloc_cb hands back 'char *'")));
}

// A callback typedef describes one callback, not a callback that itself hands
// back another callback.
TEST_F(IrConvertTest, RejectsCallbackThatReturnsACallback) {
  EXPECT_THAT(
      ConvertSnippetToIR(
          R"(
    typedef void (*inner_cb)(int);
    typedef inner_cb (*outer_cb)(int value);
    extern "C" void take_handler(outer_cb cb);
  )",
          "take_handler"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("a callback that hands back another callback is not "
                         "supported")));
}

// A functor is an object with captured state that only means anything in the
// address space that built it, so no thunk can stand in for it.
TEST_F(IrConvertTest, RejectsReturnedFunctor) {
  EXPECT_THAT(ConvertSnippetToIR(absl::StrCat(kStdStubs, R"(
    std::function<void(int)> get_handler();
  )"),
                                 "get_handler"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("hands back C++ functor 'std::function'")));
}

// In C++ an empty parameter list is a prototype, so a prototype-less function
// pointer can only be spelled in C.
class IrConvertCTest : public IrConvertTest {
 protected:
  void SetUp() override { set_input_file("input.c"); }

  std::vector<std::string> GetCommandLineFlagsForTesting(
      absl::string_view input_file) override {
    return {"tool", "-fsyntax-only", "--std=c99",
            "-I.",  "-Wno-error",    std::string(input_file)};
  }
};

TEST_F(IrConvertCTest, RejectsPrototypelessCallback) {
  EXPECT_THAT(ConvertSnippetToIR(R"(
    void with_cb(void (*cb)());
  )",
                                 "with_cb"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("callback cb does not have a function proto "
                                 "type loc")));
}

// A library exercising sibling sizing, a context binding and callback return
// aliasing together links cleanly.
TEST_F(IrConvertTest, ValidateAndLinkLibraryIRValid) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    [[clang::annotate("sandbox", "lifetime_outer_call")]]
    [[clang::annotate("sandbox", "elem_sized_by", "size")]]
    typedef unsigned char* (*chunk_allocator)(unsigned long size);

    extern "C" {
    [[clang::annotate("sandbox", "alias_callback_return", "cb")]]
    unsigned char* process_data(
        const unsigned char* data [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "elem_sized_by", "size")]],
        unsigned long size,
        chunk_allocator cb,
        void* bound_void [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "sized_by_binding", "ctx",
                              "len_binding")]]);
    }
  )",
                                               "process_data"));

  Library lib{.name = "MyLib", .functions = {func}};
  ASSERT_THAT(ValidateAndLinkLibraryIR(lib), IsOk());

  const auto* cb = lib.functions[0].FindParameter("cb")->As<CallbackParam>();
  ASSERT_NE(cb, nullptr);
  EXPECT_TRUE(cb->is_callback_return_aliased);
}

TEST_F(IrConvertTest, ValidateAndLinkLibraryIRMissingSiblingError) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    extern "C" void bad_sibling(
        char* data [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "elem_sized_by", "missing_len")]]);
  )",
                                               "bad_sibling"));

  Library lib{.name = "MyLib", .functions = {func}};
  EXPECT_THAT(ValidateAndLinkLibraryIR(lib),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("references non-existent sibling parameter")));
}

// A buffer may be sized by an outparam, but only by one the callee actually
// writes to.
TEST_F(IrConvertTest, ValidateAndLinkLibraryIRBadOutparamSizingError) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    extern "C" void bad_outparam(
        char* dst [[clang::annotate("sandbox", "out_ptr")]]
            [[clang::annotate("sandbox", "elem_sized_by_outparam", "*in_only",
                              "1024")]],
        int* in_only [[clang::annotate("sandbox", "in_ptr")]]);
  )",
                                               "bad_outparam"));

  Library lib{.name = "MyLib", .functions = {func}};
  EXPECT_THAT(ValidateAndLinkLibraryIR(lib),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("which is not an output pointer")));
}

TEST_F(IrConvertTest, ValidateAndLinkLibraryIRReturnValueMissingSiblingError) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    extern "C" [[clang::annotate("sandbox", "out_ptr")]]
    [[clang::annotate("sandbox", "elem_sized_by", "missing_len")]]
    char* get_data();
  )",
                                               "get_data"));

  Library lib{.name = "MyLib", .functions = {func}};
  EXPECT_THAT(
      ValidateAndLinkLibraryIR(lib),
      StatusIs(
          absl::StatusCode::kInvalidArgument,
          HasSubstr("return value references non-existent sibling parameter")));
}

TEST_F(IrConvertTest, ValidateAndLinkLibraryIRCallbackAliasNonCallbackError) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    extern "C" {
    [[clang::annotate("sandbox", "alias_callback_return", "num")]]
    char* bad_alias_target(int num);
    }
  )",
                                               "bad_alias_target"));

  Library lib{.name = "MyLib", .functions = {func}};
  EXPECT_THAT(
      ValidateAndLinkLibraryIR(lib),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("references non-existent or non-callback parameter")));
}

TEST_F(IrConvertTest, ValidateAndLinkLibraryIRReturnAliasHostPtrError) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    extern "C" {
    [[clang::annotate("sandbox", "alias_ptr", "num")]]
    char* bad_alias_host_target(int num);
    }
  )",
                                               "bad_alias_host_target"));

  Library lib{.name = "MyLib", .functions = {func}};
  EXPECT_THAT(
      ValidateAndLinkLibraryIR(lib),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("references non-existent or non-pointer parameter")));
}

TEST_F(IrConvertTest, ValidateAndLinkLibraryIRMissingOutparamSizeError) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    extern "C" void missing_outparam(
        char* dst [[clang::annotate("sandbox", "out_ptr")]]
            [[clang::annotate("sandbox", "elem_sized_by_outparam",
                              "*nonexistent_len", "1024")]]);
  )",
                                               "missing_outparam"));

  Library lib{.name = "MyLib", .functions = {func}};
  EXPECT_THAT(
      ValidateAndLinkLibraryIR(lib),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("references non-existent outparam nonexistent_len")));
}

TEST_F(IrConvertTest, ValidateAndLinkLibraryIREmptyOutparamCapacityError) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    extern "C" void empty_cap(
        char* dst [[clang::annotate("sandbox", "out_ptr")]]
            [[clang::annotate("sandbox", "elem_sized_by_outparam", "*len", "")]],
        unsigned long* len [[clang::annotate("sandbox", "out_ptr")]]);
  )",
                                               "empty_cap"));

  Library lib{.name = "MyLib", .functions = {func}};
  EXPECT_THAT(ValidateAndLinkLibraryIR(lib),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("requires a non-empty capacity expression")));
}

// A callback parameter sized by one of the callback's own parameters is
// valid: sibling references resolve within the callback's scope.
TEST_F(IrConvertTest,
       ValidateAndLinkLibraryIRCallbackSiblingResolvesInCallbackScope) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    extern "C" void with_callback(
        void (*cb)(const char* data [[clang::annotate("sandbox", "in_ptr")]]
                       [[clang::annotate("sandbox", "elem_sized_by", "len")]],
                   unsigned long len));
  )",
                                               "with_callback"));

  Library lib{.name = "MyLib", .functions = {func}};
  EXPECT_THAT(ValidateAndLinkLibraryIR(lib), IsOk());
}

// Bounds inside a callback are validated (previously skipped entirely).
TEST_F(IrConvertTest, ValidateAndLinkLibraryIRCallbackMissingSiblingError) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    extern "C" void with_callback(
        void (*cb)(const char* data [[clang::annotate("sandbox", "in_ptr")]]
                       [[clang::annotate("sandbox", "elem_sized_by",
                                         "nope")]]));
  )",
                                               "with_callback"));

  Library lib{.name = "MyLib", .functions = {func}};
  EXPECT_THAT(
      ValidateAndLinkLibraryIR(lib),
      StatusIs(absl::StatusCode::kInvalidArgument,
               AllOf(HasSubstr("callback cb"),
                     HasSubstr("references non-existent sibling parameter"))));
}

// A callback only sees the arguments it is passed, so one of its buffers
// cannot be sized by a parameter of the function that takes the callback, even
// though the generated trampoline is a lambda that captures that parameter and
// would therefore have the name in scope.
TEST_F(IrConvertTest,
       ValidateAndLinkLibraryIRCallbackSiblingDoesNotResolveInOuterScope) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    extern "C" void with_callback(
        unsigned long outer_len,
        void (*cb)(const char* data [[clang::annotate("sandbox", "in_ptr")]]
                       [[clang::annotate("sandbox", "elem_sized_by",
                                         "outer_len")]]));
  )",
                                               "with_callback"));

  Library lib{.name = "MyLib", .functions = {func}};
  EXPECT_THAT(ValidateAndLinkLibraryIR(lib),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("references non-existent sibling parameter "
                                 "outer_len")));
}

TEST_F(IrConvertTest,
       CopyFromAndBindOutPtrSupportsTriviallyCopyableStructReturn) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    struct Ctx;
    struct Palette {
      unsigned char r;
      unsigned char g;
      unsigned char b;
    };
    extern "C" [[clang::annotate("sandbox", "copy_from_and_bind_out_ptr",
                                 "ctx", "b1")]]
    [[clang::annotate("sandbox", "elem_sized_by", "256")]]
    const Palette* get_palette(
        Ctx* ctx [[clang::annotate("sandbox", "sandbox_opaque_ptr")]]);
  )",
                                               "get_palette"));
  ASSERT_TRUE(func.return_value.has_value());
  ASSERT_TRUE(func.return_value->Is<BufferParam>());
  const auto* ret_buf = func.return_value->As<BufferParam>();
  EXPECT_TRUE(ret_buf->context_bound.copy_from_and_bind.has_value());
}

TEST_F(
    IrConvertTest,
    CopyFromAndBindOutPtrRejectsNonTriviallyCopyableStructReturnAndOutparam) {
  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    struct Ctx;
    struct WithPtr {
      int* ptr;
    };
    extern "C" [[clang::annotate("sandbox", "copy_from_and_bind_out_ptr",
                                 "ctx", "b1")]]
    [[clang::annotate("sandbox", "elem_sized_by", "1")]]
    const WithPtr* get_with_ptr(
        Ctx* ctx [[clang::annotate("sandbox", "sandbox_opaque_ptr")]]);
  )",
                         "get_with_ptr"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("return pointer sapi_ret_arg has unsupported pointee "
                         "type")));

  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    extern "C" void get_with_ptr_outparam(
        Ctx* ctx [[clang::annotate("sandbox", "sandbox_opaque_ptr")]],
        WithPtr** out [[clang::annotate("sandbox",
                                        "copy_from_and_bind_out_ptr",
                                        "ctx", "b1")]]
            [[clang::annotate("sandbox", "elem_sized_by", "1")]]);
  )",
                         "get_with_ptr_outparam"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("pointer argument out has unsupported pointee type")));

  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    struct Pod {
      int x;
    };
    [[clang::annotate("sandbox", "lifetime_outer_call")]]
    [[clang::annotate("sandbox", "elem_sized_by", "1")]]
    typedef Pod* (*pod_allocator)(int n);
    extern "C" void use_pod_cb(pod_allocator cb);
  )",
                         "use_pod_cb"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("return pointer return_val has unsupported pointee "
                         "type")));
}

TEST_F(IrConvertTest, CopyFromAndBindOutPtrRejectsAliasLifetimes) {
  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    struct Ctx;
    extern "C" [[clang::annotate("sandbox", "copy_from_and_bind_out_ptr",
                                 "ctx", "b1")]]
    [[clang::annotate("sandbox", "null_terminated")]]
    [[clang::annotate("sandbox", "alias_ptr", "buf")]]
    const char* get_aliased_str(
        Ctx* ctx [[clang::annotate("sandbox", "sandbox_opaque_ptr")]],
        const char* buf [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "null_terminated")]]);
  )",
                         "get_aliased_str"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("alias lifetime annotations cannot be combined with "
                         "context-binding annotations")));

  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    struct Ctx;
    struct WithPtr {
      int* ptr;
    };
    extern "C" [[clang::annotate("sandbox", "copy_from_and_bind_out_ptr",
                                 "ctx", "b1")]]
    [[clang::annotate("sandbox", "elem_sized_by", "1")]]
    [[clang::annotate("sandbox", "alias_ptr", "in")]]
    const WithPtr* get_aliased_with_ptr(
        Ctx* ctx [[clang::annotate("sandbox", "sandbox_opaque_ptr")]],
        const WithPtr* in [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "shallow_struct_sync")]]);
  )",
                         "get_aliased_with_ptr"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("alias lifetime annotations cannot be combined with "
                         "context-binding annotations")));

  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    struct Ctx;
    [[clang::annotate("sandbox", "lifetime_outer_call")]]
    [[clang::annotate("sandbox", "byte_sized_by", "n")]]
    typedef void* (*alloc_cb)(int n);
    extern "C" [[clang::annotate("sandbox", "copy_from_and_bind_out_ptr",
                                 "ctx", "b1")]]
    [[clang::annotate("sandbox", "elem_sized_by", "1")]]
    [[clang::annotate("sandbox", "alias_callback_return", "cb")]]
    void* get_cb_alias(
        Ctx* ctx [[clang::annotate("sandbox", "sandbox_opaque_ptr")]],
        alloc_cb cb);
  )",
                         "get_cb_alias"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("alias lifetime annotations cannot be combined with "
                         "context-binding annotations")));
}

TEST_F(IrConvertTest, ConvertsStructCallbackFieldNamingACallbackTypedef) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations hooks_ann{.name = "Hooks"};
  hooks_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "cb",
      .callback_typedef = "adder",
  });
  record_annotations["Hooks"] = std::move(hooks_ann);

  const absl::flat_hash_map<std::string, CallbackTypedef> typedefs = {
      {"adder",
       CallbackTypedef{
           .name = "adder",
           .canonical_type = "int (int, int)",
           .params = {{.name = "a"}, {.name = "b"}},
       }},
  };

  SAPI_ASSERT_OK_AND_ASSIGN(
      const Function func,
      ConvertSnippetToIR(R"(
    struct Hooks {
      int (*cb)(int, int);
      int tag;
    };
    extern "C" void set_hooks(
        const Hooks* h [[clang::annotate("sandbox", "in_ptr")]]);
  )",
                         "set_hooks", record_annotations, typedefs));
  ASSERT_EQ(func.parameters.size(), 1);
  ASSERT_TRUE(func.parameters[0].Is<StructSyncParam>());
  const auto* sync = func.parameters[0].As<StructSyncParam>();
  EXPECT_EQ(sync->direction, PointerDir::kIn);
  ASSERT_EQ(sync->callbacks.size(), 1);
  EXPECT_EQ(sync->callbacks[0].member_name, "cb");
  EXPECT_EQ(sync->callbacks[0].typedef_name, "adder");
}

TEST_F(IrConvertTest, RejectsStructCallbackFieldNamingUnknownCallbackTypedef) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations hooks_ann{.name = "Hooks"};
  hooks_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "cb",
      .callback_typedef = "no_such_typedef",
  });
  record_annotations["Hooks"] = std::move(hooks_ann);

  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct Hooks {
      int (*cb)(int, int);
    };
    extern "C" void set_hooks(
        const Hooks* h [[clang::annotate("sandbox", "in_ptr")]]);
  )",
                                 "set_hooks", record_annotations),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("callback field cb of 'Hooks' names unknown "
                                 "callback typedef no_such_typedef")));
}

TEST_F(IrConvertTest,
       RejectsStructCallbackFieldWithCallbackTypedefShapeMismatch) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations hooks_ann{.name = "Hooks"};
  hooks_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "cb",
      .callback_typedef = "adder",
  });
  record_annotations["Hooks"] = std::move(hooks_ann);

  const absl::flat_hash_map<std::string, CallbackTypedef> typedefs = {
      {"adder",
       CallbackTypedef{
           .name = "adder",
           .canonical_type = "int (int, int)",
           .params = {{.name = "a"}, {.name = "b"}},
       }},
  };

  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    struct Hooks {
      int (*cb)(int);
    };
    extern "C" void set_hooks(
        const Hooks* h [[clang::annotate("sandbox", "in_ptr")]]);
  )",
                         "set_hooks", record_annotations, typedefs),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("callback field cb of 'Hooks' has type "
                         "'int (int)', which does not match callback typedef "
                         "adder of type 'int (int, int)'")));
}

TEST_F(IrConvertTest, RejectsOutStructCallbackFieldWhoseTypedefHasNoReverse) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations hooks_ann{.name = "Hooks"};
  hooks_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "alloc",
      .callback_typedef = "chunk_allocator",
  });
  record_annotations["Hooks"] = std::move(hooks_ann);

  const absl::flat_hash_map<std::string, CallbackTypedef> typedefs = {
      {"chunk_allocator",
       CallbackTypedef{
           .name = "chunk_allocator",
           .canonical_type = "char *(unsigned long)",
           .params = {{.name = "size"}},
           .no_reverse_reason = "it hands back a pointer",
       }},
  };

  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct Hooks {
      char* (*alloc)(unsigned long);
    };
    extern "C" void get_hooks(
        Hooks* h [[clang::annotate("sandbox", "out_ptr")]]);
  )",
                                 "get_hooks", record_annotations, typedefs),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("field alloc of 'Hooks' hands back a "
                                 "callback, but it hands back a pointer")));
}

TEST_F(IrConvertTest, AcceptsSizedArrayOfStructsWithCallbackFields) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations hooks_ann{.name = "Hooks"};
  hooks_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "cb",
      .callback_typedef = "adder",
  });
  record_annotations["Hooks"] = std::move(hooks_ann);

  const absl::flat_hash_map<std::string, CallbackTypedef> typedefs = {
      {"adder",
       CallbackTypedef{
           .name = "adder",
           .canonical_type = "int (int, int)",
           .params = {{.name = "a"}, {.name = "b"}},
       }},
  };

  absl::StatusOr<Function> ir = ConvertSnippetToIR(
      R"(
    struct Hooks {
      int (*cb)(int, int);
    };
    extern "C" void update_hooks_array(
        Hooks* h [[clang::annotate("sandbox", "inout_ptr")]]
                 [[clang::annotate("sandbox", "elem_sized_by", "n")]],
        unsigned long n);
  )",
      "update_hooks_array", record_annotations, typedefs);
  ASSERT_THAT(ir, IsOk());
  ASSERT_EQ(ir->parameters.size(), 2);
  const auto* sync = ir->parameters[0].As<StructSyncParam>();
  ASSERT_NE(sync, nullptr);
  EXPECT_EQ(sync->direction, PointerDir::kInOut);
  ASSERT_EQ(sync->callbacks.size(), 1);
  EXPECT_EQ(sync->callbacks[0].member_name, "cb");
  EXPECT_EQ(sync->callbacks[0].typedef_name, "adder");
  EXPECT_TRUE(std::holds_alternative<bounds::ElemCount>(sync->array_bounds));
}

TEST_F(IrConvertTest, RejectsSizedByOutparamArrayOfStructsWithCallbackFields) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations hooks_ann{.name = "Hooks"};
  hooks_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "cb",
      .callback_typedef = "adder",
  });
  record_annotations["Hooks"] = std::move(hooks_ann);

  const absl::flat_hash_map<std::string, CallbackTypedef> typedefs = {
      {"adder",
       CallbackTypedef{
           .name = "adder",
           .canonical_type = "int (int, int)",
           .params = {{.name = "a"}, {.name = "b"}},
       }},
  };

  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    struct Hooks {
      int (*cb)(int, int);
    };
    extern "C" void get_hooks_array(
        Hooks* h [[clang::annotate("sandbox", "out_ptr")]]
                 [[clang::annotate("sandbox", "elem_sized_by_outparam", "*out_n", "cap")]],
        unsigned long cap,
        unsigned long* out_n [[clang::annotate("sandbox", "out_ptr")]]);
  )",
                         "get_hooks_array", record_annotations, typedefs),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("argument h: sized_by_outparam is not supported on "
                         "arrays of synchronized structs")));
}

TEST_F(IrConvertTest, RejectsUncallableReturnedCallbackSignature) {
  EXPECT_THAT(ConvertSnippetToIR(
                  R"(
    typedef long double (*float_cb)(long double x);
    extern "C" float_cb get_handler();
  )",
                  "get_handler"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("callback sapi_ret_arg parameter 1 has type "
                                 "'long double'")));
}

TEST_F(IrConvertTest,
       ValidateAndLinkCallbackInvokerReportsTypedefNameAndExcludesTarget) {
  Function invoker{
      .name = "sapi_invoke_byte_sink",
      .parameters =
          {
              Parameter{
                  .name = "sapi_target",
                  .type = {.kind = TypeKind::kScalar,
                           .canonical_name = "uintptr_t"},
                  .payload = ScalarParam{},
              },
              Parameter{
                  .name = "buf",
                  .type = {.kind = TypeKind::kPointer,
                           .canonical_name = "const char *"},
                  .payload =
                      BufferParam{
                          .direction = PointerDir::kIn,
                          .bounds =
                              bounds::ElemCount{.size_expr = "sapi_target"},
                      },
              },
          },
      .invoker_for_typedef = "byte_sink",
  };

  Library lib{.name = "MyLib", .functions = {invoker}};
  EXPECT_THAT(
      ValidateAndLinkLibraryIR(lib),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("callback typedef byte_sink parameter buf references "
                         "non-existent sibling parameter sapi_target")));
}

TEST_F(IrConvertTest, ConvertsCallbackIdempotentOnInlineCallbackAndTypedef) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    [[clang::annotate("sandbox", "callback_idempotent")]]
    typedef int (*multi_cb)(int x);
    extern "C" void run_callbacks(
        int (*single_cb)(int),
        [[clang::annotate("sandbox", "callback_idempotent")]]
        int (*inline_multi_cb)(int),
        multi_cb td_multi_cb);
  )",
                                               "run_callbacks"));
  ASSERT_EQ(func.parameters.size(), 3);
  ASSERT_TRUE(func.parameters[0].Is<CallbackParam>());
  EXPECT_FALSE(func.parameters[0].As<CallbackParam>()->idempotent);
  ASSERT_TRUE(func.parameters[1].Is<CallbackParam>());
  EXPECT_TRUE(func.parameters[1].As<CallbackParam>()->idempotent);
  ASSERT_TRUE(func.parameters[2].Is<CallbackParam>());
  EXPECT_TRUE(func.parameters[2].As<CallbackParam>()->idempotent);
}

TEST_F(IrConvertTest,
       RejectsCallbackIdempotentOnNonCallbackAndTypedefParameter) {
  EXPECT_THAT(ConvertSnippetToIR(R"(
    extern "C" void bad_param(
        int x [[clang::annotate("sandbox", "callback_idempotent")]]);
  )",
                                 "bad_param"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("callback_idempotent can only be written on a "
                                 "callback or a callback typedef")));

  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    typedef int (*adder)(int a, int b);
    extern "C" void bad_td_param(
        [[clang::annotate("sandbox", "callback_idempotent")]] adder cb);
  )",
                         "bad_td_param"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("callback_idempotent cannot be placed on a callback "
                         "parameter that uses callback typedef adder; move "
                         "the annotation to the typedef")));

  EXPECT_THAT(ConvertSnippetToIR(R"(
    typedef int (*adder)(int a, int b);
    extern "C" [[clang::annotate("sandbox", "callback_idempotent")]]
    adder bad_return_td();
  )",
                                 "bad_return_td"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("callback_idempotent can only be written on a "
                                 "callback or a callback typedef")));

  EXPECT_THAT(ConvertSnippetToIR(R"(
    extern "C" [[clang::annotate("sandbox", "callback_idempotent")]]
    int (*bad_return_raw())(int);
  )",
                                 "bad_return_raw"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("callback_idempotent can only be written on a "
                                 "callback or a callback typedef")));
}

TEST_F(IrConvertTest, ConvertsNestedStructCallbackField) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations inner_ann{.name = "Inner"};
  inner_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "cb",
      .callback_typedef = "adder",
  });
  record_annotations["Inner"] = std::move(inner_ann);

  const absl::flat_hash_map<std::string, CallbackTypedef> typedefs = {
      {"adder",
       CallbackTypedef{
           .name = "adder",
           .canonical_type = "int (int, int)",
           .params = {{.name = "a"}, {.name = "b"}},
       }},
  };

  SAPI_ASSERT_OK_AND_ASSIGN(
      const Function func,
      ConvertSnippetToIR(R"(
    struct Inner {
      int (*cb)(int, int);
    };
    struct Outer {
      Inner inner;
      int extra;
    };
    extern "C" void set_outer(
        const Outer* o [[clang::annotate("sandbox", "in_ptr")]]);
  )",
                         "set_outer", record_annotations, typedefs));
  ASSERT_EQ(func.parameters.size(), 1);
  ASSERT_TRUE(func.parameters[0].Is<StructSyncParam>());
  const auto* sync = func.parameters[0].As<StructSyncParam>();
  ASSERT_EQ(sync->callbacks.size(), 1);
  EXPECT_EQ(sync->callbacks[0].member_name, "inner.cb");
  EXPECT_EQ(sync->callbacks[0].typedef_name, "adder");
}

TEST_F(IrConvertTest, RejectsConstantArrayOfStructWithCallbackField) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations inner_ann{.name = "Inner"};
  inner_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "cb",
      .callback_typedef = "adder",
  });
  record_annotations["Inner"] = std::move(inner_ann);

  const absl::flat_hash_map<std::string, CallbackTypedef> typedefs = {
      {"adder",
       CallbackTypedef{
           .name = "adder",
           .canonical_type = "int (int, int)",
           .params = {{.name = "a"}, {.name = "b"}},
       }},
  };

  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct Inner {
      int (*cb)(int, int);
    };
    struct Outer {
      Inner arr[2];
    };
    extern "C" void set_outer(
        const Outer* o [[clang::annotate("sandbox", "in_ptr")]]);
  )",
                                 "set_outer", record_annotations, typedefs),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("callback fields inside an array are not "
                                 "supported")));
}

TEST_F(IrConvertTest,
       RejectsConstantArrayOfStructWithCallbackFieldUnderStructSync) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations inner_ann{.name = "Inner"};
  inner_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "cb",
      .callback_typedef = "adder",
  });
  record_annotations["Inner"] = std::move(inner_ann);

  const absl::flat_hash_map<std::string, CallbackTypedef> typedefs = {
      {"adder",
       CallbackTypedef{
           .name = "adder",
           .canonical_type = "int (int, int)",
           .params = {{.name = "a"}, {.name = "b"}},
       }},
  };

  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    struct Inner {
      int (*cb)(int, int);
    };
    struct SyncedOuter {
      const char* name;
      Inner arr[2];
    };
    extern "C" void set_synced_outer(
        const SyncedOuter* o
        [[clang::annotate("sandbox", "in_ptr")]]
        [[clang::annotate("sandbox", "struct_sync", "b1",
                          "{o->name", "in_ptr}", "$")]]);
  )",
                         "set_synced_outer", record_annotations, typedefs),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("callback fields inside an array are not "
                         "supported")));
}

TEST_F(IrConvertTest, RejectsReturnPointerToStructWithCallbackField) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations hooks_ann{.name = "Hooks"};
  hooks_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "cb",
      .callback_typedef = "adder",
  });
  record_annotations["Hooks"] = std::move(hooks_ann);

  const absl::flat_hash_map<std::string, CallbackTypedef> typedefs = {
      {"adder",
       CallbackTypedef{
           .name = "adder",
           .canonical_type = "int (int, int)",
           .params = {{.name = "a"}, {.name = "b"}},
       }},
  };

  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    struct Hooks {
      int (*cb)(int, int);
    };
    extern "C" {
    [[clang::annotate("sandbox", "alias_ptr", "h")]]
    Hooks* passthrough_hooks(
        Hooks* h [[clang::annotate("sandbox", "inout_ptr")]]);
    }
  )",
                         "passthrough_hooks", record_annotations, typedefs),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("structs with callback fields cannot be "
                         "returned by pointer")));
}

TEST_F(IrConvertTest, ConvertsTwoLevelPointerWithPointeeContract) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    struct DbHandle;
    typedef DbHandle* db_handle_pointee
        [[clang::annotate("sandbox", "sandbox_opaque_ptr")]];
    typedef const char* c_str_in_pointee
        [[clang::annotate("sandbox", "in_ptr")]]
        [[clang::annotate("sandbox", "null_terminated")]];
    extern "C" int open_db_with_args(
        int argc,
        const c_str_in_pointee* argv
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "elem_sized_by", "argc")]],
        db_handle_pointee* out_db
            [[clang::annotate("sandbox", "out_ptr")]]);
  )",
                                               "open_db_with_args"));
  ASSERT_EQ(func.parameters.size(), 3);

  const auto* argv_buf = func.parameters[1].As<BufferParam>();
  ASSERT_NE(argv_buf, nullptr);
  EXPECT_EQ(argv_buf->direction, PointerDir::kIn);
  ASSERT_TRUE(std::holds_alternative<bounds::ElemCount>(argv_buf->bounds));
  EXPECT_EQ(std::get<bounds::ElemCount>(argv_buf->bounds).size_expr, "argc");
  ASSERT_NE(argv_buf->pointee, nullptr);
  const auto* inner_str = argv_buf->pointee->As<BufferParam>();
  ASSERT_NE(inner_str, nullptr);
  EXPECT_EQ(inner_str->direction, PointerDir::kIn);
  EXPECT_TRUE(
      std::holds_alternative<bounds::NullTerminated>(inner_str->bounds));

  const auto* out_db_buf = func.parameters[2].As<BufferParam>();
  ASSERT_NE(out_db_buf, nullptr);
  EXPECT_EQ(out_db_buf->direction, PointerDir::kOut);
  EXPECT_TRUE(std::holds_alternative<bounds::Singleton>(out_db_buf->bounds));
  ASSERT_NE(out_db_buf->pointee, nullptr);
  const auto* inner_db = out_db_buf->pointee->As<OpaquePointerParam>();
  ASSERT_NE(inner_db, nullptr);
  EXPECT_EQ(inner_db->direction, PointerDir::kSandboxOpaque);

  Library lib{.name = "MyLib", .functions = {func}};
  EXPECT_THAT(ValidateAndLinkLibraryIR(lib), IsOk());
}

TEST_F(IrConvertTest, ConvertsThreeLevelPointerWithChainedPointeeContracts) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    typedef int* row_pointee
        [[clang::annotate("sandbox", "inout_ptr")]]
        [[clang::annotate("sandbox", "elem_sized_by", "cols")]];
    typedef row_pointee* matrix_pointee
        [[clang::annotate("sandbox", "inout_ptr")]]
        [[clang::annotate("sandbox", "elem_sized_by", "rows")]];
    extern "C" void transform_matrix_handle(
        matrix_pointee* matrix_ptr
            [[clang::annotate("sandbox", "inout_ptr")]],
        unsigned long rows,
        unsigned long cols);
  )",
                                               "transform_matrix_handle"));
  ASSERT_EQ(func.parameters.size(), 3);
  const auto* level1 = func.parameters[0].As<BufferParam>();
  ASSERT_NE(level1, nullptr);
  EXPECT_EQ(level1->direction, PointerDir::kInOut);
  EXPECT_TRUE(std::holds_alternative<bounds::Singleton>(level1->bounds));

  ASSERT_NE(level1->pointee, nullptr);
  const auto* level2 = level1->pointee->As<BufferParam>();
  ASSERT_NE(level2, nullptr);
  EXPECT_EQ(level2->direction, PointerDir::kInOut);
  ASSERT_TRUE(std::holds_alternative<bounds::ElemCount>(level2->bounds));
  EXPECT_EQ(std::get<bounds::ElemCount>(level2->bounds).size_expr, "rows");

  ASSERT_NE(level2->pointee, nullptr);
  const auto* level3 = level2->pointee->As<BufferParam>();
  ASSERT_NE(level3, nullptr);
  EXPECT_EQ(level3->direction, PointerDir::kInOut);
  ASSERT_TRUE(std::holds_alternative<bounds::ElemCount>(level3->bounds));
  EXPECT_EQ(std::get<bounds::ElemCount>(level3->bounds).size_expr, "cols");
  EXPECT_EQ(level3->pointee, nullptr);

  Library lib{.name = "MyLib", .functions = {func}};
  EXPECT_THAT(ValidateAndLinkLibraryIR(lib), IsOk());
}

TEST_F(IrConvertTest,
       ValidateAndLinkLibraryIRNestedPointeeContractMissingSiblingError) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    typedef int* row_pointee
        [[clang::annotate("sandbox", "inout_ptr")]]
        [[clang::annotate("sandbox", "elem_sized_by", "missing_cols")]];
    typedef row_pointee* matrix_pointee
        [[clang::annotate("sandbox", "inout_ptr")]]
        [[clang::annotate("sandbox", "elem_sized_by", "rows")]];
    extern "C" void transform_matrix_handle(
        matrix_pointee* matrix_ptr
            [[clang::annotate("sandbox", "inout_ptr")]],
        unsigned long rows);
  )",
                                               "transform_matrix_handle"));

  Library lib{.name = "MyLib", .functions = {func}};
  EXPECT_THAT(ValidateAndLinkLibraryIR(lib),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("references non-existent sibling parameter "
                                 "missing_cols")));
}

TEST_F(IrConvertTest, RejectsMultiLevelPointerWithoutPointeeContract) {
  EXPECT_THAT(ConvertSnippetToIR(R"(
    extern "C" void take_double_ptr(
        int** out_ptr [[clang::annotate("sandbox", "out_ptr")]]);
  )",
                                 "take_double_ptr"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("pointer argument out_ptr has unsupported "
                                 "pointee type: 'int *' is a pointer")));
}

TEST_F(IrConvertTest, RejectsPointeeTypedefWithoutDirection) {
  EXPECT_THAT(ConvertSnippetToIR(R"(
    typedef int* bad_pointee [[clang::annotate("sandbox", "elem_sized_by", "n")]];
    extern "C" void take_double_ptr(
        bad_pointee* out_ptr [[clang::annotate("sandbox", "out_ptr")]],
        unsigned long n);
  )",
                                 "take_double_ptr"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("pointee typedef bad_pointee with type "
                                 "'int *': missing pointer direction "
                                 "annotation")));
}

TEST_F(IrConvertTest, RejectsMultiLevelPointerWithUnannotatedTypedef) {
  EXPECT_THAT(ConvertSnippetToIR(R"(
    typedef int* unannotated_ptr;
    extern "C" void take_double_ptr(
        unannotated_ptr* out_ptr [[clang::annotate("sandbox", "out_ptr")]]);
  )",
                                 "take_double_ptr"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("pointer argument out_ptr has unsupported "
                                 "pointee type: 'unannotated_ptr' is a "
                                 "pointer")));
}

TEST_F(IrConvertTest, RejectsFourLevelPointerAndReturnPointeeContract) {
  EXPECT_THAT(ConvertSnippetToIR(R"(
    typedef int* l1_td [[clang::annotate("sandbox", "inout_ptr")]];
    typedef l1_td* l2_td [[clang::annotate("sandbox", "inout_ptr")]];
    typedef l2_td* l3_td [[clang::annotate("sandbox", "inout_ptr")]];
    extern "C" void take_4level(
        l3_td* p [[clang::annotate("sandbox", "inout_ptr")]]);
  )",
                                 "take_4level"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("multi-level pointers deeper than 3 levels "
                                 "are not supported")));

  EXPECT_THAT(ConvertSnippetToIR(R"(
    typedef int* ret_td [[clang::annotate("sandbox", "inout_ptr")]];
    extern "C" [[clang::annotate("sandbox", "out_ptr")]]
    ret_td* ret_pointee();
  )",
                                 "ret_pointee"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("return pointer sapi_ret_arg has unsupported "
                                 "pointee type")));
}

TEST_F(IrConvertTest,
       RejectsHostOpaqueOutAndOutWrapperAroundCallerAllocatedPointee) {
  EXPECT_THAT(ConvertSnippetToIR(R"(
    typedef void* host_ctx_td
        [[clang::annotate("sandbox", "host_opaque_ptr")]];
    typedef int* caller_row_out_td
        [[clang::annotate("sandbox", "out_ptr")]]
        [[clang::annotate("sandbox", "elem_sized_by", "cols")]];
    typedef caller_row_out_td* bad_middle_out_td
        [[clang::annotate("sandbox", "out_ptr")]]
        [[clang::annotate("sandbox", "elem_sized_by", "rows")]];
    extern "C" void bad_host_opaque_out(
        host_ctx_td* out_ctx [[clang::annotate("sandbox", "out_ptr")]]);
    extern "C" void bad_host_opaque_inout(
        host_ctx_td* inout_ctx [[clang::annotate("sandbox", "inout_ptr")]]);
    extern "C" void ok_host_opaque_in(
        const host_ctx_td* in_ctx [[clang::annotate("sandbox", "in_ptr")]]);
    extern "C" void bad_caller_row_out(
        caller_row_out_td* out_row [[clang::annotate("sandbox", "out_ptr")]],
        unsigned long cols);
    extern "C" void ok_caller_row_in(
        caller_row_out_td* out_row [[clang::annotate("sandbox", "in_ptr")]],
        unsigned long cols);
    extern "C" void bad_3level_middle_out(
        bad_middle_out_td* mat [[clang::annotate("sandbox", "inout_ptr")]],
        unsigned long rows, unsigned long cols);
  )",
                                 "bad_host_opaque_out"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("pointer argument out_ctx: host_opaque_ptr "
                                 "pointee typedef host_ctx_td is not supported "
                                 "on output or in-out multi-level pointers")));
  EXPECT_THAT(ConvertSnippetToIR("", "bad_host_opaque_inout"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("pointer argument inout_ctx: host_opaque_ptr "
                                 "pointee typedef host_ctx_td is not supported "
                                 "on output or in-out multi-level pointers")));
  EXPECT_THAT(ConvertSnippetToIR("", "ok_host_opaque_in"), IsOk());
  EXPECT_THAT(ConvertSnippetToIR("", "bad_caller_row_out"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("pointer argument out_row: SANDBOX_OUT_PTR "
                                 "cannot wrap caller-allocated pointee typedef "
                                 "caller_row_out_td")));
  EXPECT_THAT(ConvertSnippetToIR("", "ok_caller_row_in"), IsOk());
  EXPECT_THAT(ConvertSnippetToIR("", "bad_3level_middle_out"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("pointee typedef bad_middle_out_td: "
                                 "SANDBOX_OUT_PTR cannot wrap caller-allocated "
                                 "pointee typedef caller_row_out_td")));
}

TEST_F(IrConvertTest,
       QualifiesSharedCopyFromAndBindPointeeTypedefPerFunctionAndParam) {
  const char* snippet = R"(
    struct DbHandle;
    typedef const int* bound_pair_td
        [[clang::annotate("sandbox", "out_ptr")]]
        [[clang::annotate("sandbox", "elem_sized_by", "2")]]
        [[clang::annotate("sandbox", "copy_from_and_bind_out_ptr",
                          "db", "binding_10")]];
    extern "C" void get_two_slices(
        DbHandle* db [[clang::annotate("sandbox", "sandbox_opaque_ptr")]],
        bound_pair_td* out_a [[clang::annotate("sandbox", "out_ptr")]],
        bound_pair_td* out_b [[clang::annotate("sandbox", "out_ptr")]]);
    extern "C" void get_other_slice(
        DbHandle* db [[clang::annotate("sandbox", "sandbox_opaque_ptr")]],
        bound_pair_td* out_a [[clang::annotate("sandbox", "out_ptr")]]);
  )";
  SAPI_ASSERT_OK_AND_ASSIGN(const Function fn1,
                            ConvertSnippetToIR(snippet, "get_two_slices"));
  SAPI_ASSERT_OK_AND_ASSIGN(const Function fn2,
                            ConvertSnippetToIR("", "get_other_slice"));

  const auto* a1 =
      fn1.parameters[1].As<BufferParam>()->pointee->As<BufferParam>();
  const auto* b1 =
      fn1.parameters[2].As<BufferParam>()->pointee->As<BufferParam>();
  const auto* a2 =
      fn2.parameters[1].As<BufferParam>()->pointee->As<BufferParam>();
  ASSERT_TRUE(a1->context_bound.copy_from_and_bind.has_value());
  ASSERT_TRUE(b1->context_bound.copy_from_and_bind.has_value());
  ASSERT_TRUE(a2->context_bound.copy_from_and_bind.has_value());
  EXPECT_EQ(a1->context_bound.copy_from_and_bind->binding_name,
            "get_two_slices_out_a_binding_10");
  EXPECT_EQ(b1->context_bound.copy_from_and_bind->binding_name,
            "get_two_slices_out_b_binding_10");
  EXPECT_EQ(a2->context_bound.copy_from_and_bind->binding_name,
            "get_other_slice_out_a_binding_10");
}

TEST_F(IrConvertTest, RejectsUnsupportedOuterAnnotationsWithPointeeContract) {
  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct Ctx;
    typedef int* item_td [[clang::annotate("sandbox", "inout_ptr")]];
    extern "C" void bad_outparam_sized(
        item_td* items [[clang::annotate("sandbox", "out_ptr")]]
                       [[clang::annotate("sandbox", "elem_sized_by_outparam",
                                         "*out_n", "cap")]],
        unsigned long* out_n [[clang::annotate("sandbox", "out_ptr")]],
        unsigned long cap);
    extern "C" void bad_binding_sized(
        Ctx* ctx [[clang::annotate("sandbox", "sandbox_opaque_ptr")]],
        item_td* items [[clang::annotate("sandbox", "out_ptr")]]
                       [[clang::annotate("sandbox", "sized_by_binding",
                                         "ctx", "$sz")]]);
    extern "C" void bad_outer_lifetime(
        item_td* items [[clang::annotate("sandbox", "out_ptr")]]
                       [[clang::annotate("sandbox",
                                         "lifetime_sandbox_global")]]);
    extern "C" void bad_outer_clear_bindings(
        item_td* items [[clang::annotate("sandbox", "inout_ptr")]]
                       [[clang::annotate("sandbox", "clear_bindings")]]);
  )",
                                 "bad_outparam_sized"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("pointer argument items: sized_by_outparam "
                                 "and sized_by_binding cannot be combined "
                                 "with a pointee contract on the outer "
                                 "pointer")));
  EXPECT_THAT(ConvertSnippetToIR("", "bad_binding_sized"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("pointer argument items: sized_by_outparam "
                                 "and sized_by_binding cannot be combined "
                                 "with a pointee contract on the outer "
                                 "pointer")));
  EXPECT_THAT(ConvertSnippetToIR("", "bad_outer_lifetime"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("pointer argument items: lifetime annotations "
                                 "cannot be combined with a pointee contract "
                                 "on the outer pointer")));
  EXPECT_THAT(ConvertSnippetToIR("", "bad_outer_clear_bindings"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("pointer argument items: bind_data and "
                                 "clear_bindings cannot be combined with a "
                                 "pointee contract on the outer pointer")));
}

TEST_F(IrConvertTest,
       RejectsNonOutOuterPointerWithOutputOnlyCalleeWrittenPointeeTypedef) {
  constexpr absl::string_view kSnippet = R"(
    struct DbHandle;
    typedef const int* bound_pair_td
        [[clang::annotate("sandbox", "out_ptr")]]
        [[clang::annotate("sandbox", "elem_sized_by", "2")]]
        [[clang::annotate("sandbox", "copy_from_and_bind_out_ptr",
                          "db", "binding_10")]];
    typedef const char* global_cstr_out_td
        [[clang::annotate("sandbox", "out_ptr")]]
        [[clang::annotate("sandbox", "null_terminated")]]
        [[clang::annotate("sandbox", "lifetime_sandbox_global")]];
    typedef const char* global_cstr_inout_td
        [[clang::annotate("sandbox", "inout_ptr")]]
        [[clang::annotate("sandbox", "null_terminated")]]
        [[clang::annotate("sandbox", "lifetime_sandbox_global")]];
    typedef const global_cstr_out_td* bad_middle_in_td
        [[clang::annotate("sandbox", "in_ptr")]];
    typedef global_cstr_out_td* bad_middle_inout_td
        [[clang::annotate("sandbox", "inout_ptr")]];

    extern "C" void bad_bound_in(
        DbHandle* db [[clang::annotate("sandbox", "sandbox_opaque_ptr")]],
        const bound_pair_td* p [[clang::annotate("sandbox", "in_ptr")]]);
    extern "C" void bad_bound_inout(
        DbHandle* db [[clang::annotate("sandbox", "sandbox_opaque_ptr")]],
        bound_pair_td* p [[clang::annotate("sandbox", "inout_ptr")]]);
    extern "C" void bad_global_out_in(
        const global_cstr_out_td* p [[clang::annotate("sandbox", "in_ptr")]]);
    extern "C" void bad_global_out_inout(
        global_cstr_out_td* p [[clang::annotate("sandbox", "inout_ptr")]]);
    extern "C" void bad_3level_middle_in(
        bad_middle_in_td* p [[clang::annotate("sandbox", "in_ptr")]]);
    extern "C" void bad_3level_middle_inout(
        bad_middle_inout_td* p [[clang::annotate("sandbox", "out_ptr")]]);
    extern "C" void ok_global_out_out(
        global_cstr_out_td* p [[clang::annotate("sandbox", "out_ptr")]]);
    extern "C" void ok_global_inout_in(
        const global_cstr_inout_td* p [[clang::annotate("sandbox", "in_ptr")]]);
    extern "C" void ok_global_inout_inout(
        global_cstr_inout_td* p [[clang::annotate("sandbox", "inout_ptr")]]);
  )";
  EXPECT_THAT(
      ConvertSnippetToIR(kSnippet, "bad_bound_in"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("pointer argument p: output-only callee-written "
                         "pointee typedef bound_pair_td requires "
                         "SANDBOX_OUT_PTR on the wrapping pointer")));
  EXPECT_THAT(
      ConvertSnippetToIR("", "bad_bound_inout"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("pointer argument p: output-only callee-written "
                         "pointee typedef bound_pair_td requires "
                         "SANDBOX_OUT_PTR on the wrapping pointer")));
  EXPECT_THAT(
      ConvertSnippetToIR("", "bad_global_out_in"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("pointer argument p: output-only callee-written "
                         "pointee typedef global_cstr_out_td requires "
                         "SANDBOX_OUT_PTR on the wrapping pointer")));
  EXPECT_THAT(
      ConvertSnippetToIR("", "bad_global_out_inout"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("pointer argument p: output-only callee-written "
                         "pointee typedef global_cstr_out_td requires "
                         "SANDBOX_OUT_PTR on the wrapping pointer")));
  EXPECT_THAT(
      ConvertSnippetToIR("", "bad_3level_middle_in"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("pointee typedef bad_middle_in_td: output-only "
                         "callee-written pointee typedef global_cstr_out_td "
                         "requires SANDBOX_OUT_PTR on the wrapping pointer")));
  EXPECT_THAT(
      ConvertSnippetToIR("", "bad_3level_middle_inout"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("pointee typedef bad_middle_inout_td: output-only "
                         "callee-written pointee typedef global_cstr_out_td "
                         "requires SANDBOX_OUT_PTR on the wrapping pointer")));
  EXPECT_THAT(ConvertSnippetToIR("", "ok_global_out_out"), IsOk());
  EXPECT_THAT(ConvertSnippetToIR("", "ok_global_inout_in"), IsOk());
  EXPECT_THAT(ConvertSnippetToIR("", "ok_global_inout_inout"), IsOk());
}

TEST_F(IrConvertTest, ConvertsCallbackParameterWithTriviallyCopyableStructPtr) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    struct Point {
      int x;
      int y;
    };
    extern "C" int run_with_points(
        int (*cb)(const Point* in_pt [[clang::annotate("sandbox", "in_ptr")]],
                  Point* out_pts [[clang::annotate("sandbox", "inout_ptr")]]
                                 [[clang::annotate("sandbox", "elem_sized_by", "n")]],
                  unsigned long n));
  )",
                                               "run_with_points"));
  ASSERT_EQ(func.parameters.size(), 1);
  ASSERT_TRUE(func.parameters[0].Is<CallbackParam>());
  const auto* cb = func.parameters[0].As<CallbackParam>();
  ASSERT_EQ(cb->callback_parameters.size(), 3);

  const auto* in_pt_buf = cb->callback_parameters[0].As<BufferParam>();
  ASSERT_NE(in_pt_buf, nullptr);
  EXPECT_EQ(in_pt_buf->direction, PointerDir::kIn);
  EXPECT_TRUE(std::holds_alternative<bounds::Singleton>(in_pt_buf->bounds));

  const auto* out_pts_buf = cb->callback_parameters[1].As<BufferParam>();
  ASSERT_NE(out_pts_buf, nullptr);
  EXPECT_EQ(out_pts_buf->direction, PointerDir::kInOut);
  ASSERT_TRUE(std::holds_alternative<bounds::ElemCount>(out_pts_buf->bounds));
  EXPECT_EQ(std::get<bounds::ElemCount>(out_pts_buf->bounds).size_expr, "n");
}

TEST_F(IrConvertTest, RejectsCallbackParameterWithUncopyableStructPtr) {
  RecordAnnotations ops_ann;
  ops_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "fn",
      .callback_typedef = "op_cb",
  });
  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct Ops {
      int (*fn)(int);
    };
    extern "C" void run_with_ops_cb(
        void (*cb)(const Ops* s [[clang::annotate("sandbox", "in_ptr")]]));
  )",
                                 "run_with_ops_cb", {{"Ops", ops_ann}}),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("callback fields in callback struct arguments "
                                 "are not supported")));

  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct BadStruct {
      int x;
      int* ptr;
    };
    extern "C" void run_with_bad_struct(
        void (*cb)(const BadStruct* s [[clang::annotate("sandbox", "in_ptr")]]));
  )",
                                 "run_with_bad_struct"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("callback cb pointer argument s has "
                                 "unsupported pointee type: field ptr of "
                                 "'const BadStruct': 'int *' is a pointer")));
}

TEST_F(IrConvertTest,
       ConvertsNullTerminatedNonCharScalarAndEnumParametersAndCallbacks) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    typedef unsigned char xmlChar;
    enum OpCode { kOpStop = 0, kOpAdd = 1 };
    extern "C" int process_null_terminated(
        const xmlChar* xml_name
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "null_terminated")]],
        const char16_t* utf16_sql
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "null_terminated")]],
        const OpCode* ops
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "null_terminated")]],
        void (*on_element)(
            const xmlChar* tag
                [[clang::annotate("sandbox", "in_ptr")]]
                [[clang::annotate("sandbox", "null_terminated")]],
            const char16_t* text
                [[clang::annotate("sandbox", "in_ptr")]]
                [[clang::annotate("sandbox", "null_terminated")]]));
  )",
                                               "process_null_terminated"));
  ASSERT_EQ(func.parameters.size(), 4);
  for (int i = 0; i < 3; ++i) {
    SCOPED_TRACE(i);
    const auto* buf = func.parameters[i].As<BufferParam>();
    ASSERT_NE(buf, nullptr);
    EXPECT_EQ(buf->direction, PointerDir::kIn);
    EXPECT_TRUE(std::holds_alternative<bounds::NullTerminated>(buf->bounds));
  }
  EXPECT_EQ(func.parameters[0].type.pointee_type_name(), "const unsigned char");
  EXPECT_EQ(func.parameters[1].type.pointee_type_name(), "const char16_t");
  EXPECT_EQ(func.parameters[2].type.pointee_type_name(), "const enum OpCode");

  const auto* cb = func.parameters[3].As<CallbackParam>();
  ASSERT_NE(cb, nullptr);
  ASSERT_EQ(cb->callback_parameters.size(), 2);
  for (int i = 0; i < 2; ++i) {
    SCOPED_TRACE(i);
    const auto* cb_buf = cb->callback_parameters[i].As<BufferParam>();
    ASSERT_NE(cb_buf, nullptr);
    EXPECT_EQ(cb_buf->direction, PointerDir::kIn);
    EXPECT_TRUE(std::holds_alternative<bounds::NullTerminated>(cb_buf->bounds));
  }
}

TEST_F(IrConvertTest, RejectsNullTerminatedNonConstStructOrVoidInputParameter) {
  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct MyStruct { int x; };
    extern "C" void bad_mutable_null_terminated(
        MyStruct* p [[clang::annotate("sandbox", "in_ptr")]]
                    [[clang::annotate("sandbox", "null_terminated")]]);
  )",
                                 "bad_mutable_null_terminated"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("pointer argument p is null-terminated but "
                                 "not an integer, enum, or const struct "
                                 "pointer")));

  EXPECT_THAT(ConvertSnippetToIR(R"(
    extern "C" void bad_void_null_terminated(
        const void* p [[clang::annotate("sandbox", "in_ptr")]]
                      [[clang::annotate("sandbox", "null_terminated")]]);
  )",
                                 "bad_void_null_terminated"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("pointer argument p is null-terminated but "
                                 "not an integer, enum, or const struct "
                                 "pointer")));

  EXPECT_THAT(ConvertSnippetToIR(R"(
    extern "C" void bad_float_null_terminated(
        const double* p [[clang::annotate("sandbox", "in_ptr")]]
                        [[clang::annotate("sandbox", "null_terminated")]]);
  )",
                                 "bad_float_null_terminated"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("pointer argument p is null-terminated but "
                                 "not an integer, enum, or const struct "
                                 "pointer")));

  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct Pair { int a; int b; };
    struct Ctx;
    extern "C" {
    [[clang::annotate("sandbox", "copy_from_and_bind_out_ptr", "ctx", "b0")]]
    [[clang::annotate("sandbox", "null_terminated")]]
    const double* bad_bound_float(
        Ctx* ctx [[clang::annotate("sandbox", "sandbox_opaque_ptr")]]);
    }
  )",
                                 "bad_bound_float"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("return pointer sapi_ret_arg with "
                                 "copy_from_and_bind_out_ptr and "
                                 "null_terminated must point to an integer or "
                                 "enum type")));

  EXPECT_THAT(ConvertSnippetToIR(R"(
    extern "C" void bad_bound_struct_out(
        Ctx* ctx [[clang::annotate("sandbox", "sandbox_opaque_ptr")]],
        Pair** out [[clang::annotate("sandbox", "copy_from_and_bind_out_ptr", "ctx", "b1")]]
                   [[clang::annotate("sandbox", "null_terminated")]]);
  )",
                                 "bad_bound_struct_out"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("pointer argument out with "
                                 "copy_from_and_bind_out_ptr and "
                                 "null_terminated must point to an integer or "
                                 "enum type")));

  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations rec{.name = "Packet"};
  rec.member_annotations.push_back(DataMemberAnnotations{
      .name = "utf16",
      .size_type = NullTerminated{},
  });
  rec.member_annotations.push_back(DataMemberAnnotations{
      .name = "bad_float",
      .size_type = NullTerminated{},
  });
  rec.member_annotations.push_back(DataMemberAnnotations{
      .name = "bad_void",
      .size_type = NullTerminated{},
  });
  record_annotations["Packet"] = std::move(rec);

  SAPI_ASSERT_OK_AND_ASSIGN(
      const Function ok_struct_fn,
      ConvertSnippetToIR(R"(
    struct Packet {
      const char16_t* utf16;
      const double* bad_float;
      const void* bad_void;
    };
    extern "C" void ok_utf16_member(
        const Packet* p
        [[clang::annotate("sandbox", "in_ptr")]]
        [[clang::annotate("sandbox", "struct_sync", "b0",
                          "{p->utf16", "in_ptr}", "$")]]);
  )",
                         "ok_utf16_member", record_annotations));
  ASSERT_EQ(ok_struct_fn.parameters.size(), 1);
  ASSERT_TRUE(ok_struct_fn.parameters[0].Is<StructSyncParam>());
  EXPECT_TRUE(std::holds_alternative<bounds::NullTerminated>(
      ok_struct_fn.parameters[0].As<StructSyncParam>()->members[0].bounds));

  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    extern "C" void bad_float_member(
        const Packet* p
        [[clang::annotate("sandbox", "in_ptr")]]
        [[clang::annotate("sandbox", "struct_sync", "b0",
                          "{p->bad_float", "in_ptr}", "$")]]);
  )",
                         "bad_float_member", record_annotations),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("struct_sync access path p->bad_float: "
                         "null_terminated member must point to an integer, "
                         "enum, or const struct type")));

  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    extern "C" void bad_void_member(
        const Packet* p
        [[clang::annotate("sandbox", "in_ptr")]]
        [[clang::annotate("sandbox", "struct_sync", "b0",
                          "{p->bad_void", "in_ptr}", "$")]]);
  )",
                         "bad_void_member", record_annotations),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("struct_sync access path p->bad_void: "
                         "null_terminated member must point to an integer, "
                         "enum, or const struct type")));

  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    extern "C" void bad_out_member(
        Packet* p
        [[clang::annotate("sandbox", "out_ptr")]]
        [[clang::annotate("sandbox", "struct_sync", "b0",
                          "{p->utf16", "out_ptr}", "$")]]);
  )",
                         "bad_out_member", record_annotations),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("struct_sync access path p->utf16: null_terminated "
                         "output member requires a lifetime annotation")));

  EXPECT_THAT(ConvertSnippetToIR(R"(
    typedef char* mut_c_str_pointee
        [[clang::annotate("sandbox", "inout_ptr")]]
        [[clang::annotate("sandbox", "null_terminated")]];
    extern "C" void bad_inout_null_terminated_pointee(
        mut_c_str_pointee* p [[clang::annotate("sandbox", "inout_ptr")]]);
  )",
                                 "bad_inout_null_terminated_pointee"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("pointer argument mut_c_str_pointee: "
                                 "null_terminated annotation for output "
                                 "requires a lifetime annotation")));
}

TEST_F(IrConvertTest,
       ConvertsNullTerminatedPointerArrayParametersAndCallbacks) {
  SAPI_ASSERT_OK_AND_ASSIGN(
      const Function func, ConvertSnippetToIR(R"(
    typedef unsigned char xmlChar;
    typedef const char* c_str_in_pointee
        [[clang::annotate("sandbox", "in_ptr")]]
        [[clang::annotate("sandbox", "null_terminated")]];
    typedef const xmlChar* xml_str_in_pointee
        [[clang::annotate("sandbox", "in_ptr")]]
        [[clang::annotate("sandbox", "null_terminated")]];
    typedef void (*sax_start_element_cb)(
        void* ctx [[clang::annotate("sandbox", "host_opaque_ptr")]],
        const xmlChar* name
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "null_terminated")]],
        xml_str_in_pointee* atts
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "null_terminated")]]);
    extern "C" int check_option_and_dispatch_sax(
        const c_str_in_pointee* lst
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "null_terminated")]],
        sax_start_element_cb sax_cb,
        void (*inline_cb)(
            const c_str_in_pointee* opts
                [[clang::annotate("sandbox", "null_terminated")]]));
  )",
                                              "check_option_and_dispatch_sax"));
  ASSERT_EQ(func.parameters.size(), 3);

  const auto* lst_buf = func.parameters[0].As<BufferParam>();
  ASSERT_NE(lst_buf, nullptr);
  EXPECT_EQ(lst_buf->direction, PointerDir::kIn);
  EXPECT_TRUE(std::holds_alternative<bounds::NullTerminated>(lst_buf->bounds));
  ASSERT_NE(lst_buf->pointee, nullptr);
  const auto* lst_inner = lst_buf->pointee->As<BufferParam>();
  ASSERT_NE(lst_inner, nullptr);
  EXPECT_EQ(lst_inner->direction, PointerDir::kIn);
  EXPECT_TRUE(
      std::holds_alternative<bounds::NullTerminated>(lst_inner->bounds));

  const auto* sax_cb = func.parameters[1].As<CallbackParam>();
  ASSERT_NE(sax_cb, nullptr);
  ASSERT_EQ(sax_cb->callback_parameters.size(), 3);
  const auto* atts_buf = sax_cb->callback_parameters[2].As<BufferParam>();
  ASSERT_NE(atts_buf, nullptr);
  EXPECT_EQ(atts_buf->direction, PointerDir::kIn);
  EXPECT_TRUE(std::holds_alternative<bounds::NullTerminated>(atts_buf->bounds));
  ASSERT_NE(atts_buf->pointee, nullptr);
  const auto* atts_inner = atts_buf->pointee->As<BufferParam>();
  ASSERT_NE(atts_inner, nullptr);
  EXPECT_EQ(atts_inner->direction, PointerDir::kIn);
  EXPECT_TRUE(
      std::holds_alternative<bounds::NullTerminated>(atts_inner->bounds));

  const auto* inline_cb = func.parameters[2].As<CallbackParam>();
  ASSERT_NE(inline_cb, nullptr);
  ASSERT_EQ(inline_cb->callback_parameters.size(), 1);
  const auto* opts_buf = inline_cb->callback_parameters[0].As<BufferParam>();
  ASSERT_NE(opts_buf, nullptr);
  EXPECT_EQ(opts_buf->direction, PointerDir::kIn);
  EXPECT_TRUE(std::holds_alternative<bounds::NullTerminated>(opts_buf->bounds));
  ASSERT_NE(opts_buf->pointee, nullptr);
}

TEST_F(IrConvertTest,
       RejectsNullTerminatedOuterPointerWithOutputDirectionAndPointeeContract) {
  EXPECT_THAT(ConvertSnippetToIR(R"(
    typedef const char* c_str_out_pointee
        [[clang::annotate("sandbox", "out_ptr")]]
        [[clang::annotate("sandbox", "null_terminated")]]
        [[clang::annotate("sandbox", "lifetime_sandbox_global")]];
    extern "C" void bad_out_null_terminated_ptr_array(
        c_str_out_pointee* out_str
            [[clang::annotate("sandbox", "out_ptr")]]
            [[clang::annotate("sandbox", "null_terminated")]]);
  )",
                                 "bad_out_null_terminated_ptr_array"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("pointer argument out_str: null_terminated on "
                                 "a pointer with a pointee contract is only "
                                 "supported with SANDBOX_IN_PTR")));

  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    typedef const char* c_str_out_pointee_2
        [[clang::annotate("sandbox", "out_ptr")]]
        [[clang::annotate("sandbox", "null_terminated")]]
        [[clang::annotate("sandbox", "lifetime_sandbox_global")]];
    extern "C" void bad_in_ptr_with_callee_written_pointee(
        c_str_out_pointee_2* in_str
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "null_terminated")]]);
  )",
                         "bad_in_ptr_with_callee_written_pointee"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("pointer argument in_str: output-only callee-written "
                         "pointee typedef c_str_out_pointee_2 requires "
                         "SANDBOX_OUT_PTR on the wrapping pointer")));
}

TEST_F(IrConvertTest, RejectsInvalidMultiLevelCallbackParametersAndDepthGt2) {
  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    typedef const char* c_str_in_pt
        [[clang::annotate("sandbox", "in_ptr")]]
        [[clang::annotate("sandbox", "null_terminated")]];
    extern "C" void bad_inout_outer_cb(
        void (*cb)(c_str_in_pt* strs
                       [[clang::annotate("sandbox", "inout_ptr")]]
                       [[clang::annotate("sandbox", "elem_sized_by", "2")]]));
  )",
                         "bad_inout_outer_cb"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("callback cb parameter strs: only input multi-level "
                         "pointers (SANDBOX_IN_PTR) are supported")));

  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    typedef int* int_inout_pt
        [[clang::annotate("sandbox", "inout_ptr")]]
        [[clang::annotate("sandbox", "elem_sized_by", "2")]];
    extern "C" void bad_inout_inner_cb(
        void (*cb)(int_inout_pt* rows
                       [[clang::annotate("sandbox", "in_ptr")]]
                       [[clang::annotate("sandbox", "elem_sized_by", "2")]]));
  )",
                         "bad_inout_inner_cb"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("callback cb parameter rows: pointee typedef "
                         "int_inout_pt must be an input or opaque pointer")));

  // Three-level callback pointer where the inner typedef is re-annotated after
  // the middle pointee typedef is declared (exercising `ParsePointeeContract`
  // clearing `pointee_contract` while `FindPointeeTypedef` resolves the most
  // recent declaration).
  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    typedef const char* str_t;
    typedef const str_t* str_list_pt
        [[clang::annotate("sandbox", "in_ptr")]]
        [[clang::annotate("sandbox", "null_terminated")]];
    typedef const char* str_t
        [[clang::annotate("sandbox", "in_ptr")]]
        [[clang::annotate("sandbox", "null_terminated")]];
    extern "C" void bad_three_level_cb(
        void (*cb)(const str_list_pt* lists
                       [[clang::annotate("sandbox", "in_ptr")]]
                       [[clang::annotate("sandbox", "null_terminated")]]));
  )",
                         "bad_three_level_cb"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("callback cb parameter lists: multi-level pointers "
                         "deeper than two levels are not supported")));
}

TEST_F(IrConvertTest, ConvertsNullTerminatedPlainStructParametersAndCallbacks) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    struct KeyValueSpec {
      int key;
      int value;
    };
    extern "C" int sum_specs(
        const KeyValueSpec* specs
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "null_terminated")]],
        int (*on_specs)(
            const KeyValueSpec* cb_specs
                [[clang::annotate("sandbox", "in_ptr")]]
                [[clang::annotate("sandbox", "null_terminated")]]));
  )",
                                               "sum_specs"));
  ASSERT_EQ(func.parameters.size(), 2);
  const auto* specs_buf = func.parameters[0].As<BufferParam>();
  ASSERT_NE(specs_buf, nullptr);
  EXPECT_EQ(specs_buf->direction, PointerDir::kIn);
  EXPECT_TRUE(
      std::holds_alternative<bounds::NullTerminated>(specs_buf->bounds));

  const auto* cb = func.parameters[1].As<CallbackParam>();
  ASSERT_NE(cb, nullptr);
  ASSERT_EQ(cb->callback_parameters.size(), 1);
  const auto* cb_specs_buf = cb->callback_parameters[0].As<BufferParam>();
  ASSERT_NE(cb_specs_buf, nullptr);
  EXPECT_EQ(cb_specs_buf->direction, PointerDir::kIn);
  EXPECT_TRUE(
      std::holds_alternative<bounds::NullTerminated>(cb_specs_buf->bounds));
}

TEST_F(IrConvertTest,
       ConvertsNullTerminatedStructSyncArrayWithStringAndCallbackFields) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations reg_ann{.name = "LuaRegEntry"};
  reg_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "name",
      .size_type = NullTerminated{},
  });
  reg_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "func",
      .callback_typedef = "lua_cfunc_cb",
  });
  record_annotations["LuaRegEntry"] = std::move(reg_ann);

  const absl::flat_hash_map<std::string, CallbackTypedef> typedefs = {
      {"lua_cfunc_cb",
       CallbackTypedef{
           .name = "lua_cfunc_cb",
           .canonical_type = "int (int)",
           .params = {{.name = "arg"}},
           .idempotent = true,
       }},
  };

  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    struct LuaRegEntry {
      const char* name;
      int (*func)(int);
    };
    extern "C" int luaL_setfuncs_and_call(
        const LuaRegEntry* l
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "null_terminated")]],
        int arg);
  )",
                                               "luaL_setfuncs_and_call",
                                               record_annotations, typedefs));
  ASSERT_EQ(func.parameters.size(), 2);
  const auto* sync = func.parameters[0].As<StructSyncParam>();
  ASSERT_NE(sync, nullptr);
  EXPECT_EQ(sync->direction, PointerDir::kIn);
  EXPECT_TRUE(
      std::holds_alternative<bounds::NullTerminated>(sync->array_bounds));
  ASSERT_EQ(sync->members.size(), 1);
  EXPECT_EQ(sync->members[0].member_name, "name");
  EXPECT_EQ(sync->members[0].direction, PointerDir::kIn);
  EXPECT_TRUE(
      std::holds_alternative<bounds::NullTerminated>(sync->members[0].bounds));
  ASSERT_EQ(sync->callbacks.size(), 1);
  EXPECT_EQ(sync->callbacks[0].member_name, "func");
  EXPECT_EQ(sync->callbacks[0].typedef_name, "lua_cfunc_cb");
}

TEST_F(IrConvertTest,
       RejectsNullTerminatedStructWithOutPtrMemberOrNonConstStruct) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations opt_ann{.name = "OptionWithOutFlag"};
  opt_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "name",
      .size_type = NullTerminated{},
  });
  record_annotations["OptionWithOutFlag"] = std::move(opt_ann);

  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct OptionWithOutFlag {
      const char* name;
      int* flag;
    };
    extern "C" int parse_opts(
        const OptionWithOutFlag* opts
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "null_terminated")]]
            [[clang::annotate("sandbox", "struct_sync", "binding_1",
                              "{opts->name", "in_ptr}",
                              "{opts->flag", "out_ptr}", "$")]]);
  )",
                                 "parse_opts", record_annotations),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("null-terminated struct array with "
                                 "struct_sync only supports in_ptr members")));

  // A null-terminated struct array with `struct_sync` must be const.
  EXPECT_THAT(ConvertSnippetToIR(R"(
    extern "C" int parse_mutable_opts(
        OptionWithOutFlag* opts
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "null_terminated")]]
            [[clang::annotate("sandbox", "struct_sync", "binding_2",
                              "{opts->name", "in_ptr}", "$")]]);
  )",
                                 "parse_mutable_opts", record_annotations),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("opts: null-terminated struct array with "
                                 "struct_sync requires a const in_ptr struct "
                                 "pointer")));

  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct OptionConst {
      const int* values;
    };
    extern "C" [[clang::annotate("sandbox", "sandbox_opaque_ptr")]] void*
    parse_retained_opts(
        const OptionConst* opts
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "null_terminated")]]
            [[clang::annotate("sandbox", "struct_sync", "binding_3",
                              "{opts->values", "in_ptr",
                              "retain_and_bind(\"$return\")}", "$")]]);
  )",
                                 "parse_retained_opts", record_annotations),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("null-terminated struct array with "
                                 "struct_sync does not support "
                                 "retain_and_bind")));

  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    extern "C" int read_outparam_struct_array(
        OptionWithOutFlag* opts
            [[clang::annotate("sandbox", "out_ptr")]]
            [[clang::annotate("sandbox", "elem_sized_by_outparam", "*out_n",
                              "16")]]
            [[clang::annotate("sandbox", "struct_sync", "binding_4",
                              "{opts->flag", "out_ptr}", "$")]],
        unsigned long* out_n [[clang::annotate("sandbox", "out_ptr")]]);
  )",
                         "read_outparam_struct_array", record_annotations),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("argument opts: sized_by_outparam is not "
                         "supported on arrays of synchronized "
                         "structs")));

  // Without explicit `struct_sync`, auto-inference should fail on the
  // unannotated `flag` field and name `flag` (not `name`) in the error.
  EXPECT_THAT(ConvertSnippetToIR(R"(
    extern "C" int parse_opts_auto(
        const OptionWithOutFlag* opts
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "null_terminated")]]);
  )",
                                 "parse_opts_auto", record_annotations),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("field flag of 'const OptionWithOutFlag': "
                                 "'int *' is a pointer")));

  // The host copies a null-terminated struct array passed to a callback as
  // raw bytes, so a struct with a pointer field must be rejected.
  EXPECT_THAT(ConvertSnippetToIR(R"(
    extern "C" void run_cb_with_ptr_struct(
        void (*cb)(const OptionWithOutFlag* opts
                       [[clang::annotate("sandbox", "in_ptr")]]
                       [[clang::annotate("sandbox", "null_terminated")]]));
  )",
                                 "run_cb_with_ptr_struct", record_annotations),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("callback cb pointer argument opts has "
                                 "unsupported pointee type")));
}

// An opaque pointer is a handle that only one side can dereference, so its
// members cannot be synchronized.
TEST_F(IrConvertTest, RejectsStructSyncOnOpaquePointer) {
  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct Blob {
      int* data;
    };
    extern "C" void use_blob(
        Blob* b [[clang::annotate("sandbox", "sandbox_opaque_ptr")]]
                [[clang::annotate("sandbox", "struct_sync", "b1",
                                  "{b->data", "inout_ptr}", "$")]]);
  )",
                                 "use_blob"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("b: struct_sync cannot be combined with an "
                                 "opaque pointer direction")));
}

// A buffer reached through a sized pointer member is copied as raw bytes, and
// callback fields inside it are never translated (only by-value struct fields
// are). Auto-inferred `struct_sync` must reject such buffers instead of
// copying host function pointers across the sandbox boundary.
TEST_F(IrConvertTest,
       RejectsInferredStructSyncOfPointeeStructWithCallbackField) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations hook_ann{.name = "Hook"};
  hook_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "cb",
      .callback_typedef = "adder",
  });
  record_annotations["Hook"] = std::move(hook_ann);
  RecordAnnotations table_ann{.name = "HookTable"};
  table_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "hooks",
      .size_type = ElemSizedBy{.expr = "count"},
  });
  record_annotations["HookTable"] = std::move(table_ann);

  const absl::flat_hash_map<std::string, CallbackTypedef> typedefs = {
      {"adder",
       CallbackTypedef{
           .name = "adder",
           .canonical_type = "int (int, int)",
           .params = {{.name = "a"}, {.name = "b"}},
       }},
  };

  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    struct Hook {
      int (*cb)(int, int);
    };
    struct HookTable {
      const Hook* hooks;
      unsigned long count;
    };
    extern "C" void register_hook_tables(
        const HookTable* tables
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "null_terminated")]]);
  )",
                         "register_hook_tables", record_annotations, typedefs),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("field hooks of 'const HookTable': field cb "
                         "of 'const Hook': callback fields inside an "
                         "array are not supported")));

  // A `const void*` member sized with `ByteSizedBy` is raw byte data and must
  // be accepted by auto-inference. Each element's buffer must be sized by the
  // `len` of the same element.
  absl::flat_hash_map<std::string, RecordAnnotations> blob_annotations;
  RecordAnnotations blob_ann{.name = "BlobEntry"};
  blob_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "data",
      .size_type = ByteSizedBy{.expr = "len"},
  });
  blob_annotations["BlobEntry"] = std::move(blob_ann);
  SAPI_ASSERT_OK_AND_ASSIGN(const Function blob_fn,
                            ConvertSnippetToIR(R"(
    struct BlobEntry {
      const void* data;
      unsigned long len;
    };
    extern "C" int hash_blobs(
        const BlobEntry* blobs
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "null_terminated")]]);
  )",
                                               "hash_blobs", blob_annotations));
  ASSERT_EQ(blob_fn.parameters.size(), 1);
  const auto* blob_sync = blob_fn.parameters[0].As<StructSyncParam>();
  ASSERT_NE(blob_sync, nullptr);
  ASSERT_EQ(blob_sync->members.size(), 1);
  EXPECT_EQ(blob_sync->members[0].member_name, "data");
  const auto* blob_size =
      std::get_if<bounds::ByteCount>(&blob_sync->members[0].bounds);
  ASSERT_NE(blob_size, nullptr);
  EXPECT_THAT(blob_size->size_expr, HasSubstr("blobs[sapi_i].len"));
}

TEST_F(IrConvertTest,
       ConvertsExplicitNullTerminatedStructSyncOfTriviallyCopyableConstStruct) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations outer_ann{.name = "PairTable"};
  outer_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "items",
      .size_type = NullTerminated{},
  });
  record_annotations["PairTable"] = std::move(outer_ann);

  SAPI_ASSERT_OK_AND_ASSIGN(
      const Function single_fn,
      ConvertSnippetToIR(R"(
    struct Pair {
      int key;
      int value;
    };
    struct PairTable {
      const Pair* items;
      int tag;
    };
    extern "C" int sum_pair_table(
        const PairTable* p
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "struct_sync", "b0",
                              "{p->items", "in_ptr}", "$")]]);
    extern "C" int sum_pair_tables(
        const PairTable* tables
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "null_terminated")]]
            [[clang::annotate("sandbox", "struct_sync", "b1",
                              "{tables->items", "in_ptr}", "$")]]);
  )",
                         "sum_pair_table", record_annotations));
  ASSERT_EQ(single_fn.parameters.size(), 1);
  const auto* single_sync = single_fn.parameters[0].As<StructSyncParam>();
  ASSERT_NE(single_sync, nullptr);
  ASSERT_EQ(single_sync->members.size(), 1);
  EXPECT_EQ(single_sync->members[0].member_name, "items");
  EXPECT_EQ(single_sync->members[0].direction, PointerDir::kIn);
  EXPECT_TRUE(std::holds_alternative<bounds::NullTerminated>(
      single_sync->members[0].bounds));

  SAPI_ASSERT_OK_AND_ASSIGN(
      const Function array_fn,
      ConvertSnippetToIR("", "sum_pair_tables", record_annotations));
  ASSERT_EQ(array_fn.parameters.size(), 1);
  const auto* array_sync = array_fn.parameters[0].As<StructSyncParam>();
  ASSERT_NE(array_sync, nullptr);
  EXPECT_TRUE(
      std::holds_alternative<bounds::NullTerminated>(array_sync->array_bounds));
  ASSERT_EQ(array_sync->members.size(), 1);
  EXPECT_TRUE(std::holds_alternative<bounds::NullTerminated>(
      array_sync->members[0].bounds));
}

TEST_F(IrConvertTest,
       RejectsExplicitNullTerminatedStructSyncPointeeWithPointerField) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations outer_ann{.name = "OuterWithPtrInner"};
  outer_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "items",
      .size_type = NullTerminated{},
  });
  record_annotations["OuterWithPtrInner"] = std::move(outer_ann);

  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    struct InnerWithPtr {
      const char* name;
      int tag;
    };
    struct OuterWithPtrInner {
      const InnerWithPtr* items;
    };
    extern "C" void register_items(
        const OuterWithPtrInner* p
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "struct_sync", "b0",
                              "{p->items", "in_ptr}", "$")]]);
  )",
                         "register_items", record_annotations),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("struct_sync access path p->items has unsupported "
                         "pointee type: field name of 'const InnerWithPtr': "
                         "'const char *' is a pointer")));
}

TEST_F(IrConvertTest,
       RejectsExplicitNullTerminatedStructSyncPointeeWithCallbackField) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations hook_ann{.name = "Hook"};
  hook_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "cb",
      .callback_typedef = "adder",
  });
  record_annotations["Hook"] = std::move(hook_ann);
  RecordAnnotations table_ann{.name = "NullTermHookTable"};
  table_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "hooks",
      .size_type = NullTerminated{},
  });
  record_annotations["NullTermHookTable"] = std::move(table_ann);

  const absl::flat_hash_map<std::string, CallbackTypedef> typedefs = {
      {"adder",
       CallbackTypedef{
           .name = "adder",
           .canonical_type = "int (int, int)",
           .params = {{.name = "a"}, {.name = "b"}},
       }},
  };

  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    struct Hook {
      int (*cb)(int, int);
    };
    struct NullTermHookTable {
      const Hook* hooks;
    };
    extern "C" void register_null_term_hooks(
        const NullTermHookTable* p
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "null_terminated")]]
            [[clang::annotate("sandbox", "struct_sync", "b0",
                              "{p->hooks", "in_ptr}", "$")]]);
  )",
                         "register_null_term_hooks", record_annotations,
                         typedefs),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("struct_sync access path p->hooks has unsupported "
                         "pointee type: field cb of 'const Hook': callback "
                         "fields inside an array are not supported")));
}

TEST_F(IrConvertTest,
       RejectsExplicitNullTerminatedStructSyncPointeeWithNonTrivialField) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations outer_ann{.name = "OuterWithNonTrivialInner"};
  outer_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "items",
      .size_type = NullTerminated{},
  });
  record_annotations["OuterWithNonTrivialInner"] = std::move(outer_ann);

  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    struct NonTrivialField {
      ~NonTrivialField();
    };
    struct NonTrivialInner {
      NonTrivialField field;
      int tag;
    };
    struct OuterWithNonTrivialInner {
      const NonTrivialInner* items;
    };
    extern "C" void use_non_trivial_items(
        const OuterWithNonTrivialInner* p
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "struct_sync", "b0",
                              "{p->items", "in_ptr}", "$")]]);
  )",
                         "use_non_trivial_items", record_annotations),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("struct_sync access path p->items has unsupported "
                         "pointee type: 'const NonTrivialInner' is not "
                         "trivially copyable")));
}

// Auto-inferred `struct_sync` on a single in-out struct pointer must also
// reject callback fields reached through a sized pointer member: the buffer is
// copied back from the sandboxee as raw bytes, so a compromised sandboxee could
// otherwise write arbitrary function pointers into host memory.
TEST_F(IrConvertTest,
       RejectsInferredInOutStructSyncOfPointeeStructWithCallbackField) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations hook_ann{.name = "Hook"};
  hook_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "cb",
      .callback_typedef = "adder",
  });
  record_annotations["Hook"] = std::move(hook_ann);
  RecordAnnotations table_ann{.name = "HookTable"};
  table_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "hooks",
      .size_type = ElemSizedBy{.expr = "count"},
  });
  record_annotations["HookTable"] = std::move(table_ann);

  const absl::flat_hash_map<std::string, CallbackTypedef> typedefs = {
      {"adder",
       CallbackTypedef{
           .name = "adder",
           .canonical_type = "int (int, int)",
           .params = {{.name = "a"}, {.name = "b"}},
       }},
  };

  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    struct Hook {
      int (*cb)(int, int);
    };
    struct HookTable {
      Hook* hooks;
      unsigned long count;
    };
    extern "C" void update_hook_table(
        HookTable* table [[clang::annotate("sandbox", "inout_ptr")]]);
  )",
                         "update_hook_table", record_annotations, typedefs),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("field hooks of 'HookTable': field cb of 'Hook': "
                         "callback fields inside an array are not "
                         "supported")));
}

TEST_F(IrConvertTest,
       RejectsInferredStructSyncOnOutPtrWithCallerAllocatedPointerMember) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations slice_ann{.name = "MutSlice"};
  slice_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "elems",
      .size_type = ElemSizedBy{.expr = "count"},
  });
  record_annotations["MutSlice"] = std::move(slice_ann);

  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct MutSlice {
      int* elems;
      unsigned long count;
    };
    extern "C" void fill_out_slice(
        MutSlice* out [[clang::annotate("sandbox", "out_ptr")]]);
  )",
                                 "fill_out_slice", record_annotations),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("field elems of 'MutSlice': caller-allocated "
                                 "pointer field on out_ptr struct requires "
                                 "inout_ptr on the struct parameter")));
}

TEST_F(IrConvertTest,
       InOutDerefRewriteAppliesOnlyToSingleLevelTopLevelOutputBuffers) {
  // Single-level `ByteCount("*len")` with an `inout_ptr` sibling rewrites to
  // `ByteSizedByOutparam`. Its pre-call capacity guards a null `len` and checks
  // the count with `CheckedToSizeT`.
  SAPI_ASSERT_OK_AND_ASSIGN(Function byte_fn,
                            ConvertSnippetToIR(R"(
    extern "C" void xform_bytes(
        void* buf [[clang::annotate("sandbox", "inout_ptr")]]
                  [[clang::annotate("sandbox", "byte_sized_by", "*len")]],
        unsigned long* len [[clang::annotate("sandbox", "inout_ptr")]]);
  )",
                                               "xform_bytes"));
  Library lib1{.name = "L", .functions = {byte_fn}};
  ASSERT_THAT(ValidateAndLinkLibraryIR(lib1), IsOk());
  const auto* rewritten_buf = lib1.functions[0].parameters[0].As<BufferParam>();
  ASSERT_NE(rewritten_buf, nullptr);
  const auto* byte_out =
      std::get_if<bounds::ByteSizedByOutparam>(&rewritten_buf->bounds);
  ASSERT_NE(byte_out, nullptr);
  EXPECT_EQ(byte_out->outparam_name, "len");
  EXPECT_THAT(byte_out->capacity_expr,
              AllOf(HasSubstr("len == nullptr ? 0"),
                    HasSubstr("sapi::lwbox::CheckedToSizeT(*len)")));

  // Outer multi-level pointer array and inner pointee contract sized by `*len`
  // must keep `ElemCount` so `EmitMultiLevelPointerParam` /
  // `EmitShadowPointerElement` remain valid.
  SAPI_ASSERT_OK_AND_ASSIGN(Function ml_fn, ConvertSnippetToIR(R"(
    typedef void* dev_pt
        [[clang::annotate("sandbox", "sandbox_opaque_ptr")]];
    typedef int* row_pt
        [[clang::annotate("sandbox", "inout_ptr")]]
        [[clang::annotate("sandbox", "elem_sized_by", "*len")]];
    extern "C" void enum_devs(
        dev_pt* devs [[clang::annotate("sandbox", "out_ptr")]]
                     [[clang::annotate("sandbox", "elem_sized_by", "*count")]],
        unsigned long* count [[clang::annotate("sandbox", "inout_ptr")]],
        row_pt* row [[clang::annotate("sandbox", "inout_ptr")]],
        unsigned long* len [[clang::annotate("sandbox", "inout_ptr")]]);
  )",
                                                               "enum_devs"));
  Library lib2{.name = "L", .functions = {ml_fn}};
  ASSERT_THAT(ValidateAndLinkLibraryIR(lib2), IsOk());
  const auto* devs_buf = lib2.functions[0].parameters[0].As<BufferParam>();
  ASSERT_NE(devs_buf, nullptr);
  EXPECT_TRUE(std::holds_alternative<bounds::ElemCount>(devs_buf->bounds));
  const auto* row_buf = lib2.functions[0].parameters[2].As<BufferParam>();
  ASSERT_NE(row_buf, nullptr);
  ASSERT_NE(row_buf->pointee, nullptr);
  const auto* inner_row = row_buf->pointee->As<BufferParam>();
  ASSERT_NE(inner_row, nullptr);
  EXPECT_TRUE(std::holds_alternative<bounds::ElemCount>(inner_row->bounds));
}

TEST_F(IrConvertTest,
       RejectsOutPtrSiblingsAndUnrewrittenCompoundInOutSiblingsInSizeExprs) {
  // 1. SANDBOX_ELEM_SIZED_BY / SANDBOX_BYTE_SIZED_BY cannot read a
  //    SANDBOX_OUT_PTR sibling before the call (direct, dereferenced, or
  //    compound), nor can capacity_expr in *SizedByOutparam.
  SAPI_ASSERT_OK_AND_ASSIGN(Function elem_out_fn,
                            ConvertSnippetToIR(R"(
    extern "C" void read_elem_from_out_ptr(
        int* dst [[clang::annotate("sandbox", "out_ptr")]]
                 [[clang::annotate("sandbox", "elem_sized_by", "*out_len")]],
        unsigned long* out_len [[clang::annotate("sandbox", "out_ptr")]]);
  )",
                                               "read_elem_from_out_ptr"));
  Library lib_elem_out{.name = "L", .functions = {elem_out_fn}};
  EXPECT_THAT(
      ValidateAndLinkLibraryIR(lib_elem_out),
      StatusIs(absl::StatusCode::kInvalidArgument,
               AllOf(HasSubstr("cannot read SANDBOX_OUT_PTR parameter out_len"),
                     HasSubstr("SANDBOX_ELEM_SIZED_BY_OUTPARAM"))));

  SAPI_ASSERT_OK_AND_ASSIGN(Function byte_out_compound_fn,
                            ConvertSnippetToIR(R"(
    extern "C" void read_byte_from_out_ptr(
        void* dst [[clang::annotate("sandbox", "out_ptr")]]
                  [[clang::annotate("sandbox", "byte_sized_by",
                                    "*out_len * 4")]],
        unsigned long* out_len [[clang::annotate("sandbox", "out_ptr")]]);
  )",
                                               "read_byte_from_out_ptr"));
  Library lib_byte_out{.name = "L", .functions = {byte_out_compound_fn}};
  EXPECT_THAT(
      ValidateAndLinkLibraryIR(lib_byte_out),
      StatusIs(
          absl::StatusCode::kInvalidArgument,
          HasSubstr("cannot read SANDBOX_OUT_PTR parameter out_len before")));

  SAPI_ASSERT_OK_AND_ASSIGN(Function outparam_bad_cap_fn,
                            ConvertSnippetToIR(R"(
    extern "C" void outparam_with_out_ptr_cap(
        char* dst [[clang::annotate("sandbox", "out_ptr")]]
                  [[clang::annotate("sandbox", "byte_sized_by_outparam",
                                    "*out_len", "*out_len")]],
        unsigned long* out_len [[clang::annotate("sandbox", "out_ptr")]]);
  )",
                                               "outparam_with_out_ptr_cap"));
  Library lib_bad_cap{.name = "L", .functions = {outparam_bad_cap_fn}};
  EXPECT_THAT(
      ValidateAndLinkLibraryIR(lib_bad_cap),
      StatusIs(
          absl::StatusCode::kInvalidArgument,
          HasSubstr("cannot read SANDBOX_OUT_PTR parameter out_len before")));

  // 2. Compound or non-dereferenced SANDBOX_INOUT_PTR sibling on a non-retained
  //    output buffer is rejected rather than leaving post-call sync unclamped.
  SAPI_ASSERT_OK_AND_ASSIGN(Function compound_inout_fn,
                            ConvertSnippetToIR(R"(
    extern "C" void fill_compound_inout(
        char* dst [[clang::annotate("sandbox", "out_ptr")]]
                  [[clang::annotate("sandbox", "byte_sized_by",
                                    "*inout_len * 2")]],
        unsigned long* inout_len [[clang::annotate("sandbox", "inout_ptr")]]);
  )",
                                               "fill_compound_inout"));
  Library lib_compound_inout{.name = "L", .functions = {compound_inout_fn}};
  EXPECT_THAT(ValidateAndLinkLibraryIR(lib_compound_inout),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("cannot reference SANDBOX_INOUT_PTR parameter "
                                 "inout_len")));

  // 3. Unevaluated `sizeof(*dst)` on an output pointer, compound `*inout_len`
  //    on an input-only buffer, and retained buffers sized by `*inout_len`
  //    remain valid.
  SAPI_ASSERT_OK_AND_ASSIGN(Function valid_fn,
                            ConvertSnippetToIR(R"(
    struct Ctx;
    extern "C" void valid_cases(
        Ctx* ctx [[clang::annotate("sandbox", "sandbox_opaque_ptr")]],
        int* dst [[clang::annotate("sandbox", "out_ptr")]]
                 [[clang::annotate("sandbox", "byte_sized_by_outparam",
                                   "*out_len", "sizeof(*dst) * cap")]],
        unsigned long* out_len [[clang::annotate("sandbox", "out_ptr")]],
        unsigned long cap,
        const char* src [[clang::annotate("sandbox", "in_ptr")]]
                        [[clang::annotate("sandbox", "byte_sized_by",
                                          "*inout_len * 2")]],
        char* retained [[clang::annotate("sandbox", "inout_ptr")]]
                       [[clang::annotate("sandbox", "byte_sized_by",
                                         "*inout_len")]]
                       [[clang::annotate("sandbox", "retain_and_bind",
                                         "ctx", "ret_buf")]],
        unsigned long* inout_len [[clang::annotate("sandbox", "inout_ptr")]]);
  )",
                                               "valid_cases"));
  Library lib_valid{.name = "L", .functions = {valid_fn}};
  ASSERT_THAT(ValidateAndLinkLibraryIR(lib_valid), IsOk());
  // The retained `inout_ptr` buffer sized by `*inout_len` is rewritten to
  // `ByteSizedByOutparam`, while the `in_ptr` buffer remains `ByteCount`.
  const auto* src_buf = lib_valid.functions[0].parameters[4].As<BufferParam>();
  ASSERT_NE(src_buf, nullptr);
  EXPECT_TRUE(std::holds_alternative<bounds::ByteCount>(src_buf->bounds));
  const auto* retained_buf =
      lib_valid.functions[0].parameters[5].As<BufferParam>();
  ASSERT_NE(retained_buf, nullptr);
  EXPECT_TRUE(std::holds_alternative<bounds::ByteSizedByOutparam>(
      retained_buf->bounds));
}

TEST_F(IrConvertTest,
       RetainedOutputBufferRewritesInOutDerefWhileInputBufferKeepsElemCount) {
  SAPI_ASSERT_OK_AND_ASSIGN(Function fn,
                            ConvertSnippetToIR(R"(
    struct Ctx;
    extern "C" void retain_and_read_with_inout_count(
        Ctx* ctx [[clang::annotate("sandbox", "sandbox_opaque_ptr")]],
        int* retained_out [[clang::annotate("sandbox", "inout_ptr")]]
                          [[clang::annotate("sandbox", "elem_sized_by",
                                            "*inout_count")]]
                          [[clang::annotate("sandbox", "retain_and_bind",
                                            "ctx", "ret_out")]],
        const int* retained_in [[clang::annotate("sandbox", "in_ptr")]]
                               [[clang::annotate("sandbox", "elem_sized_by",
                                                 "*inout_count")]]
                               [[clang::annotate("sandbox", "retain_and_bind",
                                                 "ctx", "ret_in")]],
        const int* plain_in [[clang::annotate("sandbox", "in_ptr")]]
                            [[clang::annotate("sandbox", "elem_sized_by",
                                              "*inout_count")]],
        int* inout_count [[clang::annotate("sandbox", "inout_ptr")]]);
  )",
                                               "retain_and_read_"
                                               "with_inout_count"));
  Library lib{.name = "L", .functions = {fn}};
  ASSERT_THAT(ValidateAndLinkLibraryIR(lib), IsOk());

  const auto* ret_out_buf = lib.functions[0].parameters[1].As<BufferParam>();
  ASSERT_NE(ret_out_buf, nullptr);
  const auto* elem_out =
      std::get_if<bounds::ElemSizedByOutparam>(&ret_out_buf->bounds);
  ASSERT_NE(elem_out, nullptr);
  EXPECT_EQ(elem_out->outparam_name, "inout_count");
  EXPECT_THAT(elem_out->capacity_expr,
              AllOf(HasSubstr("inout_count == nullptr ? 0"),
                    HasSubstr("sapi::lwbox::CheckedToSizeT(*inout_count)")));

  const auto* ret_in_buf = lib.functions[0].parameters[2].As<BufferParam>();
  ASSERT_NE(ret_in_buf, nullptr);
  EXPECT_TRUE(std::holds_alternative<bounds::ElemCount>(ret_in_buf->bounds));

  const auto* plain_in_buf = lib.functions[0].parameters[3].As<BufferParam>();
  ASSERT_NE(plain_in_buf, nullptr);
  EXPECT_TRUE(std::holds_alternative<bounds::ElemCount>(plain_in_buf->bounds));
}

TEST_F(IrConvertTest,
       RejectsCompoundInOutSiblingSizeExprOnRetainedOutputBuffer) {
  SAPI_ASSERT_OK_AND_ASSIGN(Function fn, ConvertSnippetToIR(R"(
    struct Ctx;
    extern "C" void retain_compound_inout(
        Ctx* ctx [[clang::annotate("sandbox", "sandbox_opaque_ptr")]],
        char* retained [[clang::annotate("sandbox", "inout_ptr")]]
                       [[clang::annotate("sandbox", "byte_sized_by",
                                         "*inout_len * 2")]]
                       [[clang::annotate("sandbox", "retain_and_bind",
                                         "ctx", "ret_buf")]],
        unsigned long* inout_len [[clang::annotate("sandbox", "inout_ptr")]]);
  )",
                                                            "retain_compound_"
                                                            "inout"));
  Library lib{.name = "L", .functions = {fn}};
  EXPECT_THAT(ValidateAndLinkLibraryIR(lib),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("cannot reference SANDBOX_INOUT_PTR parameter "
                                 "inout_len")));
}

TEST_F(IrConvertTest, ConvertsLifetimeMallocOnReturnAndDirectOutParameters) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    extern "C" [[clang::annotate("sandbox", "null_terminated")]]
    [[clang::annotate("sandbox", "lifetime_malloc")]]
    char* dup_and_fill(
        char** out_str
            [[clang::annotate("sandbox", "out_ptr")]]
            [[clang::annotate("sandbox", "null_terminated")]]
            [[clang::annotate("sandbox", "lifetime_malloc")]],
        int** out_arr
            [[clang::annotate("sandbox", "out_ptr")]]
            [[clang::annotate("sandbox", "elem_sized_by", "*out_len")]]
            [[clang::annotate("sandbox", "lifetime_malloc")]],
        unsigned long* out_len
            [[clang::annotate("sandbox", "out_ptr")]]);
  )",
                                               "dup_and_fill"));
  ASSERT_TRUE(func.return_value.has_value());
  const auto* ret_buf = func.return_value->As<BufferParam>();
  ASSERT_NE(ret_buf, nullptr);
  // `lifetime_malloc` on a return value implies `out_ptr`.
  EXPECT_EQ(ret_buf->direction, PointerDir::kOut);
  EXPECT_TRUE(std::holds_alternative<bounds::NullTerminated>(ret_buf->bounds));
  EXPECT_TRUE(std::holds_alternative<lifetime::Malloc>(ret_buf->lifetime));

  ASSERT_EQ(func.parameters.size(), 3);
  const auto* out_str_buf = func.parameters[0].As<BufferParam>();
  ASSERT_NE(out_str_buf, nullptr);
  EXPECT_EQ(out_str_buf->direction, PointerDir::kOut);
  EXPECT_TRUE(std::holds_alternative<bounds::Singleton>(out_str_buf->bounds));
  ASSERT_NE(out_str_buf->pointee, nullptr);
  const auto* inner_str = out_str_buf->pointee->As<BufferParam>();
  ASSERT_NE(inner_str, nullptr);
  EXPECT_TRUE(
      std::holds_alternative<bounds::NullTerminated>(inner_str->bounds));
  EXPECT_TRUE(std::holds_alternative<lifetime::Malloc>(inner_str->lifetime));

  const auto* out_arr_buf = func.parameters[1].As<BufferParam>();
  ASSERT_NE(out_arr_buf, nullptr);
  ASSERT_NE(out_arr_buf->pointee, nullptr);
  const auto* inner_arr = out_arr_buf->pointee->As<BufferParam>();
  ASSERT_NE(inner_arr, nullptr);
  ASSERT_TRUE(std::holds_alternative<bounds::ElemCount>(inner_arr->bounds));
  EXPECT_EQ(std::get<bounds::ElemCount>(inner_arr->bounds).size_expr,
            "*out_len");
  EXPECT_TRUE(std::holds_alternative<lifetime::Malloc>(inner_arr->lifetime));

  Library lib{.name = "MyLib", .functions = {func}};
  EXPECT_THAT(ValidateAndLinkLibraryIR(lib), IsOk());
}

TEST_F(IrConvertTest, ConvertsLifetimeMallocStructMember) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations memio_ann{.name = "MemIo"};
  memio_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "memory",
      .size_type = ByteSizedBy{"size"},
      .lifetime = MallocLifetime{},
  });
  record_annotations["MemIo"] = std::move(memio_ann);

  SAPI_ASSERT_OK_AND_ASSIGN(
      const Function func,
      ConvertSnippetToIR(R"(
    struct MemIo {
      unsigned long size;
      void* memory;
      int flags;
    };
    extern "C" int close_memio(
        MemIo* info [[clang::annotate("sandbox", "out_ptr")]]);
  )",
                         "close_memio", record_annotations));
  ASSERT_EQ(func.parameters.size(), 1);
  const auto* sync = func.parameters[0].As<StructSyncParam>();
  ASSERT_NE(sync, nullptr);
  EXPECT_EQ(sync->direction, PointerDir::kOut);
  ASSERT_EQ(sync->members.size(), 1);
  EXPECT_EQ(sync->members[0].member_name, "memory");
  EXPECT_EQ(sync->members[0].direction, PointerDir::kOut);
  EXPECT_TRUE(
      std::holds_alternative<lifetime::Malloc>(sync->members[0].lifetime));
}

TEST_F(IrConvertTest, RejectsInvalidLifetimeMallocCombinations) {
  EXPECT_THAT(ConvertSnippetToIR(R"(
    extern "C" void bad_single_ptr(
        char* p [[clang::annotate("sandbox", "out_ptr")]]
                [[clang::annotate("sandbox", "null_terminated")]]
                [[clang::annotate("sandbox", "lifetime_malloc")]]);
  )",
                                 "bad_single_ptr"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("lifetime_malloc on a parameter requires a "
                                 "pointer-to-pointer (T**) out-parameter")));

  EXPECT_THAT(ConvertSnippetToIR(R"(
    extern "C" void bad_in_double_ptr(
        const char** p [[clang::annotate("sandbox", "in_ptr")]]
                       [[clang::annotate("sandbox", "null_terminated")]]
                       [[clang::annotate("sandbox", "lifetime_malloc")]]);
  )",
                                 "bad_in_double_ptr"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("lifetime_malloc is only supported on out_ptr "
                                 "pointers")));

  EXPECT_THAT(ConvertSnippetToIR(R"(
    extern "C" [[clang::annotate("sandbox", "lifetime_malloc")]]
    int bad_int_return(int x);
  )",
                                 "bad_int_return"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("lifetime_malloc on a return value requires a "
                                 "non-function pointer return type")));

  EXPECT_THAT(ConvertSnippetToIR(R"(
    typedef int* int_block_pointee
        [[clang::annotate("sandbox", "out_ptr")]]
        [[clang::annotate("sandbox", "elem_sized_by", "4")]];
    extern "C" void bad_outer_malloc(
        int_block_pointee* out [[clang::annotate("sandbox", "out_ptr")]]
                               [[clang::annotate("sandbox", "lifetime_malloc")]]);
  )",
                                 "bad_outer_malloc"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("lifetime_malloc cannot be combined with a "
                                 "pointee contract on the outer pointer")));

  EXPECT_THAT(ConvertSnippetToIR(R"(
    typedef char* malloc_str_pointee
        [[clang::annotate("sandbox", "out_ptr")]]
        [[clang::annotate("sandbox", "null_terminated")]]
        [[clang::annotate("sandbox", "lifetime_malloc")]];
    extern "C" void bad_inout_outer_malloc(
        malloc_str_pointee* p [[clang::annotate("sandbox", "inout_ptr")]]);
  )",
                                 "bad_inout_outer_malloc"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("outer pointer for lifetime_malloc pointee "
                                 "typedef malloc_str_pointee must be "
                                 "SANDBOX_OUT_PTR")));

  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations in_struct_ann{.name = "InStruct"};
  in_struct_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "text",
      .size_type = NullTerminated{},
  });
  record_annotations["InStruct"] = std::move(in_struct_ann);
  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct InStruct {
      char* text;
    };
    extern "C" void bad_in_struct_malloc(
        const InStruct* s [[clang::annotate("sandbox", "in_ptr")]]
                          [[clang::annotate("sandbox", "struct_sync", "L1",
                                            "{s->text", "out_ptr",
                                            "lifetime_malloc}")]]);
  )",
                                 "bad_in_struct_malloc", record_annotations),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("lifetime_malloc requires out_ptr member "
                                 "direction on a non-in_ptr struct")));

  EXPECT_THAT(ConvertSnippetToIR(R"(
    [[clang::annotate("sandbox", "out_ptr")]]
    [[clang::annotate("sandbox", "null_terminated")]]
    [[clang::annotate("sandbox", "lifetime_malloc")]]
    typedef char* (*malloc_cb)(void);
    extern "C" void register_malloc_cb(malloc_cb cb);
  )",
                                 "register_malloc_cb"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("malloc_cb: lifetime_malloc is not supported "
                                 "on a callback typedef")));
}

TEST_F(IrConvertTest, ConvertsFloatAndTenArgCallbacks) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function cb_fn,
                            ConvertSnippetToIR(R"(
    extern "C" int eval_cb(
        double (*score_cb)(int a, int b, int c, int d, int e, int f, int g,
                           int h, float weight, double bias));
  )",
                                               "eval_cb"));
  ASSERT_EQ(cb_fn.parameters.size(), 1u);
  const auto* cb = cb_fn.parameters[0].As<CallbackParam>();
  ASSERT_NE(cb, nullptr);
  EXPECT_EQ(cb->callback_parameters.size(), 10u);
  ASSERT_NE(cb->return_value, nullptr);
  EXPECT_EQ(cb->return_value->type.canonical_name, "double");

  Library lib{.name = "MyLib", .functions = {cb_fn}};
  EXPECT_THAT(ValidateAndLinkLibraryIR(lib), IsOk());
}

TEST_F(IrConvertTest, ConvertsElemSizedByBinding) {
  SAPI_ASSERT_OK_AND_ASSIGN(const Function fn,
                            ConvertSnippetToIR(R"(
    extern "C" int read_bound(
        int* bound_elems
            [[clang::annotate("sandbox", "out_ptr")]]
            [[clang::annotate("sandbox", "elem_sized_by_binding", "ctx",
                              "$elem_count")]],
        void* ctx [[clang::annotate("sandbox", "sandbox_opaque_ptr")]]);
  )",
                                               "read_bound"));
  ASSERT_EQ(fn.parameters.size(), 2u);
  const auto* bound_buf = fn.parameters[0].As<BufferParam>();
  ASSERT_NE(bound_buf, nullptr);
  ASSERT_TRUE(
      std::holds_alternative<bounds::SizedByBinding>(bound_buf->bounds));
  EXPECT_TRUE(
      std::get<bounds::SizedByBinding>(bound_buf->bounds).is_elem_sized);

  Library lib{.name = "MyLib", .functions = {fn}};
  EXPECT_THAT(ValidateAndLinkLibraryIR(lib), IsOk());
}

TEST_F(IrConvertTest, ConvertsNestedStructAnnotationsAndSizedStructArray) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations inner_ann{.name = "InnerSlice"};
  inner_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "data",
      .size_type = ElemSizedBy{"len"},
  });
  record_annotations["InnerSlice"] = std::move(inner_ann);

  RecordAnnotations outer_ann{.name = "OuterPacket"};
  outer_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "tag",
      .size_type = NullTerminated{},
  });
  record_annotations["OuterPacket"] = std::move(outer_ann);

  SAPI_ASSERT_OK_AND_ASSIGN(
      const Function nested_fn,
      ConvertSnippetToIR(R"(
    struct InnerSlice {
      int* data;
      unsigned long len;
    };
    struct OuterPacket {
      const char* tag;
      InnerSlice inner;
    };
    extern "C" int process_packets(
        OuterPacket* packets
            [[clang::annotate("sandbox", "inout_ptr")]]
            [[clang::annotate("sandbox", "elem_sized_by", "count")]],
        unsigned long count);
  )",
                         "process_packets", record_annotations));

  ASSERT_EQ(nested_fn.parameters.size(), 2u);
  const auto* sync = nested_fn.parameters[0].As<StructSyncParam>();
  ASSERT_NE(sync, nullptr);
  EXPECT_EQ(sync->direction, PointerDir::kInOut);
  ASSERT_TRUE(std::holds_alternative<bounds::ElemCount>(sync->array_bounds));
  EXPECT_EQ(std::get<bounds::ElemCount>(sync->array_bounds).size_expr, "count");
  ASSERT_EQ(sync->members.size(), 2u);
  EXPECT_EQ(sync->members[0].access_path(), "packets->tag");
  EXPECT_EQ(sync->members[0].direction, PointerDir::kIn);
  EXPECT_EQ(sync->members[1].access_path(), "packets->inner.data");
  EXPECT_EQ(sync->members[1].parent_prefix, "packets->inner.");
  EXPECT_EQ(sync->members[1].member_name, "data");
  EXPECT_EQ(sync->members[1].direction, PointerDir::kInOut);
  ASSERT_TRUE(
      std::holds_alternative<bounds::ElemCount>(sync->members[1].bounds));
  EXPECT_EQ(std::get<bounds::ElemCount>(sync->members[1].bounds).size_expr,
            "packets[sapi_i].inner.len");

  Library lib{.name = "MyLib", .functions = {nested_fn}};
  EXPECT_THAT(ValidateAndLinkLibraryIR(lib), IsOk());

  Function deref_sized_fn = nested_fn;
  deref_sized_fn.parameters[0].As<StructSyncParam>()->array_bounds =
      bounds::ElemCount{.size_expr = "*count"};
  Library deref_lib{.name = "MyLib", .functions = {deref_sized_fn}};
  EXPECT_THAT(
      ValidateAndLinkLibraryIR(deref_lib),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("does not support pointer-dereference or "
                         "outparam-sized array bounds on synchronized struct "
                         "arrays")));
}

TEST_F(IrConvertTest,
       ExplicitStructSyncSupportsSizedArraysWithNullTerminatedAndRetain) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations inner_ann{.name = "InnerSpan"};
  inner_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "data",
      .size_type = ElemSizedBy{"len"},
  });
  record_annotations["InnerSpan"] = std::move(inner_ann);

  RecordAnnotations outer_ann{.name = "MutablePacket"};
  outer_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "label",
      .size_type = NullTerminated{},
  });
  record_annotations["MutablePacket"] = std::move(outer_ann);

  SAPI_ASSERT_OK_AND_ASSIGN(
      const Function fn,
      ConvertSnippetToIR(R"(
    struct InnerSpan {
      const int* data;
      unsigned long len;
    };
    struct MutablePacket {
      char* label;
      InnerSpan inner;
    };
    extern "C" [[clang::annotate("sandbox", "sandbox_opaque_ptr")]] void*
    register_packets(
        MutablePacket* pkts
            [[clang::annotate("sandbox", "inout_ptr")]]
            [[clang::annotate("sandbox", "elem_sized_by", "count")]]
            [[clang::annotate("sandbox", "struct_sync", "L1",
                              "{pkts->label", "inout_ptr}",
                              "{pkts->inner.data", "in_ptr",
                              "retain_and_bind(\"$return\")}", "$")]],
        unsigned long count,
        const MutablePacket* byte_pkts
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "byte_sized_by", "byte_len")]]
            [[clang::annotate("sandbox", "struct_sync", "L2",
                              "{byte_pkts->label", "in_ptr}", "$")]],
        unsigned long byte_len,
        const MutablePacket* bound_pkts
            [[clang::annotate("sandbox", "in_ptr")]]
            [[clang::annotate("sandbox", "elem_sized_by_binding", "ctx",
                              "$pkt_count")]]
            [[clang::annotate("sandbox", "struct_sync", "L3",
                              "{bound_pkts->label", "in_ptr}", "$")]],
        void* ctx [[clang::annotate("sandbox", "sandbox_opaque_ptr")]]);
  )",
                         "register_packets", record_annotations));

  ASSERT_EQ(fn.parameters.size(), 6u);
  const auto* sync = fn.parameters[0].As<StructSyncParam>();
  ASSERT_NE(sync, nullptr);
  EXPECT_EQ(sync->direction, PointerDir::kInOut);
  ASSERT_TRUE(std::holds_alternative<bounds::ElemCount>(sync->array_bounds));
  EXPECT_EQ(std::get<bounds::ElemCount>(sync->array_bounds).size_expr, "count");
  ASSERT_EQ(sync->members.size(), 2u);

  EXPECT_EQ(sync->members[0].access_path(), "pkts->label");
  EXPECT_EQ(sync->members[0].direction, PointerDir::kInOut);
  EXPECT_TRUE(
      std::holds_alternative<bounds::NullTerminated>(sync->members[0].bounds));

  EXPECT_EQ(sync->members[1].access_path(), "pkts->inner.data");
  EXPECT_EQ(sync->members[1].direction, PointerDir::kIn);
  ASSERT_TRUE(
      std::holds_alternative<bounds::ElemCount>(sync->members[1].bounds));
  EXPECT_EQ(std::get<bounds::ElemCount>(sync->members[1].bounds).size_expr,
            "pkts[sapi_i].inner.len");
  ASSERT_TRUE(sync->members[1].context_bound.retain_and_bind.has_value());
  EXPECT_EQ(sync->members[1].context_bound.retain_and_bind->context, "$return");

  const auto* byte_sync = fn.parameters[2].As<StructSyncParam>();
  ASSERT_NE(byte_sync, nullptr);
  EXPECT_TRUE(
      std::holds_alternative<bounds::ByteCount>(byte_sync->array_bounds));

  const auto* bound_sync = fn.parameters[4].As<StructSyncParam>();
  ASSERT_NE(bound_sync, nullptr);
  EXPECT_TRUE(
      std::holds_alternative<bounds::SizedByBinding>(bound_sync->array_bounds));

  Library lib{.name = "MyLib", .functions = {fn}};
  EXPECT_THAT(ValidateAndLinkLibraryIR(lib), IsOk());
}

TEST_F(IrConvertTest, RejectsOuterContextBindingsOnSynchronizedStructArray) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations span_ann{.name = "IntSpan"};
  span_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "data",
      .size_type = ElemSizedBy{"len"},
  });
  record_annotations["IntSpan"] = std::move(span_ann);

  SAPI_ASSERT_OK_AND_ASSIGN(
      const Function fn, ConvertSnippetToIR(R"(
    struct IntSpan {
      int* data;
      unsigned long len;
    };
    extern "C" int keep_spans(
        void* ctx [[clang::annotate("sandbox", "sandbox_opaque_ptr")]],
        IntSpan* spans
            [[clang::annotate("sandbox", "inout_ptr")]]
            [[clang::annotate("sandbox", "elem_sized_by", "count")]]
            [[clang::annotate("sandbox", "retain_and_bind", "ctx", "b")]],
        unsigned long count);
  )",
                                            "keep_spans", record_annotations));
  ASSERT_TRUE(fn.parameters[1].Is<StructSyncParam>());
  Library lib{.name = "MyLib", .functions = {fn}};
  EXPECT_THAT(
      ValidateAndLinkLibraryIR(lib),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("parameter spans does not support "
                         "retain_and_bind or copy_from_and_bind_out_ptr "
                         "on a synchronized struct pointer")));

  Function copy_bound_fn = fn;
  ContextBoundAnnotations& copy_bound =
      copy_bound_fn.parameters[1].As<StructSyncParam>()->context_bound;
  copy_bound.retain_and_bind.reset();
  copy_bound.copy_from_and_bind =
      CopyFromAndBindOutPtr{.context = "ctx", .binding_name = "b"};
  Library copy_bound_lib{.name = "MyLib", .functions = {copy_bound_fn}};
  EXPECT_THAT(ValidateAndLinkLibraryIR(copy_bound_lib),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("on a synchronized struct pointer")));
}

TEST_F(IrConvertTest,
       PrefixesSizedByBindingExpressionsInNestedStructsAndSizedStructArrays) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations bound_ann{.name = "BoundSlice"};
  bound_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "data",
      .size_type =
          SizedByBinding{
              .context = "sapi::lwbox::CompositeKey(ncid, varid)",
              .binding_expr = "rows * $elem_count",
              .is_elem_sized = true,
          },
  });
  bound_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "bare_buf",
      .size_type =
          SizedByBinding{
              .context = "sapi::lwbox::ContextKey(ncid)",
              .binding_expr = "elem_count",
              .is_elem_sized = false,
          },
  });
  record_annotations["BoundSlice"] = std::move(bound_ann);
  record_annotations["OuterBoundPacket"] =
      RecordAnnotations{.name = "OuterBoundPacket"};

  SAPI_ASSERT_OK_AND_ASSIGN(
      const Function fn,
      ConvertSnippetToIR(R"(
    struct BoundSlice {
      int ncid;
      int varid;
      unsigned long rows;
      unsigned long elem_count;
      int* data;
      char* bare_buf;
    };
    struct OuterBoundPacket {
      BoundSlice inner;
    };
    extern "C" int read_bound_structs(
        OuterBoundPacket* pkt [[clang::annotate("sandbox", "inout_ptr")]],
        BoundSlice* slices
            [[clang::annotate("sandbox", "inout_ptr")]]
            [[clang::annotate("sandbox", "elem_sized_by", "count")]],
        unsigned long count);
  )",
                         "read_bound_structs", record_annotations));

  ASSERT_EQ(fn.parameters.size(), 3u);
  const auto* single_sync = fn.parameters[0].As<StructSyncParam>();
  ASSERT_NE(single_sync, nullptr);
  ASSERT_EQ(single_sync->members.size(), 2u);

  const auto* single_elem_binding =
      std::get_if<bounds::SizedByBinding>(&single_sync->members[0].bounds);
  ASSERT_NE(single_elem_binding, nullptr);
  EXPECT_EQ(single_elem_binding->context_expr,
            "sapi::lwbox::CompositeKey(pkt->inner.ncid, pkt->inner.varid)");
  EXPECT_EQ(single_elem_binding->binding_name, "pkt->inner.rows * $elem_count");
  EXPECT_TRUE(single_elem_binding->is_elem_sized);

  const auto* single_bare_binding =
      std::get_if<bounds::SizedByBinding>(&single_sync->members[1].bounds);
  ASSERT_NE(single_bare_binding, nullptr);
  EXPECT_EQ(single_bare_binding->context_expr,
            "sapi::lwbox::ContextKey(pkt->inner.ncid)");
  EXPECT_EQ(single_bare_binding->binding_name, "elem_count");
  EXPECT_FALSE(single_bare_binding->is_elem_sized);

  const auto* array_sync = fn.parameters[1].As<StructSyncParam>();
  ASSERT_NE(array_sync, nullptr);
  ASSERT_EQ(array_sync->members.size(), 2u);

  const auto* array_elem_binding =
      std::get_if<bounds::SizedByBinding>(&array_sync->members[0].bounds);
  ASSERT_NE(array_elem_binding, nullptr);
  EXPECT_EQ(
      array_elem_binding->context_expr,
      "sapi::lwbox::CompositeKey(slices[sapi_i].ncid, slices[sapi_i].varid)");
  EXPECT_EQ(array_elem_binding->binding_name,
            "slices[sapi_i].rows * $elem_count");

  const auto* array_bare_binding =
      std::get_if<bounds::SizedByBinding>(&array_sync->members[1].bounds);
  ASSERT_NE(array_bare_binding, nullptr);
  EXPECT_EQ(array_bare_binding->context_expr,
            "sapi::lwbox::ContextKey(slices[sapi_i].ncid)");
  EXPECT_EQ(array_bare_binding->binding_name, "elem_count");

  Library lib{.name = "MyLib", .functions = {fn}};
  EXPECT_THAT(ValidateAndLinkLibraryIR(lib), IsOk());
}

TEST_F(IrConvertTest,
       RejectsMalformedStructSyncDirectionAccessPathAndReversedAnnotations) {
  // 1. Missing direction inside `{...}` in `struct_sync`.
  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct Packet1 { const char* name; };
    extern "C" void missing_dir(
        const Packet1* pkt [[clang::annotate("sandbox", "in_ptr")]]
        [[clang::annotate("sandbox", "struct_sync", "b1", "{pkt->name}", "$")]]);
  )",
                                 "missing_dir"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("requires a pointer direction")));

  // 2. Duplicate direction inside `{...}` in `struct_sync`.
  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct Packet2 { char* name; };
    extern "C" void dup_dir(
        Packet2* pkt [[clang::annotate("sandbox", "inout_ptr")]]
        [[clang::annotate("sandbox", "struct_sync", "b1",
                          "{pkt->name", "in_ptr", "out_ptr}", "$")]]);
  )",
                                 "dup_dir"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("cannot have multiple pointer direction "
                                 "annotations")));

  // 3. Malformed empty segment in `struct_sync` access path (`pkt->.name`) and
  //    mismatched parameter prefix (`other->name` on parameter `pkt`).
  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct Packet3 { const char* name; };
    extern "C" void empty_seg(
        const Packet3* pkt [[clang::annotate("sandbox", "in_ptr")]]
        [[clang::annotate("sandbox", "struct_sync", "b1",
                          "{pkt->.name", "in_ptr}", "$")]]);
  )",
                                 "empty_seg"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("access path format pkt->.name is not "
                                 "supported")));

  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct Packet4 { const char* name; };
    extern "C" void wrong_prefix(
        const Packet4* pkt [[clang::annotate("sandbox", "in_ptr")]]
        [[clang::annotate("sandbox", "struct_sync", "b1",
                          "{other->name", "in_ptr}", "$")]]);
  )",
                                 "wrong_prefix"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("must start with 'pkt->'")));

  // 4. Order-independent rejection when `alias_ptr` precedes `sandbox_opaque`
  //    on a return value (`explicit_ptr_dir` check).
  EXPECT_THAT(ConvertSnippetToIR(R"(
    extern "C" [[clang::annotate("sandbox", "alias_ptr", "p")]]
    [[clang::annotate("sandbox", "sandbox_opaque_ptr")]]
    void* reversed_return_opaque(
        void* p [[clang::annotate("sandbox", "in_ptr")]]);
  )",
                                 "reversed_return_opaque"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("alias_ptr implies out_ptr")));

  // 5. `sized_by_outparam` combined with context-binding annotations.
  EXPECT_THAT(ConvertSnippetToIR(R"(
    extern "C" void outparam_and_retain(
        void* ctx [[clang::annotate("sandbox", "sandbox_opaque_ptr")]],
        int* buf [[clang::annotate("sandbox", "out_ptr")]]
                 [[clang::annotate("sandbox", "elem_sized_by_outparam",
                                   "*out_n", "64")]]
                 [[clang::annotate("sandbox", "retain_and_bind", "ctx", "b")]],
        unsigned long* out_n [[clang::annotate("sandbox", "out_ptr")]]);
  )",
                                 "outparam_and_retain"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("sized_by_outparam cannot be combined with "
                                 "context-binding annotations")));

  // 6. Context-binding annotations on either an inline callback's parameter or
  //    the callback parameter itself are rejected.
  EXPECT_THAT(ConvertSnippetToIR(R"(
    extern "C" void cb_with_retain(
        void (*cb)(void* ctx [[clang::annotate("sandbox", "host_opaque_ptr")]],
                   const char* buf
                       [[clang::annotate("sandbox", "in_ptr")]]
                       [[clang::annotate("sandbox", "byte_sized_by", "4")]]
                       [[clang::annotate("sandbox", "retain_and_bind", "ctx",
                                         "b")]]));
  )",
                                 "cb_with_retain"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("context-binding annotations are not "
                                 "supported on callback parameters")));

  EXPECT_THAT(ConvertSnippetToIR(R"(
    extern "C" void clear_bindings_on_cb(
        [[clang::annotate("sandbox", "clear_bindings")]]
        void (*cb)(int x));
  )",
                                 "clear_bindings_on_cb"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("clear_bindings cannot be placed on a "
                                 "callback parameter")));

  // 7. Order-independent direction validation for `copy_from_and_bind_out_ptr`
  //    on parameters and pointee typedefs.
  EXPECT_THAT(ConvertSnippetToIR(R"(
    extern "C" void in_then_copy_bind(
        void* ctx [[clang::annotate("sandbox", "sandbox_opaque_ptr")]],
        int* buf [[clang::annotate("sandbox", "in_ptr")]]
                 [[clang::annotate("sandbox", "elem_sized_by", "4")]]
                 [[clang::annotate("sandbox", "copy_from_and_bind_out_ptr",
                                   "ctx", "b")]]);
  )",
                                 "in_then_copy_bind"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("copy_from_and_bind_out_ptr implies out_ptr "
                                 "and conflicts with explicit pointer "
                                 "direction")));

  EXPECT_THAT(ConvertSnippetToIR(R"(
    extern "C" void copy_bind_then_in(
        void* ctx [[clang::annotate("sandbox", "sandbox_opaque_ptr")]],
        int* buf [[clang::annotate("sandbox", "copy_from_and_bind_out_ptr",
                                   "ctx", "b")]]
                 [[clang::annotate("sandbox", "elem_sized_by", "4")]]
                 [[clang::annotate("sandbox", "in_ptr")]]);
  )",
                                 "copy_bind_then_in"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("copy_from_and_bind_out_ptr implies out_ptr "
                                 "and conflicts with explicit pointer "
                                 "direction")));

  EXPECT_THAT(ConvertSnippetToIR(R"(
    typedef char* bound_str_pointee
        [[clang::annotate("sandbox", "copy_from_and_bind_out_ptr", "ctx", "s")]]
        [[clang::annotate("sandbox", "null_terminated")]]
        [[clang::annotate("sandbox", "out_ptr")]];
    extern "C" void copy_bind_then_out(
        void* ctx [[clang::annotate("sandbox", "sandbox_opaque_ptr")]],
        bound_str_pointee* out_str
            [[clang::annotate("sandbox", "out_ptr")]]);
  )",
                                 "copy_bind_then_out"),
              IsOk());

  // 8. Explicit `struct_sync` must reject missing members and non-trivially-
  //    copyable member pointees (e.g. structs containing raw host pointers).
  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct PlainBox {
      int* data;
    };
    extern "C" void sync_missing(
        PlainBox* b [[clang::annotate("sandbox", "inout_ptr")]]
                    [[clang::annotate("sandbox", "struct_sync", "L1",
                                      "{b->nonexistent", "inout_ptr}")]]);
  )",
                                 "sync_missing"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("struct 'PlainBox' has no member "
                                 "'nonexistent'")));

  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct InnerPtrHolder {
      int* leaked_host_ptr;
    };
    struct OuterSyncBox {
      InnerPtrHolder* inner;
    };
    extern "C" void sync_uncopyable_member(
        OuterSyncBox* b [[clang::annotate("sandbox", "inout_ptr")]]
                        [[clang::annotate("sandbox", "struct_sync", "L1",
                                          "{b->inner", "inout_ptr}")]]);
  )",
                                 "sync_uncopyable_member"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("struct_sync access path b->inner has "
                                 "unsupported pointee type")));

  // 9. Combining `copy_from_and_bind_out_ptr` and `retain_and_bind` on the same
  //    parameter must be rejected.
  EXPECT_THAT(ConvertSnippetToIR(R"(
    extern "C" void both_bindings(
        void* ctx [[clang::annotate("sandbox", "sandbox_opaque_ptr")]],
        int* buf [[clang::annotate("sandbox", "out_ptr")]]
                 [[clang::annotate("sandbox", "elem_sized_by", "4")]]
                 [[clang::annotate("sandbox", "copy_from_and_bind_out_ptr",
                                   "ctx", "b")]]
                 [[clang::annotate("sandbox", "retain_and_bind",
                                   "ctx", "r")]]);
  )",
                                 "both_bindings"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("copy_from_and_bind_out_ptr cannot be "
                                 "combined with retain_and_bind")));

  // 10. The same combination on a `T**` buffer of a trivially copyable struct,
  //     which the checks for pointee types would accept.
  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct Ctx;
    struct Palette {
      unsigned char r;
      unsigned char g;
      unsigned char b;
    };
    extern "C" void both_bindings_outparam(
        Ctx* ctx [[clang::annotate("sandbox", "sandbox_opaque_ptr")]],
        Palette** out [[clang::annotate("sandbox", "copy_from_and_bind_out_ptr",
                                        "ctx", "b1")]]
            [[clang::annotate("sandbox", "retain_and_bind", "ctx", "r1")]]
            [[clang::annotate("sandbox", "elem_sized_by", "256")]]);
  )",
                                 "both_bindings_outparam"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("copy_from_and_bind_out_ptr cannot be "
                                 "combined with retain_and_bind")));
}

TEST_F(IrConvertTest,
       ShallowAndExplicitStructSyncRejectNonTriviallyCopyableAndFlexArray) {
  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct NonTrivialCopy {
      int x;
      NonTrivialCopy(const NonTrivialCopy& other) : x(other.x) {}
      ~NonTrivialCopy() {}
    };
    extern "C" void sync_nontrivial(
        NonTrivialCopy* s [[clang::annotate("sandbox", "inout_ptr")]]
                          [[clang::annotate("sandbox", "shallow_struct_sync")]]);
  )",
                                 "sync_nontrivial"),
              StatusIs(absl::StatusCode::kInvalidArgument));

  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct FlexPacket {
      int count;
      char payload[];
    };
    extern "C" void sync_flex(
        FlexPacket* p [[clang::annotate("sandbox", "inout_ptr")]]
                      [[clang::annotate("sandbox", "shallow_struct_sync")]]);
  )",
                                 "sync_flex"),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST_F(IrConvertTest,
       StructSyncCollectsUnsyncedPointerPathsAndRejectsUnscrubbableFields) {
  // Shallow struct sync collects unsynced data/function pointers while skipping
  // synced and SANDBOX_OPAQUE_PTR members.
  RecordAnnotations rec_ann{
      .name = "StreamBox",
      .member_annotations =
          {
              DataMemberAnnotations{
                  .name = "opaque_tok",
                  .ptr_dir = PointerDir::kSandboxOpaque,
              },
              DataMemberAnnotations{
                  .name = "synced_buf",
                  .size_type = ElemSizedBy{"len"},
                  .ptr_dir = PointerDir::kInOut,
              },
          },
  };

  // Shallow struct sync scrubs every non-opaque pointer (including fields with
  // record-level size annotations that are not synced on this shallow call),
  // while skipping SANDBOX_OPAQUE_PTR members.
  set_input_file("shallow_scrub.cc");
  SAPI_ASSERT_OK_AND_ASSIGN(
      const Function func,
      ConvertSnippetToIR(R"(
    struct NestedHooks {
      void (*raw_cb)(int);
    };
    struct StreamBox {
      const char* raw_in;
      int* synced_buf;
      void* opaque_tok;
      int len;
      NestedHooks nested;
    };
    extern "C" void clear_stream(
        StreamBox* s [[clang::annotate("sandbox", "inout_ptr")]]
                     [[clang::annotate("sandbox", "shallow_struct_sync")]]);
  )",
                         "clear_stream", {{"StreamBox", rec_ann}}));
  ASSERT_EQ(func.parameters.size(), 1);
  const auto* sync = func.parameters[0].As<StructSyncParam>();
  ASSERT_NE(sync, nullptr);
  EXPECT_THAT(sync->unsynced_pointer_paths,
              ::testing::ElementsAre("raw_in", "synced_buf", "nested.raw_cb"));

  // Explicit struct_sync skips members that ARE synced (`s->synced_buf`) as
  // well as SANDBOX_OPAQUE_PTR (`opaque_tok`), scrubbing only unsynced
  // `raw_in`.
  set_input_file("explicit_scrub.cc");
  SAPI_ASSERT_OK_AND_ASSIGN(
      const Function explicit_func,
      ConvertSnippetToIR(R"(
    struct StreamBox {
      const char* raw_in;
      int* synced_buf;
      void* opaque_tok;
      int len;
    };
    extern "C" void run_stream(
        StreamBox* s [[clang::annotate("sandbox", "inout_ptr")]]
                     [[clang::annotate("sandbox", "struct_sync", "L1",
                                       "{s->synced_buf", "inout_ptr}", "$")]]);
  )",
                         "run_stream", {{"StreamBox", rec_ann}}));
  ASSERT_EQ(explicit_func.parameters.size(), 1);
  const auto* explicit_sync = explicit_func.parameters[0].As<StructSyncParam>();
  ASSERT_NE(explicit_sync, nullptr);
  EXPECT_THAT(explicit_sync->unsynced_pointer_paths,
              ::testing::ElementsAre("raw_in"));

  // Explicit struct_sync without shallow_struct_sync rejects raw function ptrs.
  set_input_file("fn_box.cc");
  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    struct FnBox {
      int* data;
      void (*raw_cb)(int);
    };
    extern "C" void run_fn_box(
        FnBox* b [[clang::annotate("sandbox", "inout_ptr")]]
                 [[clang::annotate("sandbox", "struct_sync", "L1",
                                   "{b->data", "inout_ptr}", "$")]]);
  )",
                         "run_fn_box"),
      StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("raw_cb")));

  // Top-level const, private, and array unsynced pointers cannot be scrubbed.
  set_input_file("const_ptr_box.cc");
  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    struct ConstPtrBox {
      int* const pinned_ptr;
      int x;
    };
    extern "C" void bad_const_ptr(
        ConstPtrBox* b [[clang::annotate("sandbox", "inout_ptr")]]
                       [[clang::annotate("sandbox", "shallow_struct_sync")]]);
  )",
                         "bad_const_ptr"),
      StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("pinned_ptr")));

  set_input_file("priv_ptr_box.cc");
  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    class PrivatePtrBox {
     public:
      int x;
     private:
      int* secret_ptr;
    };
    extern "C" void bad_priv_ptr(
        PrivatePtrBox* b [[clang::annotate("sandbox", "inout_ptr")]]
                         [[clang::annotate("sandbox", "shallow_struct_sync")]]);
  )",
                         "bad_priv_ptr"),
      StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("secret_ptr")));

  set_input_file("arr_ptr_box.cc");
  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct ArrayPtrBox {
      int* ptrs[2];
    };
    extern "C" void bad_arr_ptr(
        ArrayPtrBox* b [[clang::annotate("sandbox", "inout_ptr")]]
                       [[clang::annotate("sandbox", "shallow_struct_sync")]]);
  )",
                                 "bad_arr_ptr"),
              StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("ptrs")));
}

TEST_F(IrConvertTest, StructSyncScrubsAndValidatesInheritedFields) {
  // Inherited pointers are scrubbed through base-qualified paths, including a
  // base field that a field of the derived class hides.
  set_input_file("inherited_scrub.cc");
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(R"(
    namespace ns {
    struct Root {
      void* root_ptr;
    };
    struct BaseBox : Root {
      int* base_ptr;
      int* shadowed;
      void (*base_cb)(int);
      int base_len;
    };
    }  // namespace ns
    struct DerivedBox : ns::BaseBox {
      int* shadowed;
      int len;
    };
    extern "C" void derived_box(
        DerivedBox* b [[clang::annotate("sandbox", "inout_ptr")]]
                      [[clang::annotate("sandbox", "shallow_struct_sync")]]);
  )",
                                               "derived_box"));
  ASSERT_EQ(func.parameters.size(), 1);
  const auto* sync = func.parameters[0].As<StructSyncParam>();
  ASSERT_NE(sync, nullptr);
  EXPECT_THAT(
      sync->unsynced_pointer_paths,
      ::testing::ElementsAre("::ns::Root::root_ptr", "::ns::BaseBox::base_ptr",
                             "::ns::BaseBox::shadowed",
                             "::ns::BaseBox::base_cb", "shadowed"));

  // Callback typedefs only apply to the record's own fields, so an inherited
  // function pointer needs SANDBOX_SHALLOW_SYNC or SANDBOX_OPAQUE_PTR.
  set_input_file("inherited_fn.cc");
  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    struct FnBase {
      void (*cb)(int);
    };
    struct FnDerived : FnBase {
      int* data;
    };
    extern "C" void run_fn_derived(
        FnDerived* d [[clang::annotate("sandbox", "inout_ptr")]]
                     [[clang::annotate("sandbox", "struct_sync", "L1",
                                       "{d->data", "inout_ptr}", "$")]]);
  )",
                         "run_fn_derived"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("unsynced inherited function or member pointer field "
                         "'::FnBase::cb'")));

  // The generated code cannot reach pointers inherited through non-public
  // inheritance, so it cannot scrub them.
  set_input_file("private_base.cc");
  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct HiddenBase {
      int* hidden_ptr;
    };
    struct PrivDerived : private HiddenBase {
      int x;
    };
    extern "C" void bad_priv_base(
        PrivDerived* d [[clang::annotate("sandbox", "inout_ptr")]]
                       [[clang::annotate("sandbox", "shallow_struct_sync")]]);
  )",
                                 "bad_priv_base"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("'::HiddenBase::hidden_ptr' is non-public")));

  // By-value structs cannot carry pointers in base classes either.
  set_input_file("byval_base.cc");
  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct ValBase {
      int* base_ptr;
    };
    struct ValDerived : ValBase {
      int len;
    };
    extern "C" void derived_byval(ValDerived v);
  )",
                                 "derived_byval"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("base 'ValBase' of")));
}

TEST_F(IrConvertTest, StructSyncScrubsTemplateAndTwoLevelLinearBases) {
  // Explicit specializations inside `namespace ns` (`Box<Tag, 2>`) record
  // unqualified `Tag` in `getTemplateArgsAsWritten()`. The base path emitted
  // for `Derived` must still print canonical qualified `ns::Tag` so
  // global-scope host wrappers compile. Two-level linear inheritance
  // (`GrandChild : LinearChild : LinearBase` where `LinearChild` has no
  // pointers) and multiple member subobjects sharing the same base type
  // (`first` and `second`) are unambiguous and valid.
  constexpr absl::string_view kHeaderDecls = R"(
    namespace {
    struct AnonScalarMixin {
      int tag_id;
    };
    }  // namespace
    namespace ns {
    struct Tag {};
    template <typename T, int N = 1>
    struct Box {
      int* ptr;
    };
    template <>
    struct Box<Tag, 2> {
      int* spec_ptr;
    };
    }  // namespace ns
    struct ScalarDiamondRoot {
      int common_scalar;
    };
    struct ScalarLeft : ScalarDiamondRoot {};
    struct ScalarRight : ScalarDiamondRoot {};
    struct LinearBase {
      void* root_ptr;
    };
    struct LinearChild : LinearBase {
      int child_scalar;
    };
    struct GrandChild : LinearChild {
      int grand_scalar;
    };
    struct Derived : ns::Box<int>,
                     ns::Box<ns::Tag, 2>,
                     GrandChild,
                     AnonScalarMixin,
                     ScalarLeft,
                     ScalarRight {
      GrandChild first;
      GrandChild second;
    };
  )";
  set_input_file("template_and_linear_bases.cc");
  SAPI_ASSERT_OK_AND_ASSIGN(const Function func,
                            ConvertSnippetToIR(absl::StrCat(kHeaderDecls, R"(
    extern "C" void sync_template_derived(
        Derived* d [[clang::annotate("sandbox", "inout_ptr")]]
                   [[clang::annotate("sandbox", "shallow_struct_sync")]]);
  )"),
                                               "sync_template_derived"));
  ASSERT_EQ(func.parameters.size(), 1);
  const auto* sync = func.parameters[0].As<StructSyncParam>();
  ASSERT_NE(sync, nullptr);
  EXPECT_THAT(sync->unsynced_pointer_paths,
              ::testing::ElementsAre(
                  "::ns::Box<int, 1>::ptr", "::ns::Box<ns::Tag, 2>::spec_ptr",
                  "::LinearBase::root_ptr", "first.::LinearBase::root_ptr",
                  "second.::LinearBase::root_ptr"));

  // Verify that the generated host C++ wrapper compiles cleanly as C++20 at
  // global scope outside `namespace ns`.
  GeneratorOptions options;
  options.name = "testlib";
  options.out_file = "testlib_sapi.cc";
  SAPI_ASSERT_OK_AND_ASSIGN(
      const std::string host_src,
      EmitHostSrc(options, Library{.name = "testlib", .functions = {func}},
                  /*includes=*/{}));
  const size_t fn_pos =
      host_src.find("extern \"C\" void sync_template_derived");
  ASSERT_NE(fn_pos, std::string::npos);
  const std::string compile_tu = absl::StrCat(kHeaderDecls,
                                              R"(
    namespace sapi {
    struct SandboxConfig {};
    struct Sandbox {
      void Check(int) {}
    };
    namespace lwbox {
    inline Sandbox& SharedSandboxInstance(SandboxConfig (*)()) {
      static Sandbox sb;
      return sb;
    }
    }  // namespace lwbox
    namespace v {
    template <typename T>
    class Struct {
     public:
      explicit Struct(const T& v) : v_(v) {}
      T* mutable_data() { return &v_; }
      const T& data() const { return v_; }
      void* PtrBoth() { return &v_; }
     private:
      T v_;
    };
    }  // namespace v
    }  // namespace sapi
    inline ::sapi::SandboxConfig CreateMergedSandboxConfig() { return {}; }
    struct testlibApi {
      explicit testlibApi(::sapi::Sandbox*) {}
      int sapi_wrapper_sync_template_derived(void*) { return 0; }
    };
  )",
                                              host_src.substr(fn_pos));
  EXPECT_THAT(RunClangTool({"tool", "-fsyntax-only", "--std=c++20", "-Werror",
                            "host_check.cc"},
                           {{"host_check.cc", compile_tu}},
                           std::make_unique<clang::SyntaxOnlyAction>()),
              IsOk());
}

TEST_F(IrConvertTest,
       StructSyncRejectsAnonymousNamespaceBaseWithUnsyncedPointer) {
  set_input_file("anon_ns_base.cc");
  EXPECT_THAT(ConvertSnippetToIR(R"(
    namespace {
    struct AnonBase {
      int* secret_ptr;
    };
    }  // namespace
    struct DerivedFromAnon : AnonBase {
      int x;
    };
    extern "C" void bad_anon_base(
        DerivedFromAnon* d [[clang::annotate("sandbox", "inout_ptr")]]
                           [[clang::annotate("sandbox", "shallow_struct_sync")]]);
  )",
                                 "bad_anon_base"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("secret_ptr"), HasSubstr("AnonBase"),
                             HasSubstr("external linkage"))));
}

TEST_F(IrConvertTest,
       StructSyncRejectsTemplateBaseWithAnonymousNamespaceTemplateArg) {
  set_input_file("anon_ns_targ_base.cc");
  EXPECT_THAT(ConvertSnippetToIR(R"(
    namespace {
    struct AnonTag {};
    }  // namespace
    namespace ns {
    template <typename T>
    struct Box {
      int* ptr;
    };
    }  // namespace ns
    struct DerivedFromAnonTag : ns::Box<AnonTag> {
      int x;
    };
    extern "C" void bad_anon_targ(
        DerivedFromAnonTag* d
            [[clang::annotate("sandbox", "inout_ptr")]]
            [[clang::annotate("sandbox", "shallow_struct_sync")]]);
  )",
                                 "bad_anon_targ"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("ptr"), HasSubstr("Box"),
                             HasSubstr("external linkage"))));
}

TEST_F(IrConvertTest, StructSyncRejectsDiamondBaseWithUnsyncedPointer) {
  set_input_file("diamond_base.cc");
  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct CommonBase {
      int* shared_ptr;
    };
    struct LeftBranch : CommonBase {
      int left_val;
    };
    struct RightBranch : CommonBase {
      int right_val;
    };
    struct DiamondDerived : LeftBranch, RightBranch {
      int derived_val;
    };
    extern "C" void bad_diamond(
        DiamondDerived* d [[clang::annotate("sandbox", "inout_ptr")]]
                          [[clang::annotate("sandbox", "shallow_struct_sync")]]);
  )",
                                 "bad_diamond"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("CommonBase"), HasSubstr("shared_ptr"),
                             HasSubstr("ambiguous"))));
}

TEST_F(IrConvertTest, StructSyncRejectsTwoLevelLinearPrivateOuterBase) {
  set_input_file("two_level_priv_base.cc");
  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct PublicRoot {
      int* root_ptr;
    };
    struct MidChild : PublicRoot {
      int mid_val;
    };
    struct PrivGrandChild : private MidChild {
      int grand_val;
    };
    extern "C" void bad_two_level_priv(
        PrivGrandChild* d [[clang::annotate("sandbox", "inout_ptr")]]
                          [[clang::annotate("sandbox", "shallow_struct_sync")]]);
  )",
                                 "bad_two_level_priv"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("'::PublicRoot::root_ptr' is non-public")));
}

TEST_F(IrConvertTest, StructPointersRecordSandboxOpaqueFields) {
  // `SANDBOX_OPAQUE_PTR` fields mark the struct pointer, also when they are in
  // a nested record or in a C++ base, for plain buffers, pointers to struct
  // arrays, struct syncs, and synced members. The code generator then starts
  // `out_ptr` structs zeroed in the sandbox.
  RecordAnnotations mixed_ann{
      .name = "Mixed",
      .member_annotations =
          {
              DataMemberAnnotations{
                  .name = "handle",
                  .ptr_dir = PointerDir::kSandboxOpaque,
              },
          },
  };
  set_input_file("opaque_fields.cc");
  SAPI_ASSERT_OK_AND_ASSIGN(
      const Function func,
      ConvertSnippetToIR(R"(
    struct Mixed {
      int value;
      void* handle;
    };
    struct Outer {
      Mixed inner;
      int extra;
    };
    struct DerivedMixed : Mixed {
      int extra;
    };
    struct Plain {
      int value;
    };
    struct Holder {
      Mixed* mixed;
      Plain* plain;
    };
    extern "C" void init_all(
        Mixed* mixed [[clang::annotate("sandbox", "out_ptr")]],
        Outer* outer [[clang::annotate("sandbox", "out_ptr")]],
        DerivedMixed* derived [[clang::annotate("sandbox", "out_ptr")]],
        Mixed (*mixed_arr [[clang::annotate("sandbox", "out_ptr")]])[4],
        Mixed* shallow [[clang::annotate("sandbox", "out_ptr")]]
                       [[clang::annotate("sandbox", "shallow_struct_sync")]],
        Holder* holder [[clang::annotate("sandbox", "inout_ptr")]]
            [[clang::annotate("sandbox", "struct_sync", "b0",
                              "{holder->mixed", "out_ptr}",
                              "{holder->plain", "out_ptr}", "$")]],
        Plain* plain [[clang::annotate("sandbox", "out_ptr")]]);
  )",
                         "init_all", {{"Mixed", mixed_ann}}));
  ASSERT_EQ(func.parameters.size(), 7);
  for (const Parameter& param : {func.parameters[0], func.parameters[1],
                                 func.parameters[2], func.parameters[3]}) {
    const auto* buf = param.As<BufferParam>();
    ASSERT_NE(buf, nullptr) << param.name;
    EXPECT_TRUE(buf->has_sandbox_opaque_fields) << param.name;
  }
  const auto* shallow = func.parameters[4].As<StructSyncParam>();
  ASSERT_NE(shallow, nullptr);
  EXPECT_TRUE(shallow->has_sandbox_opaque_fields);
  EXPECT_THAT(shallow->unsynced_pointer_paths, ::testing::IsEmpty());
  const auto* holder = func.parameters[5].As<StructSyncParam>();
  ASSERT_NE(holder, nullptr);
  ASSERT_EQ(holder->members.size(), 2);
  EXPECT_EQ(holder->members[0].member_name, "mixed");
  EXPECT_TRUE(holder->members[0].has_sandbox_opaque_fields);
  EXPECT_EQ(holder->members[1].member_name, "plain");
  EXPECT_FALSE(holder->members[1].has_sandbox_opaque_fields);
  const auto* plain = func.parameters[6].As<BufferParam>();
  ASSERT_NE(plain, nullptr);
  EXPECT_FALSE(plain->has_sandbox_opaque_fields);
}

TEST_F(IrConvertTest, InferredStructSyncRejectsPointerFieldsOfBaseClasses) {
  // Inferred syncs can only name fields of the record itself. Thus, a pointer
  // field of a base class fails the parameter like an unannotated pointer
  // field, instead of being scrubbed to nullptr by the struct sync.
  const DataMemberAnnotations name_ann{
      .name = "name",
      .size_type = NullTerminated{},
  };
  RecordAnnotations sized_base_ann{
      .name = "SizedBase",
      .member_annotations =
          {
              DataMemberAnnotations{
                  .name = "data",
                  .size_type = ElemSizedBy{"len"},
              },
          },
  };
  set_input_file("inferred_sized_base.cc");
  EXPECT_THAT(ConvertSnippetToIR(
                  R"(
    struct SizedBase {
      int* data;
      int len;
    };
    struct SizedDerived : SizedBase {
      const char* name;
    };
    extern "C" void use_sized_derived(
        SizedDerived* d [[clang::annotate("sandbox", "inout_ptr")]]);
  )",
                  "use_sized_derived",
                  {{"SizedBase", sized_base_ann},
                   {"SizedDerived",
                    RecordAnnotations{.name = "SizedDerived",
                                      .member_annotations = {name_ann}}}}),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("base 'SizedBase' of 'SizedDerived'"),
                             HasSubstr("field data of 'SizedBase'"))));

  set_input_file("inferred_raw_base.cc");
  EXPECT_THAT(ConvertSnippetToIR(
                  R"(
    struct RawBase {
      int* raw;
    };
    struct RawDerived : RawBase {
      const char* name;
    };
    extern "C" void use_raw_derived(
        RawDerived* d [[clang::annotate("sandbox", "inout_ptr")]]);
  )",
                  "use_raw_derived",
                  {{"RawDerived",
                    RecordAnnotations{.name = "RawDerived",
                                      .member_annotations = {name_ann}}}}),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("base 'RawBase' of 'RawDerived'"),
                             HasSubstr("field raw of 'RawBase'"))));

  // SANDBOX_OPAQUE_PTR fields of a base are neither synchronized nor scrubbed,
  // with inferred syncs and with SANDBOX_SHALLOW_SYNC.
  RecordAnnotations opaque_base_ann{
      .name = "OpaqueBase",
      .member_annotations =
          {
              DataMemberAnnotations{
                  .name = "handle",
                  .ptr_dir = PointerDir::kSandboxOpaque,
              },
          },
  };
  set_input_file("inferred_opaque_base.cc");
  SAPI_ASSERT_OK_AND_ASSIGN(
      const Function func,
      ConvertSnippetToIR(
          R"(
    struct OpaqueBase {
      void* handle;
    };
    struct OpaqueDerived : OpaqueBase {
      const char* name;
    };
    extern "C" void use_opaque_derived(
        OpaqueDerived* inferred [[clang::annotate("sandbox", "inout_ptr")]],
        OpaqueDerived* shallow
            [[clang::annotate("sandbox", "inout_ptr")]]
            [[clang::annotate("sandbox", "shallow_struct_sync")]]);
  )",
          "use_opaque_derived",
          {{"OpaqueBase", opaque_base_ann},
           {"OpaqueDerived",
            RecordAnnotations{.name = "OpaqueDerived",
                              .member_annotations = {name_ann}}}}));
  ASSERT_EQ(func.parameters.size(), 2);
  const auto* inferred = func.parameters[0].As<StructSyncParam>();
  ASSERT_NE(inferred, nullptr);
  ASSERT_EQ(inferred->members.size(), 1);
  EXPECT_EQ(inferred->members[0].member_name, "name");
  EXPECT_THAT(inferred->unsynced_pointer_paths, ::testing::IsEmpty());
  const auto* shallow = func.parameters[1].As<StructSyncParam>();
  ASSERT_NE(shallow, nullptr);
  EXPECT_THAT(shallow->unsynced_pointer_paths, ::testing::ElementsAre("name"));
}

TEST_F(IrConvertTest, StructSyncRejectsReferenceFields) {
  // The generated code cannot set a reference to nullptr. Thus, the struct copy
  // would send the host address of a reference field to the sandboxee.
  set_input_file("shallow_ref.cc");
  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct RefBox {
      int& ref;
      int value;
    };
    extern "C" void use_ref_box(
        RefBox* b [[clang::annotate("sandbox", "in_ptr")]]
                  [[clang::annotate("sandbox", "shallow_struct_sync")]]);
  )",
                                 "use_ref_box"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("field 'ref' has reference type"),
                             HasSubstr("cannot be scrubbed"))));

  set_input_file("explicit_nested_ref.cc");
  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct NestedRef {
      int& ref;
    };
    struct RefSync {
      int* data;
      NestedRef nested;
    };
    extern "C" void use_ref_sync(
        RefSync* s [[clang::annotate("sandbox", "inout_ptr")]]
                   [[clang::annotate("sandbox", "struct_sync", "L1",
                                     "{s->data", "inout_ptr}", "$")]]);
  )",
                                 "use_ref_sync"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("field 'nested.ref' has reference type")));

  // A reference field is rejected also when it is marked SANDBOX_OPAQUE_PTR,
  // with and without struct sync.
  RecordAnnotations opaque_ref_ann{
      .name = "OpaqueRef",
      .member_annotations =
          {
              DataMemberAnnotations{
                  .name = "ref",
                  .ptr_dir = PointerDir::kSandboxOpaque,
              },
          },
  };
  constexpr absl::string_view kOpaqueRef = R"(
    struct OpaqueRef {
      int& ref;
    };
  )";
  set_input_file("opaque_ref_shallow.cc");
  EXPECT_THAT(
      ConvertSnippetToIR(absl::StrCat(kOpaqueRef, R"(
    extern "C" void use_opaque_ref(
        OpaqueRef* r [[clang::annotate("sandbox", "in_ptr")]]
                     [[clang::annotate("sandbox", "shallow_struct_sync")]]);
  )"),
                         "use_opaque_ref", {{"OpaqueRef", opaque_ref_ann}}),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("field 'ref' has reference type")));
  set_input_file("opaque_ref_plain.cc");
  EXPECT_THAT(ConvertSnippetToIR(absl::StrCat(kOpaqueRef, R"(
    extern "C" void use_opaque_ref_plain(
        OpaqueRef* r [[clang::annotate("sandbox", "in_ptr")]]);
  )"),
                                 "use_opaque_ref_plain",
                                 {{"OpaqueRef", opaque_ref_ann}}),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("field ref of 'OpaqueRef': 'int &' is a "
                                 "reference")));
}

TEST_F(IrConvertTest,
       StructSyncOutRejectsUnnameableOpaqueFieldsWithCallerBuffers) {
  // An `out_ptr` struct with caller-allocated member buffers starts as a copy
  // of the caller's struct. Generated code zeroes its SANDBOX_OPAQUE_PTR fields
  // by name, so a field that it cannot name is rejected.
  const DataMemberAnnotations buf_ann{
      .name = "buf",
      .size_type = ElemSizedBy{"len"},
  };
  const absl::flat_hash_map<std::string, RecordAnnotations> annotations = {
      {"Handles",
       RecordAnnotations{
           .name = "Handles",
           .member_annotations = {buf_ann,
                                  DataMemberAnnotations{
                                      .name = "handles",
                                      .ptr_dir = PointerDir::kSandboxOpaque}},
       }},
      {"Handle",
       RecordAnnotations{
           .name = "Handle",
           .member_annotations = {buf_ann,
                                  DataMemberAnnotations{
                                      .name = "handle",
                                      .ptr_dir = PointerDir::kSandboxOpaque}},
       }},
  };
  constexpr absl::string_view kCode = R"(
    struct Handles {
      char* buf;
      int len;
      void* handles[2];
    };
    struct Handle {
      char* buf;
      int len;
      void* handle;
    };
    extern "C" void read_handles(
        Handles* out [[clang::annotate("sandbox", "out_ptr")]]
        [[clang::annotate("sandbox", "struct_sync", "binding_1",
                          "{out->buf", "out_ptr}", "$")]]);
    extern "C" void update_handles(
        Handles* io [[clang::annotate("sandbox", "inout_ptr")]]
        [[clang::annotate("sandbox", "struct_sync", "binding_2",
                          "{io->buf", "inout_ptr}", "$")]]);
    extern "C" void read_handle(
        Handle* out [[clang::annotate("sandbox", "out_ptr")]]
        [[clang::annotate("sandbox", "struct_sync", "binding_3",
                          "{out->buf", "out_ptr}", "$")]]);
  )";
  set_input_file("opaque_array_out.cc");
  EXPECT_THAT(ConvertSnippetToIR(kCode, "read_handles", annotations),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("SANDBOX_OPAQUE_PTR field 'handles'"),
                             HasSubstr("cannot be zeroed"))));
  // An `inout_ptr` struct passes the caller's values on purpose.
  set_input_file("opaque_array_inout.cc");
  EXPECT_THAT(ConvertSnippetToIR(kCode, "update_handles", annotations), IsOk());
  // Generated code can name this field, so it zeroes it.
  set_input_file("opaque_named_out.cc");
  SAPI_ASSERT_OK_AND_ASSIGN(
      const Function func,
      ConvertSnippetToIR(kCode, "read_handle", annotations));
  ASSERT_EQ(func.parameters.size(), 1);
  const auto* sync_param = func.parameters[0].As<StructSyncParam>();
  ASSERT_NE(sync_param, nullptr);
  EXPECT_THAT(sync_param->sandbox_opaque_paths,
              ::testing::ElementsAre("handle"));
}

TEST_F(IrConvertTest, UnionSoundnessAndAnonymousNestedRecordValidation) {
  // Union with SANDBOX_OPAQUE_PTR + scalar arm is safe (raw untrusted bytes).
  RecordAnnotations safe_union{
      .name = "SafeTokenUnion",
      .member_annotations =
          {
              DataMemberAnnotations{
                  .name = "remote_handle",
                  .ptr_dir = PointerDir::kSandboxOpaque,
              },
          },
  };
  set_input_file("safe_union.cc");
  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    union SafeTokenUnion {
      void* remote_handle;
      unsigned long id;
    };
    extern "C" void pass_union(
        SafeTokenUnion* u [[clang::annotate("sandbox", "inout_ptr")]]);
  )",
                         "pass_union", {{"SafeTokenUnion", safe_union}}),
      IsOk());

  // Union with sized buffer arm is rejected in ParseRecordAnnotations.
  set_input_file("bad_synced_union.cc");
  EXPECT_THAT(ConvertSnippetToIR(R"(
    union BadSyncedUnion {
      int* ptr;
      unsigned long len;
    };
    inline void sandbox_annotation_1() {
      union BadSyncedUnion {
        int* ptr [[clang::annotate("sandbox", "elem_sized_by", "len")]];
        unsigned long len;
      };
    }
    extern "C" void use_bad_union(
        BadSyncedUnion* u [[clang::annotate("sandbox", "inout_ptr")]]);
  )",
                                 "use_bad_union"),
              StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("union")));

  // Union with unannotated raw pointer arm is rejected even under shallow sync.
  set_input_file("raw_ptr_union.cc");
  EXPECT_THAT(ConvertSnippetToIR(R"(
    union RawPtrUnion {
      int* ptr;
      int val;
    };
    extern "C" void shallow_bad_union(
        RawPtrUnion* u [[clang::annotate("sandbox", "inout_ptr")]]
                       [[clang::annotate("sandbox", "shallow_struct_sync")]]);
  )",
                                 "shallow_bad_union"),
              StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("union")));

  // Anonymous nested struct/union with sandbox annotations is rejected.
  set_input_file("anon_nested.cc");
  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    struct HasAnon {
      int len;
      struct {
        int* ptr;
      };
    };
    inline void sandbox_annotation_1() {
      struct HasAnon {
        int len;
        struct {
          int* ptr [[clang::annotate("sandbox", "elem_sized_by", "len")]];
        };
      };
    }
    extern "C" void use_anon(
        HasAnon* h [[clang::annotate("sandbox", "inout_ptr")]]);
  )",
                         "use_anon"),
      StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("anonymous")));
}

TEST_F(IrConvertTest, LookupRecordAnnotationsUsesQualifiedNameOnly) {
  RecordAnnotations ns1_ann{
      .name = "ns1::Box",
      .member_annotations =
          {
              DataMemberAnnotations{
                  .name = "ptr",
                  .ptr_dir = PointerDir::kSandboxOpaque,
              },
          },
  };

  // `ns1::Box` matches `"ns1::Box"`, whereas `ns2::Box` does NOT inherit
  // `ns1::Box`'s annotations and is rejected for having an unannotated pointer.
  set_input_file("ns_ok.cc");
  EXPECT_THAT(ConvertSnippetToIR(R"(
    namespace ns1 { struct Box { void* ptr; }; }
    namespace ns2 { struct Box { void* ptr; }; }
    extern "C" void ok_ns1(
        ns1::Box* b [[clang::annotate("sandbox", "inout_ptr")]]);
  )",
                                 "ok_ns1", {{"ns1::Box", ns1_ann}}),
              IsOk());

  set_input_file("ns_bad.cc");
  EXPECT_THAT(ConvertSnippetToIR(R"(
    namespace ns1 { struct Box { void* ptr; }; }
    namespace ns2 { struct Box { void* ptr; }; }
    extern "C" void bad_ns2(
        ns2::Box* b [[clang::annotate("sandbox", "inout_ptr")]]);
  )",
                                 "bad_ns2", {{"ns1::Box", ns1_ann}}),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST_F(IrConvertTest, AnnotateStructInNamespaceAppliesToQualifiedRecordOnly) {
  // The shadow declaration in `ns1` registers its annotations as `ns1::Box`.
  // `ns2::Box` has the same unqualified name, but does not get them.
  set_input_file("ns_annotate_struct.cc");
  EXPECT_THAT(ConvertSnippetToIR(R"(
    namespace ns1 {
    struct Box { void* ptr; };
    inline void sandbox_annotation_1() {
      struct Box {
        void* ptr [[clang::annotate("sandbox", "sandbox_opaque_ptr")]];
      };
    }
    }  // namespace ns1
    namespace ns2 { struct Box { void* ptr; }; }
    extern "C" void use_ns1(
        ns1::Box* b [[clang::annotate("sandbox", "inout_ptr")]]);
    extern "C" void use_ns2(
        ns2::Box* b [[clang::annotate("sandbox", "inout_ptr")]]);
  )",
                                 "use_ns1"),
              IsOk());
  EXPECT_THAT(ConvertSnippetToIR("", "use_ns2"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("field ptr of 'ns2::Box'")));
}

TEST_F(IrConvertTest, AnonymousMemberCheckAppliesToShadowDeclarationOnly) {
  // The real struct has an anonymous union with a plain callback typedef. A
  // shadow that omits the union can annotate an unrelated field.
  set_input_file("anon_member_omitted.cc");
  EXPECT_THAT(ConvertSnippetToIR(R"(
    typedef void (*event_cb)(int);
    struct Session {
      void* handle;
      union {
        event_cb on_event;
        long raw;
      };
    };
    inline void sandbox_annotation_1() {
      struct Session {
        void* handle [[clang::annotate("sandbox", "sandbox_opaque_ptr")]];
      };
    }
    extern "C" void close_session(
        Session* s [[clang::annotate("sandbox", "sandbox_opaque_ptr")]]);
  )",
                                 "close_session"),
              IsOk());

  // A shadow that keeps the union is rejected: like a named field, the field
  // with the callback typedef asks for a callback, but the generator does not
  // translate callbacks inside anonymous members.
  set_input_file("anon_member_kept.cc");
  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    typedef void (*event_cb)(int);
    struct Session {
      void* handle;
      union {
        event_cb on_event;
        long raw;
      };
    };
    inline void sandbox_annotation_1() {
      struct Session {
        void* handle [[clang::annotate("sandbox", "sandbox_opaque_ptr")]];
        union {
          event_cb on_event;
          long raw;
        };
      };
    }
    extern "C" void close_session(
        Session* s [[clang::annotate("sandbox", "sandbox_opaque_ptr")]]);
  )",
                         "close_session"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("anonymous struct or union member 'on_event'")));
}

TEST_F(IrConvertTest, RejectsUnsupportedBuiltinTypesAndExcessLoweredRpcArgs) {
  set_input_file("builtin_i128.cc");
  EXPECT_THAT(ConvertSnippetToIR(R"(
    extern "C" void pass_i128(__int128 x);
  )",
                                 "pass_i128"),
              StatusIs(absl::StatusCode::kInvalidArgument));

  set_input_file("builtin_complex.cc");
  EXPECT_THAT(ConvertSnippetToIR(R"(
    extern "C" void pass_complex(_Complex double z);
  )",
                                 "pass_complex"),
              StatusIs(absl::StatusCode::kInvalidArgument));

  // ValidateAndLinkLibraryIR accepts at most FuncCall::kArgsMax lowered RPC
  // arguments. A non-void return value uses one of them.
  constexpr size_t kMaxArgs = FuncCall::kArgsMax;
  auto int_params = [](size_t count) {
    std::string params;
    for (size_t i = 0; i < count; ++i) {
      absl::StrAppend(&params, i == 0 ? "" : ", ", "int a", i);
    }
    return params;
  };
  auto validate = [&](absl::string_view code,
                      absl::string_view name) -> absl::Status {
    absl::StatusOr<Function> func = ConvertSnippetToIR(code, name);
    if (!func.ok()) {
      return func.status();
    }
    Library lib{.name = "L", .functions = {*std::move(func)}};
    return ValidateAndLinkLibraryIR(lib);
  };
  set_input_file("rpc_arg_limit.cc");
  EXPECT_THAT(
      validate(
          absl::StrCat(
              "extern \"C\" void void_at_limit(", int_params(kMaxArgs), ");\n",
              "extern \"C\" int int_at_limit(", int_params(kMaxArgs - 1),
              ");\n", "extern \"C\" void void_over_limit(",
              int_params(kMaxArgs + 1), ");\n",
              "extern \"C\" int int_over_limit(", int_params(kMaxArgs), ");\n"),
          "void_at_limit"),
      IsOk());
  EXPECT_THAT(validate("", "int_at_limit"), IsOk());
  const std::string over_limit =
      absl::StrCat("lowers to ", kMaxArgs + 1, " RPC arguments");
  EXPECT_THAT(
      validate("", "void_over_limit"),
      StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr(over_limit)));
  EXPECT_THAT(
      validate("", "int_over_limit"),
      StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr(over_limit)));

  // A `std::string_view` lowers to two RPC arguments, so kArgsMax / 2 + 1 of
  // them exceed the limit.
  Function many_views{.name = "too_many_views"};
  for (size_t i = 0; i < kMaxArgs / 2 + 1; ++i) {
    many_views.parameters.push_back(Parameter{
        .name = absl::StrCat("s", i),
        .type = TypeInfo{.kind = TypeKind::kString,
                         .canonical_name = "std::string_view"},
        .payload = CppStringParam{.form = CppStringParam::Form::kView},
    });
  }
  Library lib_views{.name = "L", .functions = {many_views}};
  EXPECT_THAT(
      ValidateAndLinkLibraryIR(lib_views),
      StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("RPC argument")));
}

TEST(IrTest, ValidateSkipsRpcArgLimitForFunctionsWithSandboxeeThunk) {
  // SANDBOX_HOST_THUNK and SANDBOX_SANDBOXEE_THUNK replace the generated RPC
  // wrappers, so the wrapped function can take more than FuncCall::kArgsMax
  // arguments.
  constexpr size_t kMaxArgs = FuncCall::kArgsMax;
  Function wide{.name = "wide"};
  for (size_t i = 0; i < kMaxArgs + 1; ++i) {
    wide.parameters.push_back(Parameter{
        .name = absl::StrCat("a", i),
        .type = TypeInfo{.kind = TypeKind::kScalar, .canonical_name = "int"},
        .payload = ScalarParam{},
    });
  }
  Library plain{.name = "L", .functions = {wide}};
  EXPECT_THAT(
      ValidateAndLinkLibraryIR(plain),
      StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("RPC arguments")));

  wide.host_thunk = ThunkOverride{.function_name = "wide_host"};
  wide.sandboxee_thunk = ThunkOverride{.function_name = "wide_sandbox"};
  Library thunked{.name = "L", .functions = {wide}};
  EXPECT_THAT(ValidateAndLinkLibraryIR(thunked), IsOk());
}

TEST_F(IrConvertTest, ValidatesAliasPtrAndAliasCallbackReturnSoundness) {
  // Regular parameter cannot carry SANDBOX_ALIAS_PTR.
  set_input_file("alias_param.cc");
  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    extern "C" void alias_on_param(
        char* a [[clang::annotate("sandbox", "inout_ptr")]],
        char* b [[clang::annotate("sandbox", "out_ptr")]]
                [[clang::annotate("sandbox", "alias_ptr", "a")]]);
  )",
                         "alias_on_param"),
      StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("alias_ptr")));

  // AliasHostPtr rejects const-widening (`const char*` param -> `char*` ret).
  set_input_file("alias_const_widen.cc");
  SAPI_ASSERT_OK_AND_ASSIGN(const Function const_widen_fn,
                            ConvertSnippetToIR(R"(
    extern "C"
    [[clang::annotate("sandbox", "alias_ptr", "src")]]
    char* strip_const(const char* src [[clang::annotate("sandbox", "in_ptr")]]
                      [[clang::annotate("sandbox", "null_terminated")]]);
  )",
                                               "strip_const"));
  Library lib_const{.name = "L", .functions = {const_widen_fn}};
  EXPECT_THAT(ValidateAndLinkLibraryIR(lib_const),
              StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("const")));

  // AliasHostPtr rejects aliasing an OpaquePointerParam.
  set_input_file("alias_opaque.cc");
  SAPI_ASSERT_OK_AND_ASSIGN(const Function opaque_alias_fn,
                            ConvertSnippetToIR(R"(
    extern "C"
    [[clang::annotate("sandbox", "alias_ptr", "tok")]]
    int* alias_opaque(
        void* tok [[clang::annotate("sandbox", "sandbox_opaque_ptr")]]);
  )",
                                               "alias_opaque"));
  Library lib_opaque{.name = "L", .functions = {opaque_alias_fn}};
  EXPECT_THAT(ValidateAndLinkLibraryIR(lib_opaque),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("synchronized buffer or struct parameter")));

  // AliasCallbackReturn rejects incompatible pointee types (`BigStruct*`
  // aliasing a callback returning `char*`).
  set_input_file("alias_cb_mismatch.cc");
  SAPI_ASSERT_OK_AND_ASSIGN(const Function bad_cb_alias_fn,
                            ConvertSnippetToIR(R"(
    struct BigStruct { long a[8]; };
    [[clang::annotate("sandbox", "lifetime_outer_call")]]
    [[clang::annotate("sandbox", "byte_sized_by", "sz")]]
    typedef char* (*alloc_cb_t)(unsigned long sz);

    extern "C"
    [[clang::annotate("sandbox", "alias_callback_return", "alloc_cb")]]
    BigStruct* bad_cb_alias(alloc_cb_t alloc_cb);
  )",
                                               "bad_cb_alias"));
  Library lib_cb{.name = "L", .functions = {bad_cb_alias_fn}};
  EXPECT_THAT(
      ValidateAndLinkLibraryIR(lib_cb),
      StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("pointee")));
}

TEST_F(IrConvertTest, AliasPtrAcceptsByteLikeAndVoidPointeeAliases) {
  // A byte-like return pointer can alias a `void*` or another byte-like buffer.
  // Other pointee types must match.
  set_input_file("alias_byte_like.cc");
  SAPI_ASSERT_OK_AND_ASSIGN(const Function from_void,
                            ConvertSnippetToIR(R"(
    extern "C" [[clang::annotate("sandbox", "alias_ptr", "buf")]]
    char* from_void(void* buf [[clang::annotate("sandbox", "inout_ptr")]]
                    [[clang::annotate("sandbox", "byte_sized_by", "n")]],
                    unsigned long n);
    extern "C" [[clang::annotate("sandbox", "alias_ptr", "buf")]]
    char* from_uchar(unsigned char* buf [[clang::annotate("sandbox", "inout_ptr")]]
                     [[clang::annotate("sandbox", "elem_sized_by", "n")]],
                     unsigned long n);
    extern "C" [[clang::annotate("sandbox", "alias_ptr", "buf")]]
    int* from_char(char* buf [[clang::annotate("sandbox", "inout_ptr")]]
                   [[clang::annotate("sandbox", "elem_sized_by", "n")]],
                   unsigned long n);
  )",
                                               "from_void"));
  SAPI_ASSERT_OK_AND_ASSIGN(const Function from_uchar,
                            ConvertSnippetToIR("", "from_uchar"));
  SAPI_ASSERT_OK_AND_ASSIGN(const Function from_char,
                            ConvertSnippetToIR("", "from_char"));
  Library byte_like{.name = "L", .functions = {from_void, from_uchar}};
  EXPECT_THAT(ValidateAndLinkLibraryIR(byte_like), IsOk());
  Library mismatch{.name = "L", .functions = {from_char}};
  EXPECT_THAT(ValidateAndLinkLibraryIR(mismatch),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("return pointee 'int' is incompatible with "
                                 "parameter buf pointee 'char'")));
}

TEST_F(IrConvertTest, RejectsNestedStructCallbackFieldsInsideUnions) {
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  RecordAnnotations hooks_ann{.name = "Hooks"};
  hooks_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "cb",
      .callback_typedef = "adder",
  });
  record_annotations["Hooks"] = std::move(hooks_ann);

  RecordAnnotations outer_ann{.name = "OuterWithUnion"};
  outer_ann.member_annotations.push_back(DataMemberAnnotations{
      .name = "buf",
      .size_type = ElemSizedBy{"len"},
  });
  record_annotations["OuterWithUnion"] = std::move(outer_ann);

  const absl::flat_hash_map<std::string, CallbackTypedef> typedefs = {
      {"adder",
       CallbackTypedef{
           .name = "adder",
           .canonical_type = "int (int, int)",
           .params = {{.name = "a"}, {.name = "b"}},
       }},
  };

  // Direct pointer to a union whose arm is a struct with a callback typedef.
  set_input_file("union_nested_cb_direct.cc");
  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    struct Hooks {
      int (*cb)(int, int);
    };
    union PayloadUnion {
      Hooks hooks;
      unsigned long raw;
    };
    extern "C" void pass_union_cb(
        PayloadUnion* u [[clang::annotate("sandbox", "inout_ptr")]]);
  )",
                         "pass_union_cb", record_annotations, typedefs),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("callback fields in unions are not supported")));

  // Inferred `struct_sync` on a struct containing a union arm with a callback.
  set_input_file("union_nested_cb_inferred.cc");
  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    struct Hooks {
      int (*cb)(int, int);
    };
    union PayloadUnion {
      Hooks hooks;
      unsigned long raw;
    };
    struct OuterWithUnion {
      int* buf;
      int len;
      PayloadUnion u;
    };
    extern "C" void pass_outer_inferred(
        OuterWithUnion* o [[clang::annotate("sandbox", "inout_ptr")]]);
  )",
                         "pass_outer_inferred", record_annotations, typedefs),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("callback fields in unions are not supported")));

  // Explicit `struct_sync` skips `IsDeeplyTriviallyCopyableType`, exercising
  // `collect_callbacks` propagation into a nested struct inside a named union.
  set_input_file("union_nested_cb_explicit.cc");
  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    struct Hooks {
      int (*cb)(int, int);
    };
    union PayloadUnion {
      Hooks hooks;
      unsigned long raw;
    };
    struct OuterWithUnion {
      int* buf;
      int len;
      PayloadUnion u;
    };
    extern "C" void pass_outer_explicit(
        OuterWithUnion* o [[clang::annotate("sandbox", "inout_ptr")]]
                          [[clang::annotate("sandbox", "struct_sync", "L1",
                                            "{o->buf", "inout_ptr}")]]);
  )",
                         "pass_outer_explicit", record_annotations, typedefs),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("callback fields in unions are not supported")));

  // `shallow_struct_sync` with an anonymous union containing `Hooks`.
  set_input_file("union_nested_cb_anon.cc");
  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    struct Hooks {
      int (*cb)(int, int);
    };
    struct AnonUnionOuter {
      union {
        Hooks hooks;
        unsigned long raw;
      };
    };
    extern "C" void pass_anon_union_shallow(
        AnonUnionOuter* o [[clang::annotate("sandbox", "inout_ptr")]]
                          [[clang::annotate("sandbox", "shallow_struct_sync")]]);
  )",
                         "pass_anon_union_shallow", record_annotations,
                         typedefs),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("callback fields in unions are not supported")));
}

TEST_F(IrConvertTest, ValidatesStructSyncTargetsAndShadowRecordTags) {
  // SANDBOX_STRUCT_SYNC directly on a union pointer.
  set_input_file("struct_sync_union_param.cc");
  EXPECT_THAT(ConvertSnippetToIR(R"(
    union Packet {
      char* text;
      long raw;
    };
    extern "C" void sync_union(
        Packet* p [[clang::annotate("sandbox", "inout_ptr")]]
                  [[clang::annotate("sandbox", "struct_sync", "L1",
                                    "{p->text", "inout_ptr}", "$")]]);
  )",
                                 "sync_union"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("struct_sync annotation should only be used "
                                 "for pointers to structs")));

  // A struct_sync member must be a data pointer, not a scalar or a function
  // pointer.
  set_input_file("struct_sync_non_data_ptr.cc");
  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct Job {
      int count;
      void (*done)(int);
    };
    extern "C" void sync_scalar(
        Job* j [[clang::annotate("sandbox", "inout_ptr")]]
               [[clang::annotate("sandbox", "struct_sync", "L1",
                                 "{j->count", "inout_ptr}", "$")]]);
    extern "C" void sync_fn_ptr(
        Job* j [[clang::annotate("sandbox", "inout_ptr")]]
               [[clang::annotate("sandbox", "struct_sync", "L1",
                                 "{j->done", "inout_ptr}", "$")]]);
  )",
                                 "sync_scalar"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("member 'count' of 'Job' must be a data "
                                 "pointer")));
  EXPECT_THAT(ConvertSnippetToIR("", "sync_fn_ptr"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("member 'done' of 'Job' must be a data "
                                 "pointer")));

  // A struct_sync group with lifetime_malloc and no direction is out_ptr.
  set_input_file("struct_sync_malloc_implies_out.cc");
  SAPI_ASSERT_OK_AND_ASSIGN(const Function fill,
                            ConvertSnippetToIR(R"(
    struct Blob {
      char* data;
      unsigned long len;
    };
    inline void sandbox_annotation_1() {
      struct Blob {
        char* data [[clang::annotate("sandbox", "elem_sized_by", "len")]];
        unsigned long len;
      };
    }
    extern "C" void fill_blob(
        Blob* b [[clang::annotate("sandbox", "out_ptr")]]
                [[clang::annotate("sandbox", "struct_sync", "L1",
                                  "{b->data", "lifetime_malloc}", "$")]]);
  )",
                                               "fill_blob"));
  ASSERT_EQ(fill.parameters.size(), 1);
  const auto* sync = fill.parameters[0].As<StructSyncParam>();
  ASSERT_NE(sync, nullptr);
  ASSERT_EQ(sync->members.size(), 1);
  EXPECT_EQ(sync->members[0].direction, PointerDir::kOut);
  EXPECT_TRUE(
      std::holds_alternative<lifetime::Malloc>(sync->members[0].lifetime));

  // The shadow declaration and the real record must agree on union vs struct.
  set_input_file("shadow_tag_mismatch.cc");
  EXPECT_THAT(ConvertSnippetToIR(R"(
    struct Token {
      void* handle;
      long id;
    };
    inline void sandbox_annotation_1() {
      union Token {
        void* handle [[clang::annotate("sandbox", "sandbox_opaque_ptr")]];
      };
    }
    extern "C" void use_token(
        Token* t [[clang::annotate("sandbox", "sandbox_opaque_ptr")]]);
  )",
                                 "use_token"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("Tag mismatch for record Token")));
}

TEST_F(IrConvertTest, RejectsStructSyncAccessPathsTraversingNestedUnions) {
  // Direct union member (`o->u.ptr`).
  set_input_file("struct_sync_nested_union.cc");
  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    union NestedUnion {
      int* ptr;
      unsigned long raw;
    };
    struct Outer {
      NestedUnion u;
    };
    extern "C" void sync_union_arm(
        Outer* o [[clang::annotate("sandbox", "inout_ptr")]]
                 [[clang::annotate("sandbox", "struct_sync", "L1",
                                   "{o->u.ptr", "inout_ptr}")]]);
  )",
                         "sync_union_arm"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("field 'u' of 'Outer' is a union; members inside "
                         "unions cannot be synchronized")));

  // Struct nested inside a union member (`o->u.inner.ptr`).
  set_input_file("struct_sync_struct_in_union.cc");
  EXPECT_THAT(
      ConvertSnippetToIR(R"(
    struct InnerSlice {
      int* ptr;
    };
    union NestedUnion {
      InnerSlice inner;
      unsigned long raw;
    };
    struct Outer {
      NestedUnion u;
    };
    extern "C" void sync_struct_in_union(
        Outer* o [[clang::annotate("sandbox", "inout_ptr")]]
                 [[clang::annotate("sandbox", "struct_sync", "L1",
                                   "{o->u.inner.ptr", "inout_ptr}")]]);
  )",
                         "sync_struct_in_union"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("field 'u' of 'Outer' is a union; members inside "
                         "unions cannot be synchronized")));
}

TEST_F(IrConvertTest, ValidateAndLinkRejectsPlaceholderVoidParamWithoutThunk) {
  Function param_placeholder{
      .name = "_ZN5other9target_fnEPi",
      .parameters = {Parameter{
          .name = "raw",
          .type = {.kind = TypeKind::kPointer, .canonical_name = "int *"},
          .payload = VoidParam{},
      }},
  };
  Library param_lib{.name = "MyLib", .functions = {param_placeholder}};
  EXPECT_THAT(ValidateAndLinkLibraryIR(param_lib),
              StatusIs(absl::StatusCode::kInternal,
                       HasSubstr("placeholder VoidParam without a "
                                 "SANDBOX_HOST_THUNK")));

  param_lib.functions[0].host_thunk = ThunkOverride{
      .function_name = "target_fn_host",
      .body = "int target_fn_host(int* raw) { return 0; }",
  };
  EXPECT_THAT(ValidateAndLinkLibraryIR(param_lib), IsOk());

  Function ret_placeholder{
      .name = "_ZN5other9target_fnEv",
      .return_value =
          Parameter{
              .name = "sapi_ret_arg",
              .type = {.kind = TypeKind::kPointer, .canonical_name = "int *"},
              .is_return_value = true,
              .payload = VoidParam{},
          },
  };
  Library ret_lib{.name = "MyLib", .functions = {ret_placeholder}};
  EXPECT_THAT(ValidateAndLinkLibraryIR(ret_lib),
              StatusIs(absl::StatusCode::kInternal,
                       HasSubstr("placeholder VoidParam without a "
                                 "SANDBOX_HOST_THUNK")));
}

TEST_F(IrConvertTest, ValidateAndLinkValidatesExplicitParamsOnHostThunkedFunc) {
  // A host-thunked function may keep `VoidParam` placeholders, but explicit
  // non-placeholder annotations (such as a broken `ElemCount` reference) must
  // still be validated rather than silently ignored.
  Function broken_thunked{
      .name = "target_fn",
      .parameters =
          {
              Parameter{
                  .name = "raw",
                  .type = {.kind = TypeKind::kPointer,
                           .canonical_name = "void *"},
                  .payload = VoidParam{},
              },
              Parameter{
                  .name = "buf",
                  .type = {.kind = TypeKind::kPointer,
                           .canonical_name = "int *",
                           .pointee = std::make_shared<TypeInfo>(TypeInfo{
                               .kind = TypeKind::kScalar,
                               .canonical_name = "int",
                           })},
                  .payload =
                      BufferParam{
                          .direction = PointerDir::kIn,
                          .bounds = bounds::ElemCount{"missing_len"},
                      },
              },
          },
      .host_thunk =
          ThunkOverride{
              .function_name = "target_fn_host",
              .body = "void target_fn_host(void* raw, int* buf) {}",
          },
  };
  Library broken_lib{.name = "MyLib", .functions = {broken_thunked}};
  EXPECT_THAT(
      ValidateAndLinkLibraryIR(broken_lib),
      StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("missing_len")));
}

TEST_F(IrConvertTest,
       UpgradesReturnCallbackTypedefFromHeaderTypedefToAnnotatedTypedef) {
  // `ConvertSnippetToIR` passes the first declaration (`hdr_cb`) directly to
  // `ConvertFunctionToIR`, exercising the rank 1 -> 2 upgrade across
  // redeclarations inside `ConvertFunctionToIR`.
  SAPI_ASSERT_OK_AND_ASSIGN(
      const Function func,
      ConvertSnippetToIR(
          R"cc(
            typedef int (*hdr_cb)(const char* s);
            extern "C" hdr_cb get_handler();

            typedef int (*annotated_cb)(const char* s [[clang::annotate(
                "sandbox", "in_ptr")]] [[clang::annotate("sandbox",
                                                         "null_terminated")]]);
            extern "C" annotated_cb get_handler();
          )cc",
          "get_handler"));
  ASSERT_TRUE(func.return_value.has_value());
  ASSERT_TRUE(func.return_value->Is<SandboxeeCallbackParam>());
  EXPECT_EQ(func.return_value->As<SandboxeeCallbackParam>()->typedef_name,
            "annotated_cb");
}

TEST(IrValidationTest, RejectsDeepOrCallbackStructSyncInCallbacksAndInvokers) {
  auto make_struct_ptr_param = [](StructSyncParam sync) {
    return Parameter{
        .name = "pkt",
        .type =
            TypeInfo{
                .kind = TypeKind::kPointer,
                .canonical_name = "struct Packet *",
                .pointee = std::make_shared<TypeInfo>(TypeInfo{
                    .kind = TypeKind::kStruct,
                    .canonical_name = "struct Packet",
                }),
            },
        .payload = std::move(sync),
    };
  };

  StructSyncParam deep_sync{
      .direction = PointerDir::kIn,
      .members = {StructMemberSync{.member_name = "buf",
                                   .parent_prefix = "pkt->",
                                   .direction = PointerDir::kIn}},
  };
  StructSyncParam callback_sync{
      .direction = PointerDir::kIn,
      .callbacks = {StructCallbackField{.member_name = "fn",
                                        .typedef_name = "my_cb"}},
  };
  StructSyncParam shallow_sync{
      .direction = PointerDir::kIn,
      .is_shallow = true,
  };

  // Callback parameter with deeply synced members or callback fields is
  // rejected; shallow sync is accepted.
  for (const StructSyncParam& bad : {deep_sync, callback_sync}) {
    Library lib{
        .name = "MyLib",
        .functions =
            {
                Function{
                    .name = "run_cb",
                    .parameters =
                        {
                            Parameter{
                                .name = "cb",
                                .type = {.kind = TypeKind::kCallback,
                                         .canonical_name =
                                             "void (*)(struct Packet *)"},
                                .payload =
                                    CallbackParam{
                                        .callback_parameters =
                                            {make_struct_ptr_param(bad)},
                                    },
                            },
                        },
                },
            },
    };
    EXPECT_THAT(
        ValidateAndLinkLibraryIR(lib),
        StatusIs(absl::StatusCode::kInvalidArgument,
                 HasSubstr("deeply synced or callback-bearing struct pointers "
                           "are not supported in callbacks")));
  }

  Library ok_lib{
      .name = "MyLib",
      .functions =
          {
              Function{
                  .name = "run_shallow_cb",
                  .parameters =
                      {
                          Parameter{
                              .name = "cb",
                              .type = {.kind = TypeKind::kCallback,
                                       .canonical_name =
                                           "void (*)(struct Packet *)"},
                              .payload =
                                  CallbackParam{
                                      .callback_parameters =
                                          {make_struct_ptr_param(shallow_sync)},
                                  },
                          },
                      },
              },
          },
  };
  EXPECT_THAT(ValidateAndLinkLibraryIR(ok_lib), IsOk());

  // Callback typedef invoker with deeply synced members is also rejected.
  Library invoker_lib{
      .name = "MyLib",
      .functions =
          {
              Function{
                  .name = InvokerName("packet_cb"),
                  .parameters = {make_struct_ptr_param(deep_sync)},
                  .invoker_for_typedef = "packet_cb",
              },
          },
  };
  EXPECT_THAT(
      ValidateAndLinkLibraryIR(invoker_lib),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("callback typedef packet_cb parameter pkt: deeply "
                         "synced or callback-bearing struct pointers are not "
                         "supported in callbacks")));
}

TEST_F(IrConvertTest, AliasPtrAllowsRedundantOutPtr) {
  for (const auto& [fn_name, decl] :
       std::vector<std::pair<const char*, const char*>>{
           {"alias_ret_out_first",
            R"(
              extern "C" [[clang::annotate("sandbox", "out_ptr")]]
              [[clang::annotate("sandbox", "alias_ptr", "p")]]
              char* alias_ret_out_first(
                  char* p [[clang::annotate("sandbox", "in_ptr")]]);
            )"},
           {"alias_ret_alias_first",
            R"(
              extern "C" [[clang::annotate("sandbox", "alias_ptr", "p")]]
              [[clang::annotate("sandbox", "out_ptr")]]
              char* alias_ret_alias_first(
                  char* p [[clang::annotate("sandbox", "in_ptr")]]);
            )"},
       }) {
    SAPI_ASSERT_OK_AND_ASSIGN(Function fn, ConvertSnippetToIR(decl, fn_name));
    ASSERT_TRUE(fn.return_value.has_value());
    const auto* ret = fn.return_value->As<BufferParam>();
    ASSERT_NE(ret, nullptr);
    EXPECT_EQ(ret->direction, PointerDir::kOut);
    const auto* alias = std::get_if<lifetime::AliasHostPtr>(&ret->lifetime);
    ASSERT_NE(alias, nullptr);
    EXPECT_EQ(alias->host_param_name, "p");
  }
}

TEST_F(IrConvertTest, RejectsInvalidAnnotationsOnNonPointerParamsAndReturns) {
  // Pointer, size, lifetime, and buffer-binding annotations on non-pointers
  // must be rejected rather than silently ignored.
  for (const auto& [fn_name, decl] :
       std::vector<std::pair<const char*, const char*>>{
           {"f_in_ptr",
            R"(
              extern "C" void f_in_ptr(
                  int x [[clang::annotate("sandbox", "in_ptr")]]);
            )"},
           {"f_opaque",
            R"(
              extern "C" void f_opaque(
                  int x [[clang::annotate("sandbox", "sandbox_opaque_ptr")]]);
            )"},
           {"f_sized",
            R"(
              extern "C" void f_sized(
                  int x [[clang::annotate("sandbox", "elem_sized_by", "n")]],
                  int n);
            )"},
           {"f_global",
            R"(
              extern "C" void f_global(
                  int x
                      [[clang::annotate("sandbox",
                                        "lifetime_sandbox_global")]]);
            )"},
           {"f_retain",
            R"(
              extern "C" void f_retain(
                  void* ctx
                      [[clang::annotate("sandbox", "sandbox_opaque_ptr")]],
                  int x
                      [[clang::annotate("sandbox", "elem_sized_by", "4")]]
                      [[clang::annotate("sandbox", "retain_and_bind", "ctx",
                                        "b")]]);
            )"},
           {"f_clear_bindings",
            R"(
              extern "C" void f_clear_bindings(
                  int handle
                      [[clang::annotate("sandbox", "clear_bindings")]]);
            )"},
           {"f_ret_int",
            R"(
              extern "C" [[clang::annotate("sandbox", "out_ptr")]] int
              f_ret_int();
            )"},
       }) {
    EXPECT_THAT(
        ConvertSnippetToIR(decl, fn_name),
        StatusIs(absl::StatusCode::kInvalidArgument,
                 HasSubstr("does not support pointer, size, lifetime, or "
                           "buffer-binding annotations")));
  }

  EXPECT_THAT(
      ConvertSnippetToIR(R"(
        extern "C" [[clang::annotate("sandbox", "out_ptr")]] void f_void();
      )",
                         "f_void"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("void return value does not support pointer, size, "
                         "lifetime, or buffer-binding annotations")));

  // Function-level `bind_data` remains valid on integer and void functions.
  EXPECT_THAT(ConvertSnippetToIR(
                  R"cpp(
                    extern "C"
                        [[clang::annotate("sandbox", "bind_data",
                                          "sapi::lwbox::ContextKey(handle)",
                                          "size_t", "len", "n")]]
                        int init_handle(int handle, unsigned long n);
                  )cpp",
                  "init_handle"),
              IsOk());
  EXPECT_THAT(ConvertSnippetToIR(
                  R"cpp(
                    extern "C"
                        [[clang::annotate("sandbox", "bind_data",
                                          "sapi::lwbox::ContextKey(handle)",
                                          "size_t", "len", "n")]]
                        void init_handle_void(int handle, unsigned long n);
                  )cpp",
                  "init_handle_void"),
              IsOk());
}

TEST_F(IrConvertTest, RejectsInvalidAnnotationsOnCppStringsAndCallbacks) {
  // Non-pointer C++ strings must reject pointer, size, lifetime, and
  // buffer-binding annotations rather than silently ignoring them.
  for (const auto& [fn_name, decl] :
       std::vector<std::pair<const char*, const char*>>{
           {"str_val_out",
            R"(
              void str_val_out(
                  std::string s [[clang::annotate("sandbox", "out_ptr")]]);
            )"},
           {"str_view_opaque",
            R"(
              void str_view_opaque(
                  std::string_view s
                      [[clang::annotate("sandbox", "sandbox_opaque_ptr")]]);
            )"},
           {"str_ref_inout",
            R"(
              void str_ref_inout(
                  std::string& s [[clang::annotate("sandbox", "inout_ptr")]]);
            )"},
           {"str_ref_sized",
            R"(
              void str_ref_sized(
                  std::string& s
                      [[clang::annotate("sandbox", "elem_sized_by", "4")]]);
            )"},
           {"str_const_ref_lifetime",
            R"(
              void str_const_ref_lifetime(
                  const std::string& s
                      [[clang::annotate("sandbox",
                                        "lifetime_sandbox_global")]]);
            )"},
           {"str_ret_out",
            R"(
              [[clang::annotate("sandbox", "out_ptr")]] std::string
              str_ret_out();
            )"},
       }) {
    set_input_file(absl::StrCat(fn_name, ".cc"));
    EXPECT_THAT(
        ConvertSnippetToIR(absl::StrCat(kStdStubs, decl), fn_name),
        StatusIs(absl::StatusCode::kInvalidArgument,
                 HasSubstr("does not support pointer, size, lifetime, or "
                           "buffer-binding annotations")));
  }

  // Pointer C++ strings still allow in/out/inout direction annotations, but
  // reject size, lifetime, struct-sync, buffer-binding, and opaque pointer
  // annotations.
  for (const auto& [fn_name, decl] :
       std::vector<std::pair<const char*, const char*>>{
           {"str_ptr_sized",
            R"(
              void str_ptr_sized(
                  std::string* s [[clang::annotate("sandbox", "inout_ptr")]]
                                 [[clang::annotate("sandbox", "elem_sized_by",
                                                   "4")]]);
            )"},
           {"str_ptr_clear",
            R"(
              void str_ptr_clear(
                  std::string* s [[clang::annotate("sandbox", "inout_ptr")]]
                                 [[clang::annotate("sandbox",
                                                   "clear_bindings")]]);
            )"},
           {"str_ptr_shallow_struct_sync",
            R"(
              void str_ptr_shallow_struct_sync(
                  std::string* s
                      [[clang::annotate("sandbox", "inout_ptr")]]
                      [[clang::annotate("sandbox", "shallow_struct_sync")]]);
            )"},
           {"str_ptr_struct_sync",
            R"(
              void str_ptr_struct_sync(
                  std::string* s
                      [[clang::annotate("sandbox", "inout_ptr")]]
                      [[clang::annotate("sandbox", "struct_sync", "binding_1",
                                        "{s->buf", "in_ptr}", "$")]]);
            )"},
       }) {
    set_input_file(absl::StrCat(fn_name, ".cc"));
    EXPECT_THAT(ConvertSnippetToIR(absl::StrCat(kStdStubs, decl), fn_name),
                StatusIs(absl::StatusCode::kInvalidArgument,
                         HasSubstr("does not support size, lifetime, "
                                   "struct-sync, or buffer-binding "
                                   "annotations")));
  }
  set_input_file("str_ptr_opaque.cc");
  EXPECT_THAT(
      ConvertSnippetToIR(absl::StrCat(kStdStubs, R"(
        void str_ptr_opaque(
            std::string* s
                [[clang::annotate("sandbox", "sandbox_opaque_ptr")]]);
      )"),
                         "str_ptr_opaque"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("does not support opaque pointer annotations")));

  // Function-level `bind_data` remains valid on C++ string-returning functions.
  set_input_file("init_handle_str.cc");
  EXPECT_THAT(ConvertSnippetToIR(
                  absl::StrCat(kStdStubs, R"cpp(
                    [[clang::annotate("sandbox", "bind_data",
                                      "sapi::lwbox::ContextKey(handle)",
                                      "size_t", "len", "n")]]
                    std::string init_handle_str(int handle, unsigned long n);
                  )cpp"),
                  "init_handle_str"),
              IsOk());

  // Opaque pointer annotations on callbacks (both C++ functors and function
  // pointers) are rejected instead of being ignored while emitting trampolines.
  for (const auto& [fn_name, decl] :
       std::vector<std::pair<const char*, const char*>>{
           {"functor_sandbox_opaque",
            R"(
              void functor_sandbox_opaque(
                  std::function<void(int)> cb
                      [[clang::annotate("sandbox", "sandbox_opaque_ptr")]]);
            )"},
           {"functor_ref_host_opaque",
            R"(
              void functor_ref_host_opaque(
                  const std::function<void(int)>& cb
                      [[clang::annotate("sandbox", "host_opaque_ptr")]]);
            )"},
           {"fn_ptr_sandbox_opaque",
            R"(
              extern "C" void fn_ptr_sandbox_opaque(
                  [[clang::annotate("sandbox", "sandbox_opaque_ptr")]] void (
                      *cb)(int));
            )"},
           {"fn_ptr_host_opaque",
            R"(
              extern "C" void fn_ptr_host_opaque(
                  [[clang::annotate("sandbox", "host_opaque_ptr")]] void (
                      *cb)(int));
            )"},
       }) {
    set_input_file(absl::StrCat(fn_name, ".cc"));
    EXPECT_THAT(ConvertSnippetToIR(absl::StrCat(kStdStubs, decl), fn_name),
                StatusIs(absl::StatusCode::kInvalidArgument,
                         HasSubstr("pointer_direction cannot be placed on a "
                                   "callback parameter")));
  }
}
}  // namespace
}  // namespace ir
}  // namespace sapi
