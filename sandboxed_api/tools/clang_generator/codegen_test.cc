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

// Unit tests for the IR code generator.
//
// These tests build ir::Library values directly instead of running the Clang
// frontend, so each one states the exact IR shape it is about. They assert on
// the tokens that carry meaning -- CheckedMultiply, PtrBefore, RetainPointer --
// rather than on whole formatted lines, which is what the golden files in
// tests/testcases already cover.

#include "sandboxed_api/tools/clang_generator/codegen.h"

#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/container/flat_hash_set.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "sandboxed_api/tools/clang_generator/annotations.h"
#include "sandboxed_api/tools/clang_generator/frontend_action_test_util.h"
#include "sandboxed_api/tools/clang_generator/generator.h"
#include "sandboxed_api/tools/clang_generator/ir.h"

namespace sapi {
namespace {

using ::absl_testing::IsOk;
using ::testing::AllOf;
using ::testing::ContainsRegex;
using ::testing::HasSubstr;
using ::testing::Not;

GeneratorOptions TestOptions() {
  GeneratorOptions options;
  options.name = "testlib";
  options.out_file = "testlib_sapi.cc";
  return options;
}

ir::TypeInfo VoidType() {
  return ir::TypeInfo{.kind = ir::TypeKind::kVoid, .canonical_name = "void"};
}

ir::TypeInfo ScalarType(absl::string_view name) {
  return ir::TypeInfo{.kind = ir::TypeKind::kScalar,
                      .canonical_name = std::string(name)};
}

ir::TypeInfo PointerTo(ir::TypeInfo pointee) {
  std::string name = absl::StrCat(pointee.canonical_name, "*");
  return ir::TypeInfo{
      .kind = ir::TypeKind::kPointer,
      .canonical_name = std::move(name),
      .pointee = std::make_shared<ir::TypeInfo>(std::move(pointee)),
  };
}

ir::Parameter ScalarArg(absl::string_view name, absl::string_view type) {
  return ir::Parameter{
      .name = std::string(name),
      .type = ScalarType(type),
      .payload = ir::ScalarParam{},
  };
}

// A buffer parameter of `pointee` elements, sized by `bounds`.
ir::Parameter BufferArg(absl::string_view name, ir::TypeInfo pointee,
                        PointerDir direction, ir::BufferBounds bounds) {
  return ir::Parameter{
      .name = std::string(name),
      .type = PointerTo(std::move(pointee)),
      .payload =
          ir::BufferParam{
              .direction = direction,
              .bounds = std::move(bounds),
          },
  };
}

ir::BufferBounds ElemCount(absl::string_view size_expr) {
  return ir::bounds::ElemCount{.size_expr = std::string(size_expr)};
}

ir::BufferBounds ByteCount(absl::string_view size_expr) {
  return ir::bounds::ByteCount{.size_expr = std::string(size_expr)};
}

ir::Library LibraryWith(ir::Function func) {
  return ir::Library{.name = "testlib", .functions = {std::move(func)}};
}

absl::StatusOr<std::string> HostSrc(ir::Function func) {
  return EmitHostSrc(TestOptions(), LibraryWith(std::move(func)),
                     /*includes=*/{});
}

// void process(char* buf, unsigned long len), with `buf` sized by `len`
// elements.
ir::Function BufferFunction(PointerDir direction) {
  return ir::Function{
      .name = "process",
      .parameters =
          {
              BufferArg("buf", ScalarType("char"), direction, ElemCount("len")),
              ScalarArg("len", "unsigned long"),
          },
  };
}

// ---------------------------------------------------------------------------
// EmitFuncDecl / EmitWrapperDecl
// ---------------------------------------------------------------------------

TEST(EmitFuncDeclTest, EmitsCPrototypeForVoidFunction) {
  std::string out;
  EmitFuncDecl(out, BufferFunction(PointerDir::kOut));
  EXPECT_THAT(out, HasSubstr("void process(char* buf, unsigned long len)"));
}

TEST(EmitFuncDeclTest, SpellsNonVoidReturnType) {
  ir::Function func{
      .name = "count",
      .return_value =
          ir::Parameter{
              .name = "sapi_ret_arg",
              .type = ScalarType("int"),
              .is_return_value = true,
              .payload = ir::ScalarParam{},
          },
  };

  std::string out;
  EmitFuncDecl(out, func);
  EXPECT_THAT(out, HasSubstr("int count("));
}

TEST(EmitWrapperDeclTest, PrefixesTheSandboxeeEntryPoint) {
  std::string out;
  EmitWrapperDecl(out, BufferFunction(PointerDir::kOut));
  EXPECT_THAT(out, HasSubstr("sapi_wrapper_process"));
}

// ---------------------------------------------------------------------------
// EmitHostSrc: buffer marshaling
// ---------------------------------------------------------------------------

TEST(EmitHostSrcTest, ScalarOnlyFunctionMarshalsNothing) {
  ir::Function func{
      .name = "set_level",
      .parameters = {ScalarArg("level", "int")},
  };

  absl::StatusOr<std::string> src = HostSrc(std::move(func));
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(*src, AllOf(HasSubstr("api.sapi_wrapper_set_level(level)"),
                          Not(HasSubstr("sapi::v::Array")),
                          Not(HasSubstr("nullptr :"))));
}

TEST(EmitHostSrcTest, ElementSizedBufferMultipliesWithOverflowCheck) {
  ir::TypeInfo record_type{
      .kind = ir::TypeKind::kStruct,
      .canonical_name = "MyPacket",
  };
  ir::Function func{
      .name = "send_packets",
      .parameters =
          {
              BufferArg("pkts", std::move(record_type), PointerDir::kIn,
                        ElemCount("num_pkts")),
              ScalarArg("num_pkts", "size_t"),
          },
  };

  absl::StatusOr<std::string> src = HostSrc(std::move(func));
  ASSERT_THAT(src, IsOk());
  // All buffer capacities are normalized to byte counts
  // (`sapi::v::Array<char>`), scaling element counts by the element size via
  // `CheckedMultiply`.
  EXPECT_THAT(
      *src,
      AllOf(
          HasSubstr("sapi::v::Array<char> sapi_tmp_pkts"),
          ContainsRegex(
              R"(sandbox->CheckedMultiply\(\s*sizeof\(\*pkts\),\s*\(sapi::lwbox::CheckedToSizeT\(num_pkts\)\)\))"),
          Not(HasSubstr("sapi::v::Array<MyPacket>"))));
}

TEST(EmitHostSrcTest, ByteSizedBufferUsesTheSizeExpressionVerbatim) {
  ir::TypeInfo record_type{
      .kind = ir::TypeKind::kStruct,
      .canonical_name = "MyPacket",
  };
  ir::Function func{
      .name = "send_packet",
      .parameters =
          {
              BufferArg("pkt", std::move(record_type), PointerDir::kOut,
                        ByteCount("pkt_bytes")),
              ScalarArg("pkt_bytes", "size_t"),
          },
  };

  absl::StatusOr<std::string> src = HostSrc(std::move(func));
  ASSERT_THAT(src, IsOk());
  // A byte count is already in bytes; scaling it again by sizeof(MyPacket)
  // would over-allocate.
  EXPECT_THAT(
      *src,
      AllOf(HasSubstr("sapi::v::Array<char> sapi_tmp_pkt"),
            ContainsRegex(
                R"(\(pkt\)\),\s*sapi::lwbox::CheckedToSizeT\(pkt_bytes\)\))"),
            Not(HasSubstr("sapi::v::Array<MyPacket>")),
            Not(HasSubstr("CheckedMultiply(sizeof(*pkt)"))));
}

TEST(EmitHostSrcTest, BufferTransferDirectionFollowsPointerDirection) {
  absl::StatusOr<std::string> in_src = HostSrc(BufferFunction(PointerDir::kIn));
  ASSERT_THAT(in_src, IsOk());
  EXPECT_THAT(*in_src, AllOf(HasSubstr("sapi_tmp_buf.PtrBefore()"),
                             Not(HasSubstr("sapi_tmp_buf.PtrAfter()"))));

  absl::StatusOr<std::string> out_src =
      HostSrc(BufferFunction(PointerDir::kOut));
  ASSERT_THAT(out_src, IsOk());
  EXPECT_THAT(*out_src, AllOf(HasSubstr("sapi_tmp_buf.PtrAfter()"),
                              Not(HasSubstr("sapi_tmp_buf.PtrBefore()"))));

  absl::StatusOr<std::string> inout_src =
      HostSrc(BufferFunction(PointerDir::kInOut));
  ASSERT_THAT(inout_src, IsOk());
  EXPECT_THAT(*inout_src, HasSubstr("sapi_tmp_buf.PtrBoth()"));
}

TEST(EmitHostSrcTest, BufferArgumentIsGuardedAgainstANullHostPointer) {
  absl::StatusOr<std::string> src = HostSrc(BufferFunction(PointerDir::kOut));
  ASSERT_THAT(src, IsOk());
  // A null host pointer has to reach the sandboxee as a null pointer rather
  // than as the address of an empty transfer buffer.
  EXPECT_THAT(*src, HasSubstr("buf == nullptr ? nullptr :"));
}

// ---------------------------------------------------------------------------
// EmitHostSrc: context bindings
// ---------------------------------------------------------------------------

TEST(EmitHostSrcTest, RetainAndBindHandsTheBufferToTheRegistry) {
  ir::Parameter data =
      BufferArg("data", ScalarType("char"), PointerDir::kIn, ByteCount("len"));
  data.As<ir::BufferParam>()->context_bound.retain_and_bind =
      RetainAndBind{.context = "ctx", .binding_name = "payload"};

  ir::Function func{
      .name = "ctx_set_payload",
      .parameters =
          {
              ir::Parameter{
                  .name = "ctx",
                  .type = PointerTo(VoidType()),
                  .payload =
                      ir::OpaquePointerParam{
                          .direction = PointerDir::kSandboxOpaque,
                      },
              },
              std::move(data),
              ScalarArg("len", "unsigned long"),
          },
  };

  absl::StatusOr<std::string> src = HostSrc(std::move(func));
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(*src,
              AllOf(HasSubstr("RetainPointer"), HasSubstr("\"payload\"")));
}

TEST(EmitHostSrcTest, RetainedNullTerminatedStringUsesStrlenPlusOne) {
  ir::Parameter str = BufferArg("label", ScalarType("const char"),
                                PointerDir::kIn, ir::bounds::NullTerminated{});
  str.As<ir::BufferParam>()->context_bound.retain_and_bind =
      RetainAndBind{.context = "ctx", .binding_name = "label"};

  ir::Function func{
      .name = "ctx_set_label",
      .parameters =
          {
              ir::Parameter{
                  .name = "ctx",
                  .type = PointerTo(VoidType()),
                  .payload =
                      ir::OpaquePointerParam{
                          .direction = PointerDir::kSandboxOpaque,
                      },
              },
              std::move(str),
          },
  };

  absl::StatusOr<std::string> src = HostSrc(std::move(func));
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src, AllOf(HasSubstr("strlen(reinterpret_cast<const char*>(label)) + 1"),
                  HasSubstr("RetainPointer")));
}

TEST(EmitHostSrcTest, SizedByBindingSubstitutesDollarReferencesWithGetSize) {
  ir::Function func{
      .name = "ctx_read_frames",
      .parameters =
          {
              ir::Parameter{
                  .name = "ctx",
                  .type = PointerTo(VoidType()),
                  .payload =
                      ir::OpaquePointerParam{
                          .direction = PointerDir::kSandboxOpaque,
                      },
              },
              BufferArg("out_buf", ScalarType("char"), PointerDir::kOut,
                        ir::bounds::SizedByBinding{
                            .context_expr = "ctx",
                            .binding_name = "$frame_size * $channels * 2",
                        }),
              BufferArg("bare_ident_buf", ScalarType("char"), PointerDir::kOut,
                        ir::bounds::SizedByBinding{
                            .context_expr = "ctx",
                            .binding_name = "header_size",
                        }),
              BufferArg("numeric_buf", ScalarType("char"), PointerDir::kOut,
                        ir::bounds::SizedByBinding{
                            .context_expr = "ctx",
                            .binding_name = "64",
                        }),
          },
  };

  absl::StatusOr<std::string> src = HostSrc(std::move(func));
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          ContainsRegex(
              R"(sapi::lwbox::CheckedMultiply\(\s*sapi::lwbox::CheckedMultiply\(\s*sapi::lwbox::ContextBindingRegistry::Instance\(\)->GetSize\(\s*\*sandbox,\s*ctx,\s*"frame_size"\),\s*sapi::lwbox::ContextBindingRegistry::Instance\(\)->GetSize\(\s*\*sandbox,\s*ctx,\s*"channels"\)\),\s*2\))"),
          ContainsRegex(
              R"(ContextBindingRegistry::Instance\(\)->GetSize\(\s*\*sandbox,\s*ctx,\s*"header_size"\))"),
          Not(HasSubstr("\"64\""))));
}

TEST(EmitHostSrcTest, ClearBindingsReleasesTheContext) {
  ir::Function func{
      .name = "ctx_destroy",
      .parameters =
          {
              ir::Parameter{
                  .name = "ctx",
                  .type = PointerTo(VoidType()),
                  .payload =
                      ir::OpaquePointerParam{
                          .direction = PointerDir::kSandboxOpaque,
                      },
              },
          },
  };
  func.parameters[0]
      .As<ir::OpaquePointerParam>()
      ->context_bound.clear_bindings = true;

  absl::StatusOr<std::string> src = HostSrc(std::move(func));
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(*src, HasSubstr("ClearBindings"));
}

TEST(EmitHostSrcTest,
     StructMemberSizedByBindingPinsContextAndValidatesPostCallCapacity) {
  ir::Parameter slice_param{
      .name = "slice",
      .type = PointerTo(ir::TypeInfo{
          .kind = ir::TypeKind::kStruct,
          .canonical_name = "MatrixSlice",
      }),
      .payload =
          ir::StructSyncParam{
              .direction = PointerDir::kInOut,
              .members =
                  {
                      ir::StructMemberSync{
                          .member_name = "cells",
                          .parent_prefix = "slice->",
                          .direction = PointerDir::kInOut,
                          .bounds =
                              ir::bounds::SizedByBinding{
                                  .context_expr =
                                      "sapi::lwbox::CompositeKey(slice->ncid, "
                                      "slice->varid)",
                                  .binding_name = "slice->rows * $cols",
                                  .is_elem_sized = true,
                              },
                      },
                  },
          },
  };
  ir::Parameter table_param{
      .name = "table",
      .type = PointerTo(ir::TypeInfo{
          .kind = ir::TypeKind::kStruct,
          .canonical_name = "const MatrixSlice",
          .is_const = true,
      }),
      .payload =
          ir::StructSyncParam{
              .direction = PointerDir::kIn,
              .members =
                  {
                      ir::StructMemberSync{
                          .member_name = "cells",
                          .parent_prefix = "table->",
                          .direction = PointerDir::kIn,
                          .bounds =
                              ir::bounds::SizedByBinding{
                                  .context_expr = "sapi::lwbox::CompositeKey("
                                                  "table[sapi_i].ncid, "
                                                  "table[sapi_i].varid)",
                                  .binding_name = "$cols",
                                  .is_elem_sized = true,
                              },
                      },
                  },
              .array_bounds = ir::bounds::NullTerminated{},
          },
  };

  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "sync_matrix_slices",
      .parameters = {std::move(slice_param), std::move(table_param)},
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          ContainsRegex(
              R"(sapi_member_ctx_slice_cells\s*=\s*sapi::lwbox::CompositeKey\(\s*slice->ncid,\s*slice->varid\))"),
          ContainsRegex(
              R"(GetSize\(\s*(\*sandbox,\s*)?sapi_member_ctx_slice_cells,\s*"cols"\))"),
          // Neither the pre-call nor the post-call lookup reads the handle
          // fields of the written-back struct.
          Not(ContainsRegex(
              R"(GetSize\(\s*(\*sandbox,\s*)?sapi::lwbox::CompositeKey\(\s*slice->)")),
          HasSubstr("sapi_post_member_size_slice_cells > "
                    "sapi_member_size_slice_cells"),
          ContainsRegex(
              R"(CheckedMultiply\(\s*sizeof\(\*\(table\[sapi_i\]\.cells\)\))"),
          ContainsRegex(
              R"(GetSize\(\s*(\*sandbox,\s*)?sapi::lwbox::CompositeKey\(\s*table\[sapi_i\]\.ncid,\s*table\[sapi_i\]\.varid\),\s*"cols"\))")));
}

TEST(EmitHostSrcTest, BindSizeExpressionUsesCheckedArithmetic) {
  // The bound size expression reads `*ndims`, which the sandboxee writes. A
  // negative value must not wrap around to a large `size_t`.
  ir::Function func{
      .name = "get_ndims",
      .parameters =
          {
              ir::Parameter{
                  .name = "ctx",
                  .type = PointerTo(VoidType()),
                  .payload =
                      ir::OpaquePointerParam{
                          .direction = PointerDir::kSandboxOpaque,
                      },
              },
              BufferArg("ndims", ScalarType("int"), PointerDir::kOut,
                        ir::bounds::Singleton{}),
          },
      .context_bound =
          ContextBoundAnnotations{
              .bind_data = {BindData{
                  .context = "ctx",
                  .binding_name = "ndims",
                  .host_computable_expr = "ndims == nullptr ? 0 : *ndims",
              }},
          },
  };
  absl::StatusOr<std::string> src = HostSrc(std::move(func));
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      ContainsRegex(
          R"(BindSize\(\s*(\*sandbox,\s*)?ctx,\s*"ndims",\s*\(ndims\s*==\s*nullptr\s*\?\s*0\s*:\s*sapi::lwbox::CheckedToSizeT\(\*ndims\)\)\))"));
}

TEST(EmitHostSrcTest, ElemSizedByBindingReturnScalesBoundCountByPointeeSize) {
  ir::BufferParam copy_bound_ret{
      .direction = PointerDir::kOut,
      .bounds =
          ir::bounds::SizedByBinding{
              .context_expr = "ctx",
              .binding_name = "$count",
              .is_elem_sized = true,
          },
  };
  ir::BufferParam malloc_ret = copy_bound_ret;
  copy_bound_ret.context_bound.copy_from_and_bind =
      CopyFromAndBindOutPtr{.context = "ctx", .binding_name = "samples"};
  malloc_ret.lifetime = ir::lifetime::Malloc{};

  // Both host copies of the returned array hold `$count` elements, not bytes.
  for (const ir::BufferParam& ret : {copy_bound_ret, malloc_ret}) {
    absl::StatusOr<std::string> src = HostSrc(ir::Function{
        .name = "get_samples",
        .return_value =
            ir::Parameter{
                .name = "sapi_ret_arg",
                .type = PointerTo(ScalarType("int")),
                .is_return_value = true,
                .payload = ret,
            },
        .parameters =
            {
                ir::Parameter{
                    .name = "ctx",
                    .type = PointerTo(VoidType()),
                    .payload =
                        ir::OpaquePointerParam{
                            .direction = PointerDir::kSandboxOpaque,
                        },
                },
            },
    });
    ASSERT_THAT(src, IsOk());
    EXPECT_THAT(
        *src,
        ContainsRegex(
            R"(CheckedMultiply\(\s*sizeof\(\*sapi_returned_sb_ptr\),\s*\([^;]*GetSize\(\s*(\*sandbox,\s*)?ctx,\s*"count"\))"));
  }
}

TEST(EmitHostSrcTest, RuntimeHeaderIsIncludedInHostOnly) {
  constexpr absl::string_view kRuntimeInclude =
      R"(#include "sandboxed_api/lwbox/runtime/lwbox_runtime.h")";

  absl::StatusOr<std::string> host = HostSrc(BufferFunction(PointerDir::kOut));
  ASSERT_THAT(host, IsOk());
  EXPECT_THAT(*host, HasSubstr(kRuntimeInclude));

  absl::StatusOr<std::string> sandboxee_hdr = EmitSandboxeeHdr(
      TestOptions(), LibraryWith(BufferFunction(PointerDir::kOut)),
      /*includes=*/{});
  ASSERT_THAT(sandboxee_hdr, IsOk());
  EXPECT_THAT(*sandboxee_hdr, Not(HasSubstr("lwbox_runtime.h")));

  absl::StatusOr<std::string> sandboxee_src = EmitSandboxeeSrc(
      TestOptions(), LibraryWith(BufferFunction(PointerDir::kOut)),
      /*includes=*/{});
  ASSERT_THAT(sandboxee_src, IsOk());
  EXPECT_THAT(*sandboxee_src, Not(HasSubstr("lwbox_runtime.h")));
}

// ---------------------------------------------------------------------------
// Thunks and sandboxee-side emission
// ---------------------------------------------------------------------------

TEST(EmitHostSrcTest, HostThunkBodyReplacesGeneratedMarshaling) {
  ir::Function func = BufferFunction(PointerDir::kOut);
  func.host_thunk = ir::ThunkOverride{
      .function_name = "process",
      .body = "{ custom_host_thunk_body(); }",
      .declaration = "void process(char* buf, unsigned long len)",
  };

  absl::StatusOr<std::string> src = HostSrc(std::move(func));
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(*src, AllOf(HasSubstr("custom_host_thunk_body()"),
                          Not(HasSubstr("sapi_tmp_buf"))));
}

TEST(EmitSandboxeeTest, SandboxeeThunkReplacesWrapperInHeaderAndSource) {
  ir::Function regular = BufferFunction(PointerDir::kOut);
  ir::Function thunked{
      .name = "custom",
      .sandboxee_thunk =
          ir::ThunkOverride{
              .function_name = "custom",
              .body = "void sapi_wrapper_custom() { custom_sandboxee_body(); }",
              .declaration = "void sapi_wrapper_custom()",
          },
  };
  ir::Library library{
      .name = "testlib",
      .functions = {std::move(regular), std::move(thunked)},
  };

  absl::StatusOr<std::string> hdr =
      EmitSandboxeeHdr(TestOptions(), library, /*includes=*/{});
  ASSERT_THAT(hdr, IsOk());
  EXPECT_THAT(*hdr, AllOf(HasSubstr("sapi_wrapper_process"),
                          Not(HasSubstr("sapi_wrapper_custom"))));

  absl::StatusOr<std::string> src =
      EmitSandboxeeSrc(TestOptions(), library, /*includes=*/{});
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(*src, HasSubstr("custom_sandboxee_body()"));
}

TEST(EmitSandboxeeTest, SourceForwardsCallAndWritesReturnValue) {
  ir::Function func = BufferFunction(PointerDir::kOut);
  func.return_value = ir::Parameter{
      .name = "sapi_ret_arg",
      .type = ScalarType("int"),
      .is_return_value = true,
      .payload = ir::ScalarParam{},
  };

  absl::StatusOr<std::string> src =
      EmitSandboxeeSrc(TestOptions(), LibraryWith(std::move(func)),
                       /*includes=*/{});
  ASSERT_THAT(src, IsOk());
  // The wrapper is what the host calls over RPC; it has to declare and then
  // call the real library function and store the result in *sapi_ret_arg.
  EXPECT_THAT(*src,
              AllOf(HasSubstr("int process(char* buf, unsigned long len)"),
                    HasSubstr("sapi_wrapper_process("),
                    HasSubstr("auto sapi_ret_val = process(buf, len);"),
                    HasSubstr("*sapi_ret_arg = sapi_ret_val;")));
}

TEST(EmitSandboxeeTest, FunctorCallbackWrapsFunctionPointerWithoutCfiCheck) {
  ir::Parameter cb_arg{
      .name = "x",
      .type = ScalarType("int"),
      .payload = ir::ScalarParam{},
  };
  ir::Parameter cb_ret{
      .name = "return_val",
      .type = ScalarType("int"),
      .is_return_value = true,
      .payload = ir::ScalarParam{},
  };
  ir::Parameter cb_param{
      .name = "cb",
      .type = ir::TypeInfo{.kind = ir::TypeKind::kCallback,
                           .canonical_name = "std::function<int(int)>"},
      .payload =
          ir::CallbackParam{
              .callback_parameters = {std::move(cb_arg)},
              .return_value =
                  std::make_shared<ir::Parameter>(std::move(cb_ret)),
              .functor_template_name = "std::function",
          },
  };
  ir::Function func{
      .name = "run_with_functor",
      .parameters = {std::move(cb_param)},
  };

  absl::StatusOr<std::string> src =
      EmitSandboxeeSrc(TestOptions(), LibraryWith(std::move(func)),
                       /*includes=*/{});
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(HasSubstr("? std::function<int(int)>(nullptr)"),
            HasSubstr("[cb](int a0) __attribute__((no_sanitize(\n"
                      "                                 \"cfi\", \"kcfi\"))) "
                      "-> int { return cb(a0); }")));
}

TEST(EmitSandboxeeTest, MainReferencesEveryLibraryFunction) {
  ir::Library library{
      .name = "testlib",
      .functions = {BufferFunction(PointerDir::kOut),
                    ir::Function{.name = "reset"}},
  };

  absl::StatusOr<std::string> main = EmitSandboxeeMain(TestOptions(), library);
  ASSERT_THAT(main, IsOk());
  // main() exists to keep the wrapped symbols alive through linking, so every
  // function in the library has to be declared and called.
  EXPECT_THAT(*main, AllOf(HasSubstr("extern \"C\" void process();"),
                           HasSubstr("extern \"C\" void reset();"),
                           ContainsRegex(R"(int main\(\)[^}]*process\(\);)"),
                           ContainsRegex(R"(int main\(\)[^}]*reset\(\);)")));
}

TEST(EmitSandboxeeTest, MainSkipsHostOnlyThunkedFunctions) {
  ir::Function host_only{
      .name = "host_only_free",
      .host_thunk =
          ir::ThunkOverride{
              .function_name = "host_only_free_host",
              .body = "void host_only_free(void* p) { (void)p; }",
          },
  };
  ir::Function paired_thunk{
      .name = "paired_api",
      .host_thunk =
          ir::ThunkOverride{
              .function_name = "paired_api_host",
              .body = "int paired_api(int x) { return paired_api_sb(x); }",
          },
      .sandboxee_thunk =
          ir::ThunkOverride{
              .function_name = "paired_api_sb",
              .body = "int paired_api_sb(int x) { return paired_api(x); }",
          },
  };
  ir::Library library{
      .name = "testlib",
      .functions = {host_only, paired_thunk, ir::Function{.name = "reset"}},
  };

  absl::StatusOr<std::string> main = EmitSandboxeeMain(TestOptions(), library);
  ASSERT_THAT(main, IsOk());
  EXPECT_THAT(*main, Not(HasSubstr("host_only_free")));
  EXPECT_THAT(*main, AllOf(HasSubstr("extern \"C\" void paired_api();"),
                           HasSubstr("extern \"C\" void reset();")));
}

TEST(EmitSandboxeeTest, HostOnlyStringThunkPrunesStringAndLenvalIncludes) {
  ir::Function host_only_str{
      .name = "host_only_str",
      .return_value =
          ir::Parameter{
              .name = "sapi_ret_arg",
              .type = {.kind = ir::TypeKind::kString,
                       .canonical_name = "std::string"},
              .is_return_value = true,
              .payload =
                  ir::CppStringParam{.form = ir::CppStringParam::Form::kValue,
                                     .direction = PointerDir::kOut},
          },
      .parameters =
          {
              ir::Parameter{
                  .name = "s",
                  .type = {.kind = ir::TypeKind::kString,
                           .canonical_name = "std::string*"},
                  .payload =
                      ir::CppStringParam{
                          .form = ir::CppStringParam::Form::kPointer,
                          .direction = PointerDir::kInOut,
                      },
              },
          },
      .host_thunk =
          ir::ThunkOverride{
              .function_name = "host_only_str_host",
              .body =
                  "std::string host_only_str(std::string* s) { return *s; }",
          },
  };
  ir::Library library{
      .name = "testlib",
      .functions = {host_only_str, ir::Function{.name = "reset"}},
  };

  absl::StatusOr<std::string> hdr =
      EmitSandboxeeHdr(TestOptions(), library, {});
  absl::StatusOr<std::string> src =
      EmitSandboxeeSrc(TestOptions(), library, {});
  absl::StatusOr<std::string> host = EmitHostSrc(TestOptions(), library, {});
  ASSERT_THAT(hdr, IsOk());
  ASSERT_THAT(src, IsOk());
  ASSERT_THAT(host, IsOk());

  EXPECT_THAT(*hdr, Not(HasSubstr("lenval_core.h")));
  EXPECT_THAT(*src, AllOf(Not(HasSubstr("lenval_core.h")),
                          Not(HasSubstr("#include <string>"))));
  EXPECT_THAT(*host, Not(HasSubstr("lenval_core.h")));
}

TEST(EmitSandboxeeTest,
     VoidParamDeclaratorRewritingRespectsTemplateArgsAndReferences) {
  ir::Function func{
      .name = "complex_target",
      .return_value =
          ir::Parameter{
              .name = "sapi_ret_arg",
              .type = {.kind = ir::TypeKind::kPointer,
                       .canonical_name = "int (&)[4]"},
              .is_return_value = true,
              .payload = ir::VoidParam{},
          },
      .parameters =
          {
              ir::Parameter{
                  .name = "cb",
                  .type = {.kind = ir::TypeKind::kPointer,
                           .canonical_name = "int (*)(void *)"},
                  .payload = ir::VoidParam{},
              },
              ir::Parameter{
                  .name = "const_cb",
                  .type = {.kind = ir::TypeKind::kPointer,
                           .canonical_name = "int (*const)(void *)"},
                  .payload = ir::VoidParam{},
              },
              ir::Parameter{
                  .name = "arr",
                  .type = {.kind = ir::TypeKind::kPointer,
                           .canonical_name = "int (&)[4]"},
                  .payload = ir::VoidParam{},
              },
              ir::Parameter{
                  .name = "vec",
                  .type = {.kind = ir::TypeKind::kPointer,
                           .canonical_name = "std::vector<int (*)(void *)>"},
                  .payload = ir::VoidParam{},
              },
              ir::Parameter{
                  .name = "after_tmpl",
                  .type =
                      {.kind = ir::TypeKind::kPointer,
                       .canonical_name =
                           "Holder<decltype(p->x), int (*)(void *)> (*)[4]"},
                  .payload = ir::VoidParam{},
              },
          },
      .host_thunk =
          ir::ThunkOverride{
              .function_name = "complex_target_host",
              .body = "void complex_target() {}",
          },
      .sandboxee_thunk =
          ir::ThunkOverride{
              .function_name = "complex_target_sb",
              .body = "void complex_target_sb() {}",
          },
  };

  absl::StatusOr<std::string> sandboxee =
      EmitSandboxeeSrc(TestOptions(), LibraryWith(std::move(func)),
                       /*includes=*/{});
  ASSERT_THAT(sandboxee, IsOk());
  EXPECT_THAT(*sandboxee,
              AllOf(HasSubstr("extern \"C\" auto complex_target("),
                    HasSubstr("int (*cb)(void*)"),
                    HasSubstr("int (*const const_cb)(void*)"),
                    HasSubstr("int (&arr)[4]"),
                    HasSubstr("std::vector<int (*)(void*)> vec"),
                    HasSubstr("Holder<decltype(p->x), int (*)(void*)> "
                              "(*after_tmpl)[4]"),
                    HasSubstr(") -> int (&)[4];")));
}

// ---------------------------------------------------------------------------
// C++ strings and return values
// ---------------------------------------------------------------------------

TEST(EmitCppStringTest, ValueStringIsMarshaledAsInputDataAndSize) {
  ir::Function func{
      .name = "consume_str",
      .parameters =
          {
              ir::Parameter{
                  .name = "s",
                  .type = ir::TypeInfo{.kind = ir::TypeKind::kString,
                                       .canonical_name = "std::string"},
                  .payload =
                      ir::CppStringParam{
                          .form = ir::CppStringParam::Form::kValue,
                          .direction = PointerDir::kIn,
                      },
              },
          },
  };

  absl::StatusOr<std::string> host = HostSrc(func);
  ASSERT_THAT(host, IsOk());
  EXPECT_THAT(*host, AllOf(HasSubstr("sapi::v::Array<char> sapi_tmp_s"),
                           HasSubstr("sapi_tmp_s.PtrBefore(), s.size()"),
                           Not(HasSubstr("sapi::v::LenVal"))));

  absl::StatusOr<std::string> sandboxee =
      EmitSandboxeeSrc(TestOptions(), LibraryWith(std::move(func)),
                       /*includes=*/{});
  ASSERT_THAT(sandboxee, IsOk());
  EXPECT_THAT(*sandboxee,
              AllOf(HasSubstr("const char* s_data, size_t s_size"),
                    HasSubstr("consume_str(std::string(s_data, s_size))"),
                    Not(HasSubstr("LenValStruct"))));
}

TEST(EmitCppStringTest, ReturnedStringCopiesFullLengthThroughLenVal) {
  ir::Function func{
      .name = "produce_str",
      .return_value =
          ir::Parameter{
              .name = "sapi_ret_arg",
              .type = ir::TypeInfo{.kind = ir::TypeKind::kString,
                                   .canonical_name = "std::string"},
              .is_return_value = true,
              .payload =
                  ir::CppStringParam{
                      .form = ir::CppStringParam::Form::kValue,
                      .direction = PointerDir::kOut,
                  },
          },
  };

  absl::StatusOr<std::string> host = HostSrc(func);
  ASSERT_THAT(host, IsOk());
  // Must construct std::string from (GetData(), GetDataSize()) so embedded NUL
  // bytes are preserved rather than truncating at the first NUL via GetCString.
  EXPECT_THAT(*host,
              AllOf(HasSubstr("sapi::v::LenVal sapi_ret_tmp(nullptr, 0);"),
                    HasSubstr("sapi_ret_tmp.PtrAfter()"),
                    HasSubstr("sapi_ret_tmp.GetData()"),
                    HasSubstr("sapi_ret_tmp.GetDataSize()"),
                    Not(HasSubstr("GetCString"))));

  absl::StatusOr<std::string> sandboxee =
      EmitSandboxeeSrc(TestOptions(), LibraryWith(std::move(func)),
                       /*includes=*/{});
  ASSERT_THAT(sandboxee, IsOk());
  EXPECT_THAT(*sandboxee,
              AllOf(HasSubstr("std::string sapi_ret_val = produce_str();"),
                    HasSubstr("memcpy(sapi_ret_arg->data, sapi_ret_val.data(), "
                              "sapi_ret_arg->size);")));
}

// C APIs frequently take a caller-provided buffer or struct pointer and return
// that exact same pointer on success (for convenience/chaining) or nullptr on
// failure — e.g. libwebp's WebPDecodeRGBAInto(..., uint8_t* output_buffer,
// ...), libudfread's udfread_readdir(UDFDIR*, struct udfread_dirent* entry), or
// libjpeg's jpeg_std_error(struct jpeg_error_mgr* err).
//
// With SANDBOX_ALIAS_PTR(out_buf), the host does not allocate or copy a new
// return buffer; it only checks whether the sandboxee returned non-null and
// yields the caller's original host pointer (or nullptr).
TEST(EmitHostSrcTest, AliasedReturnPointerReturnsOriginalHostPointer) {
  ir::Function func{
      .name = "decode_into_buffer",
      .return_value =
          ir::Parameter{
              .name = "sapi_ret_arg",
              .type = PointerTo(ScalarType("uint8_t")),
              .is_return_value = true,
              .payload =
                  ir::BufferParam{
                      .direction = PointerDir::kOut,
                      .bounds = ir::bounds::Singleton{},
                      .lifetime =
                          ir::lifetime::AliasHostPtr{
                              .host_param_name = "out_buf",
                          },
                  },
          },
      .parameters =
          {
              BufferArg("out_buf", ScalarType("uint8_t"), PointerDir::kOut,
                        ByteCount("len")),
              ScalarArg("len", "size_t"),
          },
  };

  absl::StatusOr<std::string> src = HostSrc(std::move(func));
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(*src,
              HasSubstr("return sapi_ret_arg.GetValue() ? out_buf : nullptr;"));
}

// Validation lets a byte-like return pointer alias a `void*` or another
// byte-like buffer. C++ does not convert these pointer types implicitly, so
// the shim must cast the host pointer to the return type.
TEST(EmitHostSrcTest, AliasedReturnPointerCastsByteLikeAndVoidPointees) {
  for (const ir::TypeInfo& buf_pointee :
       {VoidType(), ScalarType("unsigned char")}) {
    absl::StatusOr<std::string> src = HostSrc(ir::Function{
        .name = "fill_and_return_buf",
        .return_value =
            ir::Parameter{
                .name = "sapi_ret_arg",
                .type = PointerTo(ScalarType("char")),
                .is_return_value = true,
                .payload =
                    ir::BufferParam{
                        .direction = PointerDir::kOut,
                        .bounds = ir::bounds::Singleton{},
                        .lifetime =
                            ir::lifetime::AliasHostPtr{.host_param_name =
                                                           "buf"},
                    },
            },
        .parameters =
            {
                BufferArg("buf", buf_pointee, PointerDir::kInOut,
                          ByteCount("n")),
                ScalarArg("n", "size_t"),
            },
    });
    ASSERT_THAT(src, IsOk());
    EXPECT_THAT(
        *src,
        ContainsRegex(
            R"(return\s+sapi_ret_arg\.GetValue\(\)\s*\?\s*reinterpret_cast<char\s*\*>\(buf\)\s*:\s*nullptr;)"))
        << buf_pointee.canonical_name;
  }
}

// C libraries frequently return a `const char*` pointing to a static string
// literal in the library's read-only data segment — e.g. Cairo's
// cairo_status_to_string(cairo_status_t), zlib's zError(int), or libopus's
// opus_strerror(int).
//
// With SANDBOX_NULL_TERMINATED and SANDBOX_LIFETIME_GLOBAL, the caller never
// frees the returned pointer and expects process-lifetime validity, so the host
// fetches and caches a host-owned copy in GlobalStringRegistry keyed by the
// sandboxee address.
TEST(EmitHostSrcTest,
     SandboxGlobalReturnStringFetchesFromGlobalStringRegistry) {
  ir::Function func{
      .name = "error_message",
      .return_value =
          ir::Parameter{
              .name = "sapi_ret_arg",
              .type = PointerTo(ScalarType("const char")),
              .is_return_value = true,
              .payload =
                  ir::BufferParam{
                      .direction = PointerDir::kOut,
                      .bounds = ir::bounds::NullTerminated{},
                      .lifetime = ir::lifetime::SandboxGlobal{},
                  },
          },
  };

  absl::StatusOr<std::string> src = HostSrc(std::move(func));
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(HasSubstr(
                "sapi::lwbox::GlobalStringRegistry::Instance()->GetOrFetch("),
            HasSubstr("*sandbox, sapi_ret_arg.GetValue())")));
}

// ---------------------------------------------------------------------------
// Outparam-sized buffers and callbacks
// ---------------------------------------------------------------------------

// Compression and decoding C APIs often write into a caller-allocated output
// buffer of known capacity (`cap_bytes`) and report the actual number of
// elements produced via an output pointer parameter (`*out_count`) — e.g.
// LZO's lzo1c_99_compress(..., lzo_bytep dst, lzo_uintp dst_len, ...).
//
// With SANDBOX_OUT_PTR and SANDBOX_ELEM_SIZED_BY_OUTPARAM(*out_count,
// cap_bytes), the host allocates `cap_bytes` in the sandbox without copying
// uninitialized host memory in; after the call, because the untrusted sandboxee
// controls `*out_count`, the host checks for multiplication overflow, verifies
// that the byte size does not exceed `cap_bytes`, and copies only that many
// bytes back from the sandbox.
TEST(EmitHostSrcTest,
     ElemSizedByOutparamAllocatesCapacityAndChecksScaledFinalSize) {
  ir::Function func{
      .name = "read_items",
      .parameters =
          {
              BufferArg("items", ScalarType("int"), PointerDir::kOut,
                        ir::bounds::ElemSizedByOutparam{
                            .outparam_name = "out_count",
                            .capacity_expr = "cap_bytes"}),
              BufferArg("out_count", ScalarType("size_t"), PointerDir::kOut,
                        ir::bounds::Singleton{}),
              ScalarArg("cap_bytes", "size_t"),
          },
  };

  absl::StatusOr<std::string> src = HostSrc(std::move(func));
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          ContainsRegex(
              R"(\(items\)\),\s*sapi::lwbox::CheckedToSizeT\(cap_bytes\)\))"),
          HasSubstr("sapi_tmp_items.PtrNone()"),
          Not(HasSubstr("CopyToSandbox")),
          ContainsRegex(
              R"(\(out_count == nullptr\s*\?\s*0\s*:\s*sandbox->CheckedMultiply\(\s*sizeof\(\*items\),\s*sapi::lwbox::CheckedToSizeT\(\*out_count\)\)\))"),
          HasSubstr("absl::OutOfRangeError"), HasSubstr("CopyFromSandbox")));
}

// Packet-transformation C APIs often mutate a buffer in place where the buffer
// has a larger capacity (`cap_bytes`), enters with `*inout_len` bytes of input
// payload, and exits with an updated `*inout_len` (for example after appending
// an authentication tag or trailer) — e.g. libsrtp's srtp_protect(srtp_t ctx,
// void* rtp_hdr, int* len_ptr).
//
// With SANDBOX_INOUT_PTR and SANDBOX_BYTE_SIZED_BY_OUTPARAM(*inout_len,
// cap_bytes), the host allocates the full `cap_bytes` in the sandbox, copies
// the initial `*inout_len` bytes in before the call (`CopyToSandbox`), and
// after the call validates the updated `*inout_len <= cap_bytes` before copying
// the transformed payload back (`CopyFromSandbox`).
TEST(EmitHostSrcTest, ByteSizedByOutparamInOutCopiesInitialAndFinalSize) {
  ir::Function func{
      .name = "protect_packet",
      .parameters =
          {
              BufferArg("pkt", ScalarType("uint8_t"), PointerDir::kInOut,
                        ir::bounds::ByteSizedByOutparam{
                            .outparam_name = "inout_len",
                            .capacity_expr = "cap_bytes"}),
              BufferArg("inout_len", ScalarType("size_t"), PointerDir::kInOut,
                        ir::bounds::Singleton{}),
              ScalarArg("cap_bytes", "size_t"),
          },
  };

  absl::StatusOr<std::string> src = HostSrc(std::move(func));
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          ContainsRegex(
              R"(\(pkt\)\),\s*sapi::lwbox::CheckedToSizeT\(cap_bytes\)\))"),
          HasSubstr("CopyToSandbox"),
          ContainsRegex(
              R"(absl::MakeSpan\(reinterpret_cast<const char\*>\(pkt\),\s*\(inout_len == nullptr\s*\?\s*0\s*:\s*sapi::lwbox::CheckedToSizeT\(\*inout_len\)\)\))"),
          HasSubstr("sapi_tmp_inout_len.PtrBoth()"),
          ContainsRegex(
              R"(size_t sapi_final_size =\s*\(inout_len == nullptr\s*\?\s*0\s*:\s*sapi::lwbox::CheckedToSizeT\(\*inout_len\)\);)"),
          HasSubstr("absl::OutOfRangeError"), HasSubstr("CopyFromSandbox")));
}

// When a sandboxed library invokes a host callback with a pointer to a
// non-trivially-copyable struct (one containing pointer fields) annotated with
// SANDBOX_OUT_PTR and SANDBOX_SHALLOW_SYNC — e.g. a host I/O or metadata
// callback that populates only top-level fields of a state/options struct
// without touching nested pointers — data flows out of the host callback and
// into the sandboxee.
//
// Consequently, the generated callback handler skips copying the uninitialized
// struct from the sandboxee before calling the host callback
// (no TransferFromSandboxee) and only transfers the populated struct bytes back
// to the sandboxee afterward (TransferToSandboxee).
TEST(EmitHostSrcTest, CallbackOutShallowStructTransfersBackToSandboxee) {
  ir::TypeInfo record_type{
      .kind = ir::TypeKind::kStruct,
      .canonical_name = "MyState",
  };
  ir::Parameter cb_struct_param{
      .name = "out_state",
      .type = PointerTo(std::move(record_type)),
      .payload =
          ir::StructSyncParam{
              .direction = PointerDir::kOut,
              .is_shallow = true,
          },
  };
  ir::Parameter cb_param{
      .name = "cb",
      .type = ir::TypeInfo{.kind = ir::TypeKind::kCallback,
                           .canonical_name = "void (*)(MyState*)"},
      .payload =
          ir::CallbackParam{
              .callback_parameters = {std::move(cb_struct_param)},
          },
  };
  ir::Function func{
      .name = "run_with_cb",
      .parameters = {std::move(cb_param)},
  };

  absl::StatusOr<std::string> src = HostSrc(std::move(func));
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src, AllOf(HasSubstr("TransferToSandboxee(&sapi_arr_out_state.value())"),
                  Not(HasSubstr(
                      "TransferFromSandboxee(&sapi_arr_out_state.value())"))));
}

// Libraries that accept a custom malloc-style allocator callback — e.g. passing
// an output-buffer allocation callback into a decoder like libwebp — return a
// freshly allocated host buffer (`SANDBOX_OUT_PTR SANDBOX_UNINITIALIZED`) for
// the sandboxee to fill during the call.
//
// By default, the callback handler copies the initial contents of a host-owned
// return buffer into the sandbox shadow allocation (as if allocated by calloc).
// Marking the callback return value `SANDBOX_UNINITIALIZED` skips that initial
// host-to-sandbox transfer (`TransferToSandboxee`) while still copying the
// sandboxee's writes back to the host (`TransferFromSandboxee`) when the outer
// call completes.
TEST(EmitHostSrcTest, CallbackReturnValueUninitializedSkipsInitialTransfer) {
  ir::Parameter cb_ret{
      .name = "return_val",
      .type = PointerTo(ScalarType("int")),
      .is_return_value = true,
      .payload =
          ir::BufferParam{
              .direction = PointerDir::kOut,
              .bounds = ir::bounds::Singleton{},
              .uninitialized = true,
          },
  };
  ir::Parameter cb_param{
      .name = "alloc_cb",
      .type = ir::TypeInfo{.kind = ir::TypeKind::kCallback,
                           .canonical_name = "int* (*)(void)"},
      .payload =
          ir::CallbackParam{
              .return_value =
                  std::make_shared<ir::Parameter>(std::move(cb_ret)),
          },
  };
  ir::Function func{
      .name = "with_allocator",
      .parameters = {std::move(cb_param)},
  };

  absl::StatusOr<std::string> src = HostSrc(std::move(func));
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(*src,
              AllOf(HasSubstr("sapi_ret_var"),
                    Not(HasSubstr("TransferToSandboxee(sapi_ret_var.get())")),
                    HasSubstr("TransferFromSandboxee(var.get())")));
}

TEST(EmitHostSrcTest, StructSyncEmitsResolvedMemberSizeExprsAndConstants) {
  ir::TypeInfo record_type{
      .kind = ir::TypeKind::kStruct,
      .canonical_name = "SavedImage",
  };
  ir::Parameter struct_param{
      .name = "Image",
      .type = PointerTo(std::move(record_type)),
      .payload =
          ir::StructSyncParam{
              .direction = PointerDir::kInOut,
              .members =
                  {
                      ir::StructMemberSync{
                          .member_name = "RasterBits",
                          .parent_prefix = "Image->",
                          .direction = PointerDir::kInOut,
                          .bounds =
                              ir::bounds::ElemCount{
                                  .size_expr = "Image->ImageDesc.Width * "
                                               "Image->ImageDesc.Height",
                              },
                      },
                      ir::StructMemberSync{
                          .member_name = "Palette",
                          .parent_prefix = "Image->",
                          .direction = PointerDir::kIn,
                          .bounds =
                              ir::bounds::ByteCount{
                                  .size_expr = "256",
                              },
                      },
                  },
          },
  };
  ir::Function func{
      .name = "GifApplyTranslation",
      .parameters = {std::move(struct_param)},
  };

  absl::StatusOr<std::string> src = HostSrc(std::move(func));
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          ContainsRegex(
              R"(sandbox->CheckedMultiply\(\s*sizeof\(\*\(Image->RasterBits\)\),\s*\(sapi::lwbox::CheckedMultiply\(\s*sapi::lwbox::CheckedToSizeT\(Image->ImageDesc\.Width\),\s*sapi::lwbox::CheckedToSizeT\(Image->ImageDesc\.Height\)\)\)\))"),
          HasSubstr("sapi_member_size_Image_Palette = 256;")));
}

TEST(EmitHostSrcTest,
     CallbackInvokerEmitsBidirectionalBindThunkAndRegisterCallback) {
  ir::Function invoker{
      .name = "sapi_invoke_adder",
      .return_value =
          ir::Parameter{
              .name = "sapi_ret_arg",
              .type = ScalarType("int"),
              .is_return_value = true,
              .payload = ir::ScalarParam{},
          },
      .parameters =
          {
              ScalarArg("sapi_target", "uintptr_t"),
              ScalarArg("a", "int"),
              ScalarArg("b", "int"),
          },
      .invoker_for_typedef = "adder",
  };

  absl::StatusOr<std::string> src = HostSrc(std::move(invoker));
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      CollapseWhitespace(*src),
      AllOf(HasSubstr("sapi_bind_thunk_adder(uintptr_t sapi_sandboxee_fn)"),
            HasSubstr("HostCallbackRegistry::Instance()->LookUpTrampoline("
                      "*sandbox, \"adder\", sapi_sandboxee_fn)"),
            HasSubstr("sapi_register_callback_adder"),
            HasSubstr("SandboxeeCallbackRegistry::Instance()->LookUpThunk("
                      "*sandbox, *sapi_thunk_pool_adder(), sapi_host_fn)"),
            HasSubstr("HostCallbackRegistry::Instance()->TrampolineFor")));
}

TEST(EmitHostSrcTest,
     StructSyncParamWithCallbackFieldTranslatesInBothDirections) {
  ir::Parameter hooks_param{
      .name = "hooks",
      .type = PointerTo(ir::TypeInfo{.kind = ir::TypeKind::kStruct,
                                     .canonical_name = "CalculatorHooks"}),
      .payload =
          ir::StructSyncParam{
              .direction = PointerDir::kInOut,
              .callbacks =
                  {
                      ir::StructCallbackField{
                          .member_name = "combine",
                          .typedef_name = "adder",
                      },
                  },
          },
  };
  ir::Function func{
      .name = "install_struct_hooks",
      .parameters = {std::move(hooks_param)},
  };

  absl::StatusOr<std::string> src = HostSrc(std::move(func));
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(HasSubstr("sapi_register_callback_adder("),
            HasSubstr("reinterpret_cast<uintptr_t>(hooks->combine)"),
            HasSubstr("sapi_bind_thunk_adder("),
            HasSubstr(
                "reinterpret_cast<uintptr_t>(sapi_tmp_hooks.data().combine)")));
}

TEST(EmitHostSrcTest,
     CallbackTypedefInvokerWithNullTerminatedParamIncludesStringHeaders) {
  ir::Function invoker{
      .name = "sapi_invoke_log_msg",
      .parameters =
          {
              ScalarArg("sapi_target", "uintptr_t"),
              BufferArg("msg", ScalarType("const char"), PointerDir::kIn,
                        ir::bounds::NullTerminated{}),
          },
      .invoker_for_typedef = "log_msg",
  };

  absl::StatusOr<std::string> src = HostSrc(std::move(invoker));
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(*src, AllOf(HasSubstr("#include <cstring>"),
                          HasSubstr("#include <string>"),
                          HasSubstr("sandbox->GetCString(")));
}

TEST(EmitHostSrcTest,
     CallbackParamSizedByOutparamUsesCapacityAndActiveOutputBytes) {
  ir::Function invoker{
      .name = "sapi_invoke_fill_ints",
      .parameters =
          {
              ScalarArg("sapi_target", "uintptr_t"),
              BufferArg("buf", ScalarType("int"), PointerDir::kOut,
                        ir::bounds::ElemSizedByOutparam{
                            .outparam_name = "out_len",
                            .capacity_expr = "cap_bytes",
                        }),
              BufferArg("out_len", ScalarType("size_t"), PointerDir::kOut,
                        ir::bounds::Singleton{}),
              ScalarArg("cap_bytes", "size_t"),
          },
      .invoker_for_typedef = "fill_ints",
  };

  absl::StatusOr<std::string> src = HostSrc(std::move(invoker));
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          HasSubstr(
              "sapi_arr_buf.emplace(sapi::lwbox::CheckedToSizeT(cap_bytes));"),
          HasSubstr("memset(sapi_arr_buf->GetData(), 0, "
                    "sapi_arr_buf->GetSize());"),
          HasSubstr("sapi::lwbox::CheckedToSizeT(*sapi_host_out_len)"),
          HasSubstr("CHECK_LE(sapi_out_bytes_buf, sapi_arr_buf->GetSize());"),
          HasSubstr("CopyToSandbox")));
}

TEST(EmitHostSrcTest,
     CallbackIdempotentEmitsSingleShotByDefaultAndIdempotentWhenRequested) {
  ir::Parameter single_shot_cb{
      .name = "single_cb",
      .type = ir::TypeInfo{.kind = ir::TypeKind::kCallback,
                           .canonical_name = "int (*)(int)"},
      .payload = ir::CallbackParam{.idempotent = false},
  };
  ir::Parameter idempotent_cb{
      .name = "multi_cb",
      .type = ir::TypeInfo{.kind = ir::TypeKind::kCallback,
                           .canonical_name = "int (*)(int)"},
      .payload = ir::CallbackParam{.idempotent = true},
  };
  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "run_both",
      .parameters = {std::move(single_shot_cb), std::move(idempotent_cb)},
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(*src, AllOf(HasSubstr("sapi_cb_single_cb.emplace(single_cb, "
                                    "/*idempotent=*/false);"),
                          HasSubstr("sapi_cb_multi_cb.emplace(multi_cb);")));

  ir::Function invoker{
      .name = "sapi_invoke_multi_td",
      .parameters =
          {
              ScalarArg("sapi_target", "uintptr_t"),
              ScalarArg("x", "int"),
          },
      .invoker_for_typedef = "multi_td",
      .is_idempotent_typedef = true,
  };
  absl::StatusOr<std::string> invoker_src = HostSrc(std::move(invoker));
  ASSERT_THAT(invoker_src, IsOk());
  EXPECT_THAT(*invoker_src, HasSubstr("/*idempotent=*/true);"));
}

TEST(EmitHostSrcTest,
     MultiLevelPointer2DGridRecordsLeafOutputsInHostSyncVector) {
  auto row_pointee = std::make_shared<ir::Parameter>(
      BufferArg("int_row_inout_pointee", ScalarType("int"), PointerDir::kInOut,
                ElemCount("cols")));
  ir::Parameter grid_param{
      .name = "grid",
      .type = PointerTo(row_pointee->type),
      .payload =
          ir::BufferParam{
              .direction = PointerDir::kInOut,
              .bounds = ElemCount("rows"),
              .pointee = row_pointee,
          },
  };
  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "scale_2d_grid",
      .parameters =
          {
              std::move(grid_param),
              ScalarArg("rows", "size_t"),
              ScalarArg("cols", "size_t"),
          },
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          HasSubstr("std::vector<sapi::v::Var*> sapi_sync_out_grid;"),
          HasSubstr("sapi_sync_out_grid.push_back(sapi_arr.get());"),
          HasSubstr("grid == nullptr ? nullptr : sapi_tmp_grid.PtrBefore()"),
          HasSubstr("for (sapi::v::Var* sapi_out_var : sapi_sync_out_grid)")));
}

TEST(EmitHostSrcTest,
     ThreeLevelPointerChecksOverflowWhenAllocatingMiddlePointerTable) {
  auto row_pointee = std::make_shared<ir::Parameter>(
      BufferArg("int_row_inout_pointee", ScalarType("int"), PointerDir::kInOut,
                ElemCount("cols")));
  auto matrix_pointee = std::make_shared<ir::Parameter>(ir::Parameter{
      .name = "int_matrix_inout_pointee",
      .type = PointerTo(row_pointee->type),
      .payload =
          ir::BufferParam{
              .direction = PointerDir::kInOut,
              .bounds = ElemCount("rows"),
              .pointee = row_pointee,
          },
  });
  ir::Parameter matrix_ptr{
      .name = "matrix_ptr",
      .type = PointerTo(matrix_pointee->type),
      .payload =
          ir::BufferParam{
              .direction = PointerDir::kInOut,
              .bounds = ir::bounds::Singleton{},
              .pointee = matrix_pointee,
          },
  };
  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "add_to_matrix",
      .parameters =
          {
              std::move(matrix_ptr),
              ScalarArg("rows", "size_t"),
              ScalarArg("cols", "size_t"),
          },
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(*src, HasSubstr("sandbox->CheckedMultiply(sizeof(int*),\n"
                              "                                   "
                              "std::max<size_t>(sapi_cnt_d1, 1))"));
}

TEST(EmitHostSrcTest, MultiLevelPointerWithCopyFromAndBindPointeeEmitsPtrBoth) {
  ir::Parameter db{
      .name = "db",
      .type = PointerTo(ScalarType("struct DbHandle")),
      .payload =
          ir::OpaquePointerParam{.direction = PointerDir::kSandboxOpaque},
  };
  auto bound_pointee = std::make_shared<ir::Parameter>(ir::Parameter{
      .name = "bound_pair_td",
      .type = PointerTo(ScalarType("const int")),
      .payload =
          ir::BufferParam{
              .direction = PointerDir::kOut,
              .bounds = ElemCount("2"),
              .context_bound =
                  ContextBoundAnnotations{
                      .copy_from_and_bind =
                          CopyFromAndBindOutPtr{
                              .context = "db",
                              .binding_name = "get_slice_out_slice_b0",
                          },
                  },
          },
  });
  ir::Parameter out_slice{
      .name = "out_slice",
      .type = PointerTo(bound_pointee->type),
      .payload =
          ir::BufferParam{
              .direction = PointerDir::kOut,
              .bounds = ir::bounds::Singleton{},
              .pointee = bound_pointee,
          },
  };
  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "get_slice",
      .parameters = {std::move(db), std::move(out_slice)},
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(*src,
              AllOf(HasSubstr("sapi_tmp_out_slice.PtrBoth()"),
                    HasSubstr("*out_slice = sapi_tmp_out_slice.GetValue();")));
}

TEST(EmitHostSrcTest,
     MultiLevelPointerInOuterWithGlobalCStringPointeeDeclaresOwnedVars) {
  auto global_cstr_pointee = std::make_shared<ir::Parameter>(ir::Parameter{
      .name = "static_c_str_pointee",
      .type = PointerTo(ScalarType("const char")),
      .payload =
          ir::BufferParam{
              .direction = PointerDir::kInOut,
              .bounds = ir::bounds::NullTerminated{},
              .lifetime = ir::lifetime::SandboxGlobal{},
          },
  });
  ir::Parameter singleton_in{
      .name = "single_str_ptr",
      .type = PointerTo(global_cstr_pointee->type),
      .payload =
          ir::BufferParam{
              .direction = PointerDir::kIn,
              .bounds = ir::bounds::Singleton{},
              .pointee = global_cstr_pointee,
          },
  };
  ir::Parameter array_in{
      .name = "str_array",
      .type = PointerTo(global_cstr_pointee->type),
      .payload =
          ir::BufferParam{
              .direction = PointerDir::kIn,
              .bounds = ElemCount("count"),
              .pointee = global_cstr_pointee,
          },
  };
  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "inspect_global_strings",
      .parameters =
          {
              std::move(singleton_in),
              std::move(array_in),
              ScalarArg("count", "size_t"),
          },
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          HasSubstr("std::vector<std::unique_ptr<sapi::v::Var>> "
                    "sapi_owned_single_str_ptr;"),
          HasSubstr("sapi_owned_single_str_ptr.push_back(std::move(sapi_cstr)"
                    ");"),
          HasSubstr("std::vector<std::unique_ptr<sapi::v::Var>> "
                    "sapi_owned_str_array;"),
          HasSubstr("sapi_owned_str_array.push_back(std::move(sapi_cstr));")));
}

TEST(EmitHostSrcTest, MultiLevelCallbackBoundsUseCheckedToSizeT) {
  auto byte_row = std::make_shared<ir::Parameter>(
      BufferArg("byte_row", ScalarType("const char"), PointerDir::kIn,
                ByteCount("rlen")));
  auto elem_row = std::make_shared<ir::Parameter>(BufferArg(
      "elem_row", ScalarType("const int"), PointerDir::kIn, ElemCount("cols")));
  ir::Parameter cb_param{
      .name = "grid_cb",
      .type = ir::TypeInfo{.kind = ir::TypeKind::kCallback,
                           .canonical_name =
                               "void (*)(const char**, int, int, const int**, "
                               "int, int)"},
      .payload =
          ir::CallbackParam{
              .callback_parameters =
                  {
                      ir::Parameter{
                          .name = "byte_rows",
                          .type = PointerTo(byte_row->type),
                          .payload =
                              ir::BufferParam{
                                  .direction = PointerDir::kIn,
                                  .bounds = ByteCount("outer_bytes"),
                                  .pointee = byte_row,
                              },
                      },
                      ScalarArg("outer_bytes", "int"),
                      ScalarArg("rlen", "int"),
                      ir::Parameter{
                          .name = "elem_rows",
                          .type = PointerTo(elem_row->type),
                          .payload =
                              ir::BufferParam{
                                  .direction = PointerDir::kIn,
                                  .bounds = ElemCount("rows"),
                                  .pointee = elem_row,
                              },
                      },
                      ScalarArg("rows", "int"),
                      ScalarArg("cols", "int"),
                  },
          },
  };
  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "invoke_grid_cb",
      .parameters = {std::move(cb_param)},
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          HasSubstr("sapi::lwbox::CheckedToSizeT(outer_bytes) / "
                    "sizeof(const char*)"),
          HasSubstr("size_t sapi_elem_bytes = "
                    "sapi::lwbox::CheckedToSizeT(rlen);"),
          HasSubstr("sapi::lwbox::CheckedToSizeT(rows)"),
          ContainsRegex(
              R"(sandbox->CheckedMultiply\(\s*sizeof\(\*\*elem_rows\),\s*\(sapi::lwbox::CheckedToSizeT\(cols\)\)\))")));
}

TEST(EmitHostSrcTest, MallocLifetimeBoundsUseCheckedToSizeT) {
  ir::Parameter ret_bytes{
      .name = "sapi_ret_arg",
      .type = PointerTo(ScalarType("char")),
      .is_return_value = true,
      .payload =
          ir::BufferParam{
              .direction = PointerDir::kOut,
              .bounds = ByteCount("*out_bytes"),
              .lifetime = ir::lifetime::Malloc{},
          },
  };
  ir::Parameter out_bytes =
      BufferArg("out_bytes", ScalarType("int"), PointerDir::kOut,
                ir::bounds::Singleton{});
  absl::StatusOr<std::string> byte_src = HostSrc(ir::Function{
      .name = "alloc_bytes",
      .return_value = std::move(ret_bytes),
      .parameters = {std::move(out_bytes)},
  });
  ASSERT_THAT(byte_src, IsOk());
  EXPECT_THAT(
      *byte_src,
      ContainsRegex(
          R"(\(out_bytes == nullptr\s*\?\s*0\s*:\s*sapi::lwbox::CheckedToSizeT\(\*out_bytes\)\))"));

  ir::Parameter ret_elems{
      .name = "sapi_ret_arg",
      .type = PointerTo(ScalarType("char")),
      .is_return_value = true,
      .payload =
          ir::BufferParam{
              .direction = PointerDir::kOut,
              .bounds = ElemCount("*out_len"),
              .lifetime = ir::lifetime::Malloc{},
          },
  };
  ir::Parameter out_len = BufferArg("out_len", ScalarType("int"),
                                    PointerDir::kOut, ir::bounds::Singleton{});
  absl::StatusOr<std::string> elem_src = HostSrc(ir::Function{
      .name = "alloc_elems",
      .return_value = std::move(ret_elems),
      .parameters = {std::move(out_len)},
  });
  ASSERT_THAT(elem_src, IsOk());
  EXPECT_THAT(
      *elem_src,
      ContainsRegex(
          R"(\(out_len == nullptr\s*\?\s*0\s*:\s*sandbox->CheckedMultiply\(\s*sizeof\([^)]*\),\s*sapi::lwbox::CheckedToSizeT\(\*out_len\)\)\))"));
}

TEST(EmitHostSrcTest,
     NonCharNullTerminatedInputParamUsesNullTerminatedByteSize) {
  ir::Function func{
      .name = "xml_check_utf8",
      .parameters =
          {
              BufferArg("utf8", ScalarType("const unsigned char"),
                        PointerDir::kIn, ir::bounds::NullTerminated{}),
              BufferArg("utf16", ScalarType("const char16_t"), PointerDir::kIn,
                        ir::bounds::NullTerminated{}),
          },
  };

  absl::StatusOr<std::string> src = HostSrc(std::move(func));
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          HasSubstr("sapi::lwbox::NullTerminatedByteSize(utf8)"),
          HasSubstr("sapi::lwbox::NullTerminatedByteSize(utf16)"),
          HasSubstr("utf8 == nullptr ? nullptr : sapi_tmp_utf8.PtrBefore()"),
          HasSubstr("utf16 == nullptr ? nullptr : sapi_tmp_utf16.PtrBefore()"),
          Not(HasSubstr("ConstCStr"))));
}

TEST(EmitHostSrcTest,
     CallbackWithNonCharNullTerminatedParamUsesReadNullTerminatedArray) {
  ir::Parameter cb_param{
      .name = "sax_cb",
      .type =
          ir::TypeInfo{.kind = ir::TypeKind::kCallback,
                       .canonical_name =
                           "void (*)(const unsigned char*, const uint16_t*)"},
      .payload =
          ir::CallbackParam{
              .callback_parameters =
                  {
                      BufferArg("tag", ScalarType("const unsigned char"),
                                PointerDir::kIn, ir::bounds::NullTerminated{}),
                      BufferArg("text16", ScalarType("const uint16_t"),
                                PointerDir::kIn, ir::bounds::NullTerminated{}),
                  },
          },
  };

  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "parse_sax",
      .parameters = {std::move(cb_param)},
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      CollapseWhitespace(*src),
      AllOf(
          HasSubstr("#include <vector>"),
          HasSubstr("sapi::lwbox::ReadNullTerminatedArray(*sandbox, "
                    "reinterpret_cast<uintptr_t>(tag), sizeof(*tag))"),
          HasSubstr("sapi::lwbox::ReadNullTerminatedArray(*sandbox, "
                    "reinterpret_cast<uintptr_t>(text16), sizeof(*text16))")));
}

TEST(EmitHostSrcTest,
     NullTerminatedPointerArrayParamAndCallbackMarshalWithNullTerminatedCount) {
  auto cstr_pointee = std::make_shared<ir::Parameter>(
      BufferArg("c_str_in_pointee", ScalarType("const char"), PointerDir::kIn,
                ir::bounds::NullTerminated{}));
  ir::Parameter lst_param{
      .name = "lst",
      .type = PointerTo(cstr_pointee->type),
      .payload =
          ir::BufferParam{
              .direction = PointerDir::kIn,
              .bounds = ir::bounds::NullTerminated{},
              .pointee = cstr_pointee,
          },
  };

  auto xml_str_pointee = std::make_shared<ir::Parameter>(
      BufferArg("xml_str_in_pointee", ScalarType("const unsigned char"),
                PointerDir::kIn, ir::bounds::NullTerminated{}));
  ir::Parameter cb_param{
      .name = "sax_cb",
      .type = ir::TypeInfo{.kind = ir::TypeKind::kCallback,
                           .canonical_name = "void (*)(const unsigned char**)"},
      .payload =
          ir::CallbackParam{
              .callback_parameters =
                  {
                      ir::Parameter{
                          .name = "atts",
                          .type = PointerTo(xml_str_pointee->type),
                          .payload =
                              ir::BufferParam{
                                  .direction = PointerDir::kIn,
                                  .bounds = ir::bounds::NullTerminated{},
                                  .pointee = xml_str_pointee,
                              },
                      },
                  },
          },
  };

  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "check_option_and_sax",
      .parameters = {std::move(lst_param), std::move(cb_param)},
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      CollapseWhitespace(*src),
      AllOf(HasSubstr("size_t sapi_count_lst = "
                      "sapi::lwbox::NullTerminatedCount(lst);"),
            HasSubstr("std::vector<const char*> sapi_ptrs_lst(sapi_count_lst + "
                      "1, nullptr);"),
            HasSubstr(
                "sandbox->CheckedMultiply(sizeof(const char*), sapi_count_lst "
                "+ 1)"),
            HasSubstr("sapi::lwbox::ReadNullTerminatedArray(*sandbox, "
                      "reinterpret_cast<uintptr_t>(atts), "
                      "sizeof(const unsigned char*))"),
            HasSubstr("sapi_host_ptrs_atts.assign(sapi_count_atts + 1, "
                      "nullptr);")));
}

TEST(EmitHostSrcTest,
     CallbackWithHostOpaquePointerArrayForwardsElementsDirectly) {
  auto opaque_pointee = std::make_shared<ir::Parameter>(ir::Parameter{
      .name = "host_ctx_pointee",
      .type = PointerTo(
          ir::TypeInfo{.kind = ir::TypeKind::kVoid, .canonical_name = "void"}),
      .payload = ir::OpaquePointerParam{.direction = PointerDir::kHostOpaque},
  });
  ir::Parameter cb_param{
      .name = "ctx_cb",
      .type = ir::TypeInfo{.kind = ir::TypeKind::kCallback,
                           .canonical_name = "void (*)(void**)"},
      .payload =
          ir::CallbackParam{
              .callback_parameters =
                  {
                      ir::Parameter{
                          .name = "ctxs",
                          .type = PointerTo(opaque_pointee->type),
                          .payload =
                              ir::BufferParam{
                                  .direction = PointerDir::kIn,
                                  .bounds = ir::bounds::NullTerminated{},
                                  .pointee = opaque_pointee,
                              },
                      },
                  },
          },
  };

  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "dispatch_ctxs",
      .parameters = {std::move(cb_param)},
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(*src, AllOf(HasSubstr("sapi_host_ptrs_ctxs[sapi_i] = "
                                    "sapi_remote_ptrs_ctxs[sapi_i];"),
                          Not(HasSubstr("HostOpaqueRegistry"))));
}

TEST(EmitHostSrcTest,
     NullTerminatedStructSyncArrayMarshalsStringsAndCallbacksWithZeroSentinel) {
  ir::Parameter reg_param{
      .name = "l",
      .type = PointerTo(ir::TypeInfo{.kind = ir::TypeKind::kStruct,
                                     .canonical_name = "const LuaRegEntry",
                                     .is_const = true}),
      .payload =
          ir::StructSyncParam{
              .direction = PointerDir::kIn,
              .members =
                  {
                      ir::StructMemberSync{
                          .member_name = "name",
                          .parent_prefix = "l->",
                          .direction = PointerDir::kIn,
                          .bounds = ir::bounds::NullTerminated{},
                      },
                  },
              .callbacks =
                  {
                      ir::StructCallbackField{
                          .member_name = "func",
                          .typedef_name = "lua_cfunc_cb",
                      },
                  },
              .array_bounds = ir::bounds::NullTerminated{},
          },
  };

  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "luaL_setfuncs_and_call",
      .parameters = {std::move(reg_param)},
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      CollapseWhitespace(*src),
      AllOf(HasSubstr("size_t sapi_count_l = "
                      "sapi::lwbox::NullTerminatedCount(l);"),
            HasSubstr("std::vector<LuaRegEntry> sapi_structs_l(sapi_count_l + "
                      "1);"),
            HasSubstr("sapi::lwbox::NullTerminatedByteSize(l[sapi_i].name)"),
            HasSubstr("sapi_register_callback_lua_cfunc_cb("
                      "reinterpret_cast<uintptr_t>(l[sapi_i].func))")));
}

TEST(EmitHostSrcTest, WrittenBackStructArrayChecksInMemberSizesAfterCopyback) {
  // `chunks` is written back element by element, so the sandboxee controls
  // `chunks[i].len` after the call even though `data` is an input buffer.
  ir::Parameter chunks{
      .name = "chunks",
      .type = PointerTo(ir::TypeInfo{.kind = ir::TypeKind::kStruct,
                                     .canonical_name = "Chunk"}),
      .payload =
          ir::StructSyncParam{
              .direction = PointerDir::kInOut,
              .members =
                  {
                      ir::StructMemberSync{
                          .member_name = "data",
                          .parent_prefix = "chunks->",
                          .direction = PointerDir::kIn,
                          .bounds = ByteCount("chunks[sapi_i].len"),
                      },
                  },
              .array_bounds = ElemCount("count"),
          },
  };

  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "process_chunks",
      .parameters = {std::move(chunks), ScalarArg("count", "size_t")},
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          HasSubstr("std::vector<size_t> sapi_cap_chunks_data(sapi_count_"
                    "chunks, 0);"),
          HasSubstr("sapi_cap_chunks_data[sapi_i] = sapi_arr->GetSize();"),
          // The check uses the `chunks[sapi_i].len` value that the
          // copy-back wrote.
          ContainsRegex(
              R"(chunks\[sapi_i\] = sapi_structs_chunks\[sapi_i\];(\s|\S)*size_t sapi_post_size =[^;]*chunks\[sapi_i\]\.len[^;]*;\s*if \(sapi_post_size > sapi_cap_chunks_data\[sapi_i\]\))"),
          HasSubstr("for struct member chunks[sapi_i].data")));
}

TEST(EmitHostSrcTest, SizedStructSyncRegistersAndBindsCallbackMembers) {
  ir::Parameter hooks{
      .name = "hooks",
      .type = PointerTo(ir::TypeInfo{.kind = ir::TypeKind::kStruct,
                                     .canonical_name = "Hooks"}),
      .payload =
          ir::StructSyncParam{
              .direction = PointerDir::kInOut,
              .callbacks =
                  {
                      ir::StructCallbackField{
                          .member_name = "cb",
                          .typedef_name = "adder",
                      },
                  },
              .array_bounds = ElemCount("n"),
          },
  };

  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "update_hooks",
      .parameters = {std::move(hooks), ScalarArg("n", "size_t")},
  });
  ASSERT_THAT(src, IsOk());
  // Before the call, each host callback becomes a registered sandboxee
  // trampoline. After the copy-back, each callback becomes a host thunk, so
  // that the caller never gets a raw sandboxee function pointer.
  EXPECT_THAT(
      *src,
      AllOf(
          ContainsRegex(
              R"(sapi_structs_hooks\[sapi_i\]\.cb =\s*reinterpret_cast<decltype\(sapi_structs_hooks\[sapi_i\]\.cb\)>\(\s*sapi_register_callback_adder\(\s*reinterpret_cast<uintptr_t>\(hooks\[sapi_i\]\.cb\)\)\))"),
          ContainsRegex(
              R"(hooks\[sapi_i\] = sapi_structs_hooks\[sapi_i\];(\s|\S)*hooks\[sapi_i\]\.cb =\s*reinterpret_cast<decltype\(hooks\[sapi_i\]\.cb\)>\(\s*sapi_bind_thunk_adder\(\s*reinterpret_cast<uintptr_t>\(\s*sapi_structs_hooks\[sapi_i\]\.cb\)\)\))")));
}

TEST(EmitHostSrcTest,
     CallbackWithNullTerminatedStructArrayUsesTypedReadNullTerminatedArray) {
  ir::TypeInfo record_type{
      .kind = ir::TypeKind::kStruct,
      .canonical_name = "const KeyValuePair",
      .is_const = true,
  };
  ir::Parameter cb_param{
      .name = "on_pairs",
      .type = ir::TypeInfo{.kind = ir::TypeKind::kCallback,
                           .canonical_name = "int (*)(const KeyValuePair*)"},
      .payload =
          ir::CallbackParam{
              .callback_parameters =
                  {
                      BufferArg("pairs", std::move(record_type),
                                PointerDir::kIn, ir::bounds::NullTerminated{}),
                  },
          },
  };
  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "eval_key_value_pairs",
      .parameters = {std::move(cb_param)},
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(CollapseWhitespace(*src),
              HasSubstr("sapi::lwbox::ReadNullTerminatedArray<KeyValuePair>("
                        "*sandbox, reinterpret_cast<uintptr_t>(pairs))"));
}

TEST(EmitHostSrcTest,
     CopyFromAndBindNullTerminatedReturnUsesReadNullTerminatedArray) {
  ir::Parameter ret{
      .name = "sapi_ret_arg",
      .type = PointerTo(ScalarType("const enum XmlFilterOp")),
      .is_return_value = true,
      .payload =
          ir::BufferParam{
              .direction = PointerDir::kOut,
              .bounds = ir::bounds::NullTerminated{},
              .context_bound =
                  ContextBoundAnnotations{
                      .copy_from_and_bind =
                          CopyFromAndBindOutPtr{
                              .context = "ctx",
                              .binding_name = "sapi_ret_arg",
                          },
                  },
          },
  };
  ir::Parameter ctx_param{
      .name = "ctx",
      .type = PointerTo(VoidType()),
      .payload =
          ir::OpaquePointerParam{
              .direction = PointerDir::kSandboxOpaque,
          },
  };
  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "get_ctx_ops",
      .return_value = std::move(ret),
      .parameters = {std::move(ctx_param)},
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          HasSubstr("#include <vector>"),
          ContainsRegex(
              R"(sapi::lwbox::ReadNullTerminatedArray\(\s*\*sandbox,\s*sapi_sb_ptr,\s*sizeof\(\*sapi_returned_sb_ptr\)\))"),
          ContainsRegex(
              R"(HostBufferFor\(\s*\*sandbox,\s*ctx,\s*"sapi_ret_arg",\s*sapi_sb_ptr,\s*sapi_remote_arr\.size\(\)\))"),
          HasSubstr("memcpy(sapi_host_copy, sapi_remote_arr.data(), "
                    "sapi_remote_arr.size());"),
          Not(HasSubstr("GetCString"))));
}

TEST(EmitHostSrcTest,
     StructSyncNonCharNullTerminatedMemberUsesNullTerminatedByteSize) {
  ir::Parameter pkt_param{
      .name = "pkt",
      .type = PointerTo(ir::TypeInfo{.kind = ir::TypeKind::kStruct,
                                     .canonical_name = "struct Utf16Packet"}),
      .payload =
          ir::StructSyncParam{
              .direction = PointerDir::kInOut,
              .members =
                  {
                      ir::StructMemberSync{
                          .member_name = "utf16_in",
                          .parent_prefix = "pkt->",
                          .direction = PointerDir::kIn,
                          .bounds = ir::bounds::NullTerminated{},
                      },
                      ir::StructMemberSync{
                          .member_name = "utf16_inout",
                          .parent_prefix = "pkt->",
                          .direction = PointerDir::kInOut,
                          .bounds = ir::bounds::NullTerminated{},
                      },
                  },
          },
  };
  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "process_utf16_packet",
      .parameters = {std::move(pkt_param)},
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(HasSubstr("sapi_member_size_pkt_utf16_in =\n"
                      "        sapi::lwbox::NullTerminatedByteSize("
                      "pkt->utf16_in);"),
            HasSubstr("sapi_member_size_pkt_utf16_inout =\n"
                      "        sapi::lwbox::NullTerminatedByteSize("
                      "pkt->utf16_inout);"),
            HasSubstr("if (pkt->utf16_inout != nullptr &&\n"
                      "        sapi_member_size_pkt_utf16_inout >= "
                      "sizeof(*(pkt->utf16_inout)))"),
            HasSubstr("memset(reinterpret_cast<char*>(pkt->utf16_inout) +\n"
                      "                 sapi_member_size_pkt_utf16_inout - "
                      "sizeof(*(pkt->utf16_inout)),\n"
                      "             0, sizeof(*(pkt->utf16_inout)));"),
            Not(HasSubstr("strlen"))));
}

TEST(EmitHostSrcTest,
     CopyFromAndBindReturnTakesPrecedenceOverSandboxGlobalLifetime) {
  ir::TypeInfo char_type{.kind = ir::TypeKind::kScalar,
                         .canonical_name = "const char",
                         .is_const = true};
  ir::TypeInfo ptr_type{
      .kind = ir::TypeKind::kPointer,
      .canonical_name = "const char *",
      .pointee = std::make_shared<ir::TypeInfo>(char_type),
  };
  ir::TypeInfo void_type{.kind = ir::TypeKind::kVoid, .canonical_name = "void"};
  ir::TypeInfo void_ptr_type{
      .kind = ir::TypeKind::kPointer,
      .canonical_name = "void *",
      .pointee = std::make_shared<ir::TypeInfo>(void_type),
  };

  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "get_ctx_label",
      .return_value =
          ir::Parameter{
              .name = "sapi_ret_arg",
              .type = ptr_type,
              .is_return_value = true,
              .payload =
                  ir::BufferParam{
                      .direction = PointerDir::kOut,
                      .bounds = ir::bounds::NullTerminated{},
                      .lifetime = ir::lifetime::SandboxGlobal{},
                      .context_bound =
                          ContextBoundAnnotations{
                              .copy_from_and_bind =
                                  CopyFromAndBindOutPtr{
                                      .context = "ctx",
                                      .binding_name = "label",
                                  },
                          },
                  },
          },
      .parameters =
          {
              ir::Parameter{
                  .name = "ctx",
                  .type = void_ptr_type,
                  .payload = ir::OpaquePointerParam{},
              },
          },
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          ContainsRegex(
              R"(HostBufferFor\(\s*\*sandbox,\s*ctx,\s*"label",\s*sapi_sb_ptr,)"),
          Not(HasSubstr("GlobalStringRegistry"))));
}

TEST(EmitHostSrcTest, CopyFromAndBindReturnTakesPrecedenceOverAliasLifetime) {
  ir::TypeInfo char_type{.kind = ir::TypeKind::kScalar,
                         .canonical_name = "const char",
                         .is_const = true};
  ir::TypeInfo ptr_type{
      .kind = ir::TypeKind::kPointer,
      .canonical_name = "const char *",
      .pointee = std::make_shared<ir::TypeInfo>(char_type),
  };
  ir::TypeInfo void_type{.kind = ir::TypeKind::kVoid, .canonical_name = "void"};
  ir::TypeInfo void_ptr_type{
      .kind = ir::TypeKind::kPointer,
      .canonical_name = "void *",
      .pointee = std::make_shared<ir::TypeInfo>(void_type),
  };
  ir::BufferParam ret_buf{
      .direction = PointerDir::kOut,
      .bounds = ir::bounds::NullTerminated{},
      .lifetime = ir::lifetime::AliasHostPtr{.host_param_name = "buf"},
      .context_bound = ContextBoundAnnotations{
          .copy_from_and_bind = CopyFromAndBindOutPtr{
              .context = "ctx",
              .binding_name = "label",
          },
      },
  };

  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "get_ctx_alias_label",
      .return_value = ir::Parameter{
          .name = "sapi_ret_arg",
          .type = ptr_type,
          .is_return_value = true,
          .payload = std::move(ret_buf),
      },
      .parameters = {
          ir::Parameter{
              .name = "ctx",
              .type = void_ptr_type,
              .payload = ir::OpaquePointerParam{},
          },
      },
  });
  ASSERT_THAT(src, IsOk());
  // The copy-from-and-bind code needs `<vector>`. `<cstdlib>` and `<cstring>`
  // come with the common header.
  EXPECT_THAT(
      *src,
      AllOf(
          ContainsRegex(
              R"(HostBufferFor\(\s*\*sandbox,\s*ctx,\s*"label",\s*sapi_sb_ptr,)"),
          HasSubstr("#include <vector>"),
          Not(HasSubstr("CHECK_EQ(reinterpret_cast<uintptr_t>(sapi_ret_arg"))));
}

TEST(EmitHostSrcTest,
     RetainedInOutBufferEvaluatesCapacityOnceAndClampsPostCallSync) {
  ir::Parameter data = BufferArg("data", ScalarType("int"), PointerDir::kInOut,
                                 ElemCount("*inout_len"));
  data.As<ir::BufferParam>()->context_bound.retain_and_bind =
      RetainAndBind{.context = "ctx", .binding_name = "payload"};

  ir::Function func{
      .name = "ctx_bind_inout_ints",
      .parameters =
          {
              ir::Parameter{
                  .name = "ctx",
                  .type = PointerTo(VoidType()),
                  .payload =
                      ir::OpaquePointerParam{
                          .direction = PointerDir::kSandboxOpaque,
                      },
              },
              std::move(data),
              BufferArg("inout_len", ScalarType("size_t"), PointerDir::kInOut,
                        ir::bounds::Singleton{}),
          },
  };

  absl::StatusOr<std::string> src = HostSrc(std::move(func));
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          ContainsRegex(
              R"(const size_t sapi_cap_data =\s*\(data != nullptr\)\s*\?\s*\(\(inout_len == nullptr\s*\?\s*0\s*:\s*sandbox->CheckedMultiply\(\s*sizeof\(\*data\),\s*sapi::lwbox::CheckedToSizeT\(\*inout_len\)\)\)\)\s*:\s*0;)"),
          HasSubstr("Allocate(sapi_cap_data, &sapi_sb_ptr)"),
          HasSubstr("if (data != nullptr && sapi_cap_data > 0)"),
          ContainsRegex(
              R"(const size_t sapi_post_size_data =\s*\(inout_len == nullptr\s*\?\s*0\s*:\s*sandbox->CheckedMultiply\(\s*sizeof\(\*data\),\s*sapi::lwbox::CheckedToSizeT\(\*inout_len\)\)\);)"),
          HasSubstr("CHECK_LE(sapi_post_size_data, sapi_cap_data);"),
          HasSubstr("if (sapi_post_size_data > 0)"),
          ContainsRegex(
              R"(RetainPointer\(\s*\*sandbox,\s*ctx,\s*"payload",\s*sapi_tmp_data\.GetRemoteValue\(\),\s*sapi_cap_data\))")));
}

TEST(EmitHostSrcTest,
     InputBufferSizedByDerefGuardsNullAndChecksSignedCountWithoutWriteback) {
  ir::Function func{
      .name = "read_in_buffers_with_deref_counts",
      .parameters =
          {
              BufferArg("elems", ScalarType("const int"), PointerDir::kIn,
                        ElemCount("*inout_count")),
              BufferArg("bytes", ScalarType("const char"), PointerDir::kIn,
                        ByteCount("*inout_bytes")),
              BufferArg("inout_count", ScalarType("int"), PointerDir::kInOut,
                        ir::bounds::Singleton{}),
              BufferArg("inout_bytes", ScalarType("int"), PointerDir::kInOut,
                        ir::bounds::Singleton{}),
          },
  };

  absl::StatusOr<std::string> src = HostSrc(std::move(func));
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          ContainsRegex(
              R"(\(inout_count == nullptr\s*\?\s*0\s*:\s*sandbox->CheckedMultiply\(\s*sizeof\(\*elems\),\s*sapi::lwbox::CheckedToSizeT\(\*inout_count\)\)\))"),
          ContainsRegex(
              R"(\(inout_bytes == nullptr\s*\?\s*0\s*:\s*sapi::lwbox::CheckedToSizeT\(\*inout_bytes\)\))"),
          HasSubstr("sapi_tmp_elems.PtrBefore()"),
          HasSubstr("sapi_tmp_bytes.PtrBefore()"),
          Not(HasSubstr("CopyFromSandbox"))));
}

TEST(EmitHostSrcTest,
     CallbackOutparamCountSiblingZerosOutPtrAndValidatesInOutPtrBounds) {
  ir::Function out_invoker{
      .name = "sapi_invoke_fill_signed_out",
      .parameters =
          {
              ScalarArg("sapi_target", "uintptr_t"),
              BufferArg("buf", ScalarType("int"), PointerDir::kOut,
                        ir::bounds::ElemSizedByOutparam{
                            .outparam_name = "out_count",
                            .capacity_expr = "cap_bytes",
                        }),
              BufferArg("out_count", ScalarType("int"), PointerDir::kOut,
                        ir::bounds::Singleton{}),
              ScalarArg("cap_bytes", "size_t"),
          },
      .invoker_for_typedef = "fill_signed_out",
  };

  absl::StatusOr<std::string> out_src = HostSrc(std::move(out_invoker));
  ASSERT_THAT(out_src, IsOk());
  EXPECT_THAT(
      *out_src,
      AllOf(
          Not(HasSubstr("TransferFromSandboxee(&sapi_arr_out_count.value())")),
          ContainsRegex(
              R"(memset\(sapi_arr_out_count->GetData\(\),\s*0,\s*sapi_arr_out_count->GetSize\(\)\);)"),
          ContainsRegex(
              R"(sapi::lwbox::CheckedToSizeT\(\s*\*sapi_host_out_count\))"),
          HasSubstr("TransferToSandboxee(&sapi_arr_out_count.value())")));

  ir::Function inout_invoker{
      .name = "sapi_invoke_xform_signed_inout",
      .parameters =
          {
              ScalarArg("sapi_target", "uintptr_t"),
              BufferArg("buf", ScalarType("char"), PointerDir::kInOut,
                        ir::bounds::ByteSizedByOutparam{
                            .outparam_name = "inout_len",
                            .capacity_expr = "cap_bytes",
                        }),
              BufferArg("inout_len", ScalarType("int"), PointerDir::kInOut,
                        ir::bounds::Singleton{}),
              ScalarArg("cap_bytes", "size_t"),
          },
      .invoker_for_typedef = "xform_signed_inout",
  };

  absl::StatusOr<std::string> inout_src = HostSrc(std::move(inout_invoker));
  ASSERT_THAT(inout_src, IsOk());
  EXPECT_THAT(
      *inout_src,
      AllOf(
          HasSubstr("TransferFromSandboxee(&sapi_arr_inout_len.value())"),
          ContainsRegex(
              R"(size_t sapi_in_bytes_buf =\s*sapi::lwbox::CheckedToSizeT\(\s*\*sapi_host_inout_len\);)"),
          HasSubstr("CHECK_LE(sapi_in_bytes_buf, sapi_arr_buf->GetSize());"),
          ContainsRegex(
              R"(sapi_host_inout_len == nullptr\s*\?\s*0\s*:\s*sapi::lwbox::CheckedToSizeT\(\s*\*sapi_host_inout_len\))"),
          HasSubstr("CHECK_LE(sapi_out_bytes_buf, sapi_arr_buf->GetSize());")));
}

TEST(EmitHostSrcTest,
     OutparamSizedBufferSyncsOutLengthPtrBothAndGuardsZeroByteCopyFromSandbox) {
  ir::Function func{
      .name = "read_items_or_fail",
      .parameters =
          {
              BufferArg("items", ScalarType("int"), PointerDir::kOut,
                        ir::bounds::ElemSizedByOutparam{
                            .outparam_name = "out_count",
                            .capacity_expr = "cap_bytes"}),
              BufferArg("out_count", ScalarType("size_t"), PointerDir::kOut,
                        ir::bounds::Singleton{}),
              BufferArg("unrelated_out", ScalarType("size_t"), PointerDir::kOut,
                        ir::bounds::Singleton{}),
              ScalarArg("cap_bytes", "size_t"),
          },
  };

  absl::StatusOr<std::string> src = HostSrc(std::move(func));
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          HasSubstr("sapi_tmp_out_count.PtrBoth()"),
          HasSubstr("sapi_tmp_unrelated_out.PtrAfter()"),
          ContainsRegex(
              R"(if \(sapi_final_size > 0\) \{\s*sandbox->Check\(\s*sandbox->rpc_channel\(\)\s*->CopyFromSandbox)")));
}

TEST(EmitHostSrcTest,
     SizedStructSyncGuardsNullPointerRestoreAndSyncsOutputsPostRestore) {
  ir::TypeInfo record_type{
      .kind = ir::TypeKind::kStruct,
      .canonical_name = "Packet",
  };
  ir::Parameter struct_param{
      .name = "items",
      .type = PointerTo(std::move(record_type)),
      .payload =
          ir::StructSyncParam{
              .direction = PointerDir::kInOut,
              .members =
                  {
                      ir::StructMemberSync{
                          .member_name = "data",
                          .parent_prefix = "items->",
                          .direction = PointerDir::kInOut,
                          .bounds =
                              ir::bounds::ElemCount{
                                  .size_expr = "items[sapi_i].len",
                              },
                      },
                  },
              .array_bounds = ir::bounds::ElemCount{.size_expr = "count"},
          },
  };
  ir::Function func{
      .name = "filter_packets",
      .parameters = {std::move(struct_param), ScalarArg("count", "size_t")},
  };

  absl::StatusOr<std::string> src = HostSrc(std::move(func));
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          // A member that the sandboxee clears to `nullptr` stays `nullptr`.
          ContainsRegex(
              R"(if \(items\[sapi_i\]\.data != nullptr\) \{\s*items\[sapi_i\]\.data = sapi_host_ptr_data;\s*\})"),
          // The output buffer syncs back after the restore, only for a
          // non-null member, and only after the post-call size passes the
          // capacity check.
          ContainsRegex(
              R"(items\[sapi_i\]\.data = sapi_host_ptr_data;(\s|\S)*if \(items\[sapi_i\]\.data != nullptr\) \{\s*size_t sapi_post_size(\s|\S)*if \(sapi_post_size > sapi_cap_items_data\[sapi_i\]\)(\s|\S)*SyncFromSandboxToHost\(\s*\*sandbox,\s*sapi_remote_items_data\[sapi_i\],\s*reinterpret_cast<void\*>\(items\[sapi_i\]\.data\),\s*sapi_post_size\))")));
}

TEST(EmitHostSrcTest,
     SizedStructSyncRezerosNullTerminatedInOutAndRetainsMembers) {
  ir::TypeInfo record_type{
      .kind = ir::TypeKind::kStruct,
      .canonical_name = "LabeledSpan",
  };
  ir::Parameter struct_param{
      .name = "slices",
      .type = PointerTo(std::move(record_type)),
      .payload =
          ir::StructSyncParam{
              .direction = PointerDir::kIn,
              .members =
                  {
                      ir::StructMemberSync{
                          .member_name = "label",
                          .parent_prefix = "slices->",
                          .direction = PointerDir::kInOut,
                          .bounds = ir::bounds::NullTerminated{},
                      },
                      ir::StructMemberSync{
                          .member_name = "data",
                          .parent_prefix = "slices->",
                          .direction = PointerDir::kIn,
                          .bounds =
                              ir::bounds::ElemCount{
                                  .size_expr = "slices[sapi_i].len",
                              },
                          .context_bound =
                              ContextBoundAnnotations{
                                  .retain_and_bind =
                                      RetainAndBind{
                                          .context = "$return",
                                          .binding_name = "slices->data",
                                      },
                              },
                      },
                  },
              .array_bounds = ir::bounds::ElemCount{.size_expr = "count"},
          },
  };
  ir::Function func{
      .name = "create_handle",
      .return_value =
          ir::Parameter{
              .name = "sapi_ret_arg",
              .type = PointerTo(ScalarType("void")),
              .is_return_value = true,
              .payload = ir::OpaquePointerParam{.direction =
                                                    PointerDir::kSandboxOpaque},
          },
      .parameters = {std::move(struct_param), ScalarArg("count", "size_t")},
  };

  absl::StatusOr<std::string> src = HostSrc(std::move(func));
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          HasSubstr("sandbox->Check(sandbox->Allocate(&sapi_arr, "
                    "/*automatic_free=*/false));"),
          HasSubstr("memset(reinterpret_cast<char*>(slices[sapi_i].label) +\n"
                    "                   sapi_cap_slices_label[sapi_i] -\n"
                    "                   sizeof(*(slices[sapi_i].label)),\n"
                    "               0, sizeof(*(slices[sapi_i].label)));"),
          ContainsRegex(
              R"(ContextBindingRegistry::Instance\(\)\s*->RetainPointer\(\s*\*sandbox,\s*sapi_ret_arg\.GetValue\(\),\s*absl::StrCat\("slices->data_",\s*sapi_i\),\s*sapi_remote_slices_data\[sapi_i\],\s*sapi_cap_slices_data\[sapi_i\]\);)"),
          HasSubstr("sandbox->Check(sandbox->rpc_channel()->Free(\n"
                    "            reinterpret_cast<void*>("
                    "sapi_remote_slices_data[sapi_i])));")));
}

TEST(EmitHostSrcTest,
     StructSyncAndSizedStructSyncEmitPrefixedSizedByBindingLookups) {
  ir::TypeInfo outer_type{
      .kind = ir::TypeKind::kStruct,
      .canonical_name = "OuterBoundPacket",
  };
  ir::Parameter single_param{
      .name = "pkt",
      .type = PointerTo(outer_type),
      .payload =
          ir::StructSyncParam{
              .direction = PointerDir::kInOut,
              .members =
                  {
                      ir::StructMemberSync{
                          .member_name = "data",
                          .parent_prefix = "pkt->inner.",
                          .direction = PointerDir::kOut,
                          .bounds =
                              ir::bounds::SizedByBinding{
                                  .context_expr =
                                      "sapi::lwbox::CompositeKey("
                                      "pkt->inner.ncid, pkt->inner.varid)",
                                  .binding_name =
                                      "pkt->inner.rows * $elem_count",
                                  .is_elem_sized = true,
                              },
                      },
                  },
          },
  };
  ir::Parameter array_param{
      .name = "pkts",
      .type = PointerTo(std::move(outer_type)),
      .payload =
          ir::StructSyncParam{
              .direction = PointerDir::kInOut,
              .members =
                  {
                      ir::StructMemberSync{
                          .member_name = "data",
                          .parent_prefix = "pkts->inner.",
                          .direction = PointerDir::kOut,
                          .bounds =
                              ir::bounds::SizedByBinding{
                                  .context_expr = "sapi::lwbox::CompositeKey("
                                                  "pkts[sapi_i].inner.ncid, "
                                                  "pkts[sapi_i].inner.varid)",
                                  .binding_name =
                                      "pkts[sapi_i].inner.rows * $elem_count",
                                  .is_elem_sized = true,
                              },
                      },
                  },
              .array_bounds = ir::bounds::ElemCount{.size_expr = "count"},
          },
  };
  ir::Function func{
      .name = "read_bound_packets",
      .parameters = {std::move(single_param), std::move(array_param),
                     ScalarArg("count", "size_t")},
  };

  absl::StatusOr<std::string> src = HostSrc(std::move(func));
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          ContainsRegex(
              R"(sapi::lwbox::CompositeKey\(\s*pkt->inner\.ncid,\s*pkt->inner\.varid\))"),
          HasSubstr("pkt->inner.rows"),
          // The written-back array pins the context key of each element
          // before the call, and the post-call capacity check looks up the
          // binding under the pinned key.
          ContainsRegex(
              R"(sapi_ctx_pkts_inner_d_data\[sapi_i\]\s*=\s*sapi::lwbox::CompositeKey\(\s*pkts\[sapi_i\]\.inner\.ncid,\s*pkts\[sapi_i\]\.inner\.varid\))"),
          ContainsRegex(
              R"(size_t sapi_post_size =[^;]*GetSize\(\s*(\*sandbox,\s*)?sapi_ctx_pkts_inner_d_data\[sapi_i\],\s*"elem_count"\)[^;]*;\s*if \(sapi_post_size > sapi_cap_pkts_inner_d_data\[sapi_i\]\))"),
          HasSubstr("pkts[sapi_i].inner.rows")));
}

TEST(EmitHostSrcTest,
     StructSyncUnsyncedPointerPathsScrubPreCallAndRestoreOrZeroPostCall) {
  auto make_param = [](absl::string_view name, PointerDir dir) {
    return ir::Parameter{
        .name = std::string(name),
        .type = PointerTo(ir::TypeInfo{.kind = ir::TypeKind::kStruct,
                                       .canonical_name = "StreamState"}),
        .payload =
            ir::StructSyncParam{
                .direction = dir,
                .unsynced_pointer_paths = {"raw_ptr", "nested.fn_ptr"},
                .is_shallow = true,
            },
    };
  };

  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "process_streams",
      .parameters =
          {
              make_param("in_s", PointerDir::kIn),
              make_param("inout_s", PointerDir::kInOut),
              make_param("out_s", PointerDir::kOut),
          },
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          // kIn scrubs staging copy pre-call.
          HasSubstr("sapi_tmp_in_s.mutable_data()->raw_ptr = nullptr;"),
          HasSubstr("sapi_tmp_in_s.mutable_data()->nested.fn_ptr = nullptr;"),
          // kInOut scrubs staging copy pre-call and saves + restores host ptrs.
          HasSubstr("sapi_tmp_inout_s.mutable_data()->raw_ptr = nullptr;"),
          HasSubstr(
              "sapi_tmp_inout_s.mutable_data()->nested.fn_ptr = nullptr;"),
          HasSubstr("const auto sapi_unsynced_ptr_inout_s_raw_ptr = "
                    "inout_s->raw_ptr;"),
          ContainsRegex(
              R"(const auto sapi_unsynced_ptr_inout_s_nested_d_fn__ptr =\s*inout_s->nested\.fn_ptr;)"),
          HasSubstr("inout_s->raw_ptr = sapi_unsynced_ptr_inout_s_raw_ptr;"),
          HasSubstr("inout_s->nested.fn_ptr = "
                    "sapi_unsynced_ptr_inout_s_nested_d_fn__ptr;"),
          // kOut clears host pointer fields after copying struct bytes out.
          HasSubstr("*out_s = sapi_tmp_out_s.data();"),
          HasSubstr("out_s->raw_ptr = nullptr;"),
          HasSubstr("out_s->nested.fn_ptr = nullptr;")));
}

TEST(EmitHostSrcTest,
     SizedStructSyncArrayScrubsAndRestoresUnsyncedPointerPaths) {
  ir::Parameter arr_param{
      .name = "items",
      .type = PointerTo(ir::TypeInfo{.kind = ir::TypeKind::kStruct,
                                     .canonical_name = "StreamState"}),
      .payload =
          ir::StructSyncParam{
              .direction = PointerDir::kInOut,
              .unsynced_pointer_paths = {"raw_ptr"},
              .is_shallow = true,
              .array_bounds = ElemCount("count"),
          },
  };
  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "update_items",
      .parameters = {std::move(arr_param), ScalarArg("count", "size_t")},
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          HasSubstr("sapi_structs_items[sapi_i].raw_ptr = nullptr;"),
          HasSubstr(
              "const auto sapi_unsynced_ptr_raw_ptr = items[sapi_i].raw_ptr;"),
          HasSubstr("items[sapi_i].raw_ptr = sapi_unsynced_ptr_raw_ptr;")));
}

TEST(EmitHostSrcTest,
     OutStructAndArrayWithPreInitMembersScrubUnsyncedPointersPreCall) {
  ir::Parameter out_single{
      .name = "out_s",
      .type = PointerTo(ir::TypeInfo{.kind = ir::TypeKind::kStruct,
                                     .canonical_name = "StreamState"}),
      .payload =
          ir::StructSyncParam{
              .direction = PointerDir::kOut,
              .members =
                  {
                      ir::StructMemberSync{
                          .member_name = "buf",
                          .parent_prefix = "out_s->",
                          .direction = PointerDir::kOut,
                          .bounds =
                              ir::bounds::ByteCount{.size_expr = "out_s->len"},
                          .lifetime = ir::lifetime::Malloc{},
                      },
                  },
              .unsynced_pointer_paths = {"raw_ptr"},
          },
  };
  ir::Parameter out_array{
      .name = "out_arr",
      .type = PointerTo(ir::TypeInfo{.kind = ir::TypeKind::kStruct,
                                     .canonical_name = "StreamState"}),
      .payload =
          ir::StructSyncParam{
              .direction = PointerDir::kOut,
              .members =
                  {
                      ir::StructMemberSync{
                          .member_name = "handle",
                          .parent_prefix = "out_arr->",
                          .direction = PointerDir::kSandboxOpaque,
                      },
                  },
              .unsynced_pointer_paths = {"raw_ptr"},
              .array_bounds = ElemCount("count"),
          },
  };
  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "produce_streams",
      .parameters = {std::move(out_single), std::move(out_array),
                     ScalarArg("count", "size_t")},
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          // Single `kOut` struct with `PtrBoth()` scrubs default-initialized
          // unsynced pointers without reading caller's uninitialized `*out_s`.
          HasSubstr("sapi::v::Struct<StreamState> sapi_tmp_out_s("
                    "(StreamState){});"),
          HasSubstr("sapi_tmp_out_s.mutable_data()->raw_ptr = nullptr;"),
          HasSubstr("sapi_tmp_out_s.PtrBoth()"),
          HasSubstr("out_s->raw_ptr = nullptr;"),
          // Sized `kOut` struct array with `PtrBoth()` scrubs default-init
          // unsynced pointers without copying caller's `out_arr[sapi_i]`.
          Not(HasSubstr("sapi_structs_out_arr[sapi_i] = out_arr[sapi_i];")),
          HasSubstr("sapi_structs_out_arr[sapi_i].raw_ptr = nullptr;"),
          HasSubstr("sapi_tmp_out_arr.PtrBoth()"),
          HasSubstr("out_arr[sapi_i].raw_ptr = nullptr;")));
}

TEST(EmitHostSrcTest, StructSyncScrubsInheritedPointersThroughQualifiedPaths) {
  ir::Parameter derived{
      .name = "d",
      .type = PointerTo(ir::TypeInfo{.kind = ir::TypeKind::kStruct,
                                     .canonical_name = "Derived"}),
      .payload =
          ir::StructSyncParam{
              .direction = PointerDir::kInOut,
              .unsynced_pointer_paths = {"::ns::Base::ptr"},
              .is_shallow = true,
          },
  };
  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "update_derived",
      .parameters = {std::move(derived)},
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          HasSubstr("sapi_tmp_d.mutable_data()->::ns::Base::ptr = nullptr;"),
          ContainsRegex(
              R"(const auto sapi_unsynced_ptr_d__c__c_ns_c__c_Base_c__c_ptr =\s*d->::ns::Base::ptr;)"),
          HasSubstr("d->::ns::Base::ptr = "
                    "sapi_unsynced_ptr_d__c__c_ns_c__c_Base_c__c_ptr;")));
}

TEST(EmitHostSrcTest,
     StructSyncSanitizesTemplateAndMultiLevelBaseIdentifierSuffixes) {
  ir::Parameter singleton_derived{
      .name = "d",
      .type = PointerTo(ir::TypeInfo{.kind = ir::TypeKind::kStruct,
                                     .canonical_name = "Derived"}),
      .payload =
          ir::StructSyncParam{
              .direction = PointerDir::kInOut,
              .unsynced_pointer_paths =
                  {
                      "::ns::Box<int>::ptr",
                      "::ns::Box<ns::Tag, 4>::ptr",
                      "::ns::GrandBase::root_ptr",
                  },
              .is_shallow = true,
          },
  };
  ir::Parameter array_derived{
      .name = "items",
      .type = PointerTo(ir::TypeInfo{.kind = ir::TypeKind::kStruct,
                                     .canonical_name = "Derived"}),
      .payload =
          ir::StructSyncParam{
              .direction = PointerDir::kInOut,
              .unsynced_pointer_paths = {"::ns::Box<ns::Tag, 4>::ptr"},
              .is_shallow = true,
              .array_bounds = ElemCount("count"),
          },
  };
  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "update_template_derived",
      .parameters =
          {
              std::move(singleton_derived),
              std::move(array_derived),
              ScalarArg("count", "size_t"),
          },
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          HasSubstr(
              "sapi_tmp_d.mutable_data()->::ns::Box<int>::ptr = nullptr;"),
          HasSubstr("sapi_tmp_d.mutable_data()->::ns::Box<ns::Tag, 4>::ptr = "
                    "nullptr;"),
          HasSubstr("sapi_tmp_d.mutable_data()->::ns::GrandBase::root_ptr = "
                    "nullptr;"),
          ContainsRegex(
              R"(const auto\s+sapi_unsynced_ptr_d__c__c_ns_c__c_Box_x3c_int_x3e__c__c_ptr =\s*d->::ns::Box<int>::ptr;)"),
          ContainsRegex(
              R"(d->::ns::Box<int>::ptr =\s*sapi_unsynced_ptr_d__c__c_ns_c__c_Box_x3c_int_x3e__c__c_ptr;)"),
          ContainsRegex(
              R"(const auto\s+sapi_unsynced_ptr_d__c__c_ns_c__c_Box_x3c_ns_c__c_Tag_x2c__x20_4_x3e__c__c_ptr =\s*d->::ns::Box<ns::Tag, 4>::ptr;)"),
          ContainsRegex(
              R"(const auto\s+sapi_unsynced_ptr_d__c__c_ns_c__c_GrandBase_c__c_root__ptr =\s*d->::ns::GrandBase::root_ptr;)"),
          ContainsRegex(
              R"(sapi_structs_items\[sapi_i\]\.::ns::Box<ns::Tag, 4>::ptr =\s*nullptr;)"),
          ContainsRegex(
              R"(const auto\s+sapi_unsynced_ptr__c__c_ns_c__c_Box_x3c_ns_c__c_Tag_x2c__x20_4_x3e__c__c_ptr =\s*items\[sapi_i\]\.::ns::Box<ns::Tag, 4>::ptr;)"),
          ContainsRegex(
              R"(items\[sapi_i\]\.::ns::Box<ns::Tag, 4>::ptr =\s*sapi_unsynced_ptr__c__c_ns_c__c_Box_x3c_ns_c__c_Tag_x2c__x20_4_x3e__c__c_ptr;)"),
          Not(ContainsRegex(R"(sapi_unsynced_ptr_[A-Za-z0-9_]*[<>,])"))));
}

TEST(EmitHostSrcTest,
     CallbackStructSyncScrubsUnsyncedPointersAndZeroInitsOutStaging) {
  ir::Parameter cb_inout{
      .name = "io_state",
      .type = PointerTo(ir::TypeInfo{.kind = ir::TypeKind::kStruct,
                                     .canonical_name = "MyState"}),
      .payload =
          ir::StructSyncParam{
              .direction = PointerDir::kInOut,
              .unsynced_pointer_paths = {"host_only_ptr"},
              .is_shallow = true,
          },
  };
  ir::Parameter cb_out{
      .name = "out_state",
      .type = PointerTo(ir::TypeInfo{.kind = ir::TypeKind::kStruct,
                                     .canonical_name = "MyState"}),
      .payload =
          ir::StructSyncParam{
              .direction = PointerDir::kOut,
              .unsynced_pointer_paths = {"host_only_ptr"},
              .is_shallow = true,
          },
  };
  ir::Parameter cb_param{
      .name = "cb",
      .type = ir::TypeInfo{.kind = ir::TypeKind::kCallback,
                           .canonical_name = "void (*)(MyState*, MyState*)"},
      .payload =
          ir::CallbackParam{
              .callback_parameters = {std::move(cb_inout), std::move(cb_out)},
          },
  };
  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "run_state_cb",
      .parameters = {std::move(cb_param)},
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          HasSubstr("sapi_host_io_state->host_only_ptr = nullptr;"),
          ContainsRegex(
              R"(memset\(sapi_arr_out_state->GetData\(\),\s*0,\s*sapi_arr_out_state->GetSize\(\)\);)"),
          HasSubstr("sapi_host_out_state->host_only_ptr = nullptr;")));
}

// An `out_ptr` struct with `SANDBOX_OPAQUE_PTR` fields starts zeroed in the
// sandbox, so that an early return of the sandboxee gives null opaque pointers
// to the host instead of uninitialized sandbox memory. This applies to struct
// syncs and to plain struct buffers, for single structs and for arrays.
TEST(EmitHostSrcTest, OutStructsWithSandboxOpaqueFieldsStartZeroedWithPtrBoth) {
  const ir::TypeInfo mixed_type{.kind = ir::TypeKind::kStruct,
                                .canonical_name = "MixedStruct"};
  ir::Parameter shallow{
      .name = "shallow",
      .type = PointerTo(mixed_type),
      .payload =
          ir::StructSyncParam{
              .direction = PointerDir::kOut,
              .unsynced_pointer_paths = {"raw_ptr"},
              .has_sandbox_opaque_fields = true,
              .is_shallow = true,
          },
  };
  ir::Parameter shallow_arr{
      .name = "shallow_arr",
      .type = PointerTo(mixed_type),
      .payload =
          ir::StructSyncParam{
              .direction = PointerDir::kOut,
              .has_sandbox_opaque_fields = true,
              .is_shallow = true,
              .array_bounds = ElemCount("count"),
          },
  };
  auto opaque_out_buffer = [&](absl::string_view name,
                               ir::BufferBounds bounds) {
    ir::Parameter param =
        BufferArg(name, mixed_type, PointerDir::kOut, std::move(bounds));
    param.As<ir::BufferParam>()->has_sandbox_opaque_fields = true;
    return param;
  };
  ir::Parameter mixed = opaque_out_buffer("mixed", ir::bounds::Singleton{});
  ir::Parameter mixed_arr = opaque_out_buffer("mixed_arr", ElemCount("count"));
  ir::Parameter listed = opaque_out_buffer(
      "listed", ir::bounds::ElemSizedByOutparam{.outparam_name = "out_count",
                                                .capacity_expr = "cap_bytes"});
  ir::Parameter retained = opaque_out_buffer("retained", ElemCount("count"));
  retained.As<ir::BufferParam>()->context_bound.retain_and_bind =
      RetainAndBind{.context = "ctx", .binding_name = "slot"};
  // An `out_ptr` struct without `SANDBOX_OPAQUE_PTR` fields keeps `PtrAfter()`.
  ir::Parameter plain =
      BufferArg("plain", mixed_type, PointerDir::kOut, ir::bounds::Singleton{});

  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "init_mixed",
      .parameters =
          {
              ir::Parameter{
                  .name = "ctx",
                  .type = PointerTo(VoidType()),
                  .payload =
                      ir::OpaquePointerParam{
                          .direction = PointerDir::kSandboxOpaque,
                      },
              },
              std::move(shallow),
              std::move(shallow_arr),
              std::move(mixed),
              std::move(mixed_arr),
              std::move(listed),
              BufferArg("out_count", ScalarType("size_t"), PointerDir::kOut,
                        ir::bounds::Singleton{}),
              std::move(retained),
              std::move(plain),
              ScalarArg("count", "size_t"),
              ScalarArg("cap_bytes", "size_t"),
          },
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          // Struct sync: zero-initialized staging, unsynced pointers scrubbed.
          HasSubstr("sapi::v::Struct<MixedStruct> sapi_tmp_shallow("
                    "(MixedStruct){});"),
          ContainsRegex(
              R"(memset\(static_cast<void\*>\(sapi_tmp_shallow\.mutable_data\(\)\),\s*0,\s*sizeof\(MixedStruct\)\);)"),
          HasSubstr("sapi_tmp_shallow.mutable_data()->raw_ptr = nullptr;"),
          HasSubstr("sapi_tmp_shallow.PtrBoth()"),
          // Struct sync array: value-initialized staging, no copy of the
          // caller's uninitialized elements.
          Not(HasSubstr("sapi_structs_shallow_arr[sapi_i] = "
                        "shallow_arr[sapi_i];")),
          ContainsRegex(
              R"(memset\(static_cast<void\*>\(sapi_structs_shallow_arr\.data\(\)\),\s*0,\s*sapi_structs_shallow_arr\.size\(\) \* sizeof\(MixedStruct\)\);)"),
          HasSubstr("sapi_tmp_shallow_arr.PtrBoth()"),
          // Plain single struct: zero-initialized staging.
          HasSubstr("sapi::v::Struct<MixedStruct> sapi_tmp_mixed("
                    "(MixedStruct){});"),
          ContainsRegex(
              R"(memset\(static_cast<void\*>\(sapi_tmp_mixed\.mutable_data\(\)\),\s*0,\s*sizeof\(MixedStruct\)\);)"),
          HasSubstr("sapi_tmp_mixed.PtrBoth()"),
          // Plain struct array: the zeroed host buffer goes in with
          // `PtrBoth()`.
          ContainsRegex(
              R"(memset\(reinterpret_cast<char\*>\(mixed_arr\),\s*0,\s*sapi_tmp_mixed_arr\.GetSize\(\)\);)"),
          HasSubstr("sapi_tmp_mixed_arr.PtrBoth()"),
          // Array sized by an outparam: the full zeroed capacity goes in.
          ContainsRegex(
              R"(memset\(reinterpret_cast<char\*>\(listed\),\s*0,\s*sapi_tmp_listed\.GetSize\(\)\);)"),
          ContainsRegex(
              R"(CopyToSandbox\(\s*reinterpret_cast<uintptr_t>\(sapi_tmp_listed\.GetRemote\(\)\),\s*absl::MakeSpan\(reinterpret_cast<const char\*>\(listed\),\s*sapi_tmp_listed\.GetSize\(\)\)\))"),
          HasSubstr("sapi_tmp_listed.PtrNone()"),
          // Retained array: the full zeroed capacity goes in.
          ContainsRegex(
              R"(memset\(reinterpret_cast<char\*>\(retained\),\s*0,\s*sapi_cap_retained\);)"),
          ContainsRegex(
              R"(CopyToSandbox\(\s*sapi_tmp_retained\.GetRemoteValue\(\),\s*absl::MakeSpan\(reinterpret_cast<const char\*>\(retained\),\s*sapi_cap_retained\)\))"),
          HasSubstr("sapi_tmp_plain.PtrAfter()"),
          Not(HasSubstr("sapi_tmp_plain.mutable_data()"))));
}

// An `out_ptr` struct with caller-allocated member buffers starts as a copy of
// the caller's struct, so it zeroes its `SANDBOX_OPAQUE_PTR` fields before the
// call instead of sending their caller values to the sandboxee.
TEST(EmitHostSrcTest, OutStructWithCallerBuffersZeroesSandboxOpaqueFields) {
  const ir::TypeInfo reader_type{.kind = ir::TypeKind::kStruct,
                                 .canonical_name = "Reader"};
  auto reader_sync = [&](absl::string_view name, ir::BufferBounds bounds) {
    return ir::Parameter{
        .name = std::string(name),
        .type = PointerTo(reader_type),
        .payload =
            ir::StructSyncParam{
                .direction = PointerDir::kOut,
                .members =
                    {
                        ir::StructMemberSync{
                            .member_name = "buf",
                            .parent_prefix = absl::StrCat(name, "->"),
                            .direction = PointerDir::kOut,
                            .bounds = ElemCount(absl::StrCat(name, "->len")),
                        },
                    },
                .has_sandbox_opaque_fields = true,
                .sandbox_opaque_paths = {"handle", "inner.state"},
                .array_bounds = std::move(bounds),
            },
    };
  };
  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "open_readers",
      .parameters =
          {
              reader_sync("reader", ir::bounds::Singleton{}),
              reader_sync("readers", ElemCount("count")),
              ScalarArg("count", "size_t"),
          },
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          ContainsRegex(
              R"(sapi::v::Struct<Reader> sapi_tmp_reader\(reader != nullptr \? \*reader\s*: \(Reader\)\{\}\);)"),
          HasSubstr("sapi_tmp_reader.mutable_data()->handle = {};"),
          HasSubstr("sapi_tmp_reader.mutable_data()->inner.state = {};"),
          Not(HasSubstr("memset(static_cast<void*>(sapi_tmp_reader")),
          HasSubstr("sapi_structs_readers[sapi_i] = readers[sapi_i];"),
          HasSubstr("sapi_structs_readers[sapi_i].handle = {};"),
          HasSubstr("sapi_structs_readers[sapi_i].inner.state = {};")));
}

// An `out_ptr` buffer of structs with `SANDBOX_OPAQUE_PTR` fields also starts
// zeroed in the sandbox behind a multi-level pointer and as a synced struct
// member, of a single struct and of a struct array. The zeroed host buffer goes
// in before the call.
TEST(EmitHostSrcTest, OpaqueOutBuffersBehindPointersAndMembersStartZeroed) {
  const ir::TypeInfo mixed_type{.kind = ir::TypeKind::kStruct,
                                .canonical_name = "MixedStruct"};
  const ir::TypeInfo holder_type{.kind = ir::TypeKind::kStruct,
                                 .canonical_name = "Holder"};
  // `MixedStruct**` with an `in_ptr` outer pointer and an `out_ptr` pointee.
  ir::Parameter mixed_pointee = BufferArg(
      "out_mixed_td", mixed_type, PointerDir::kOut, ir::bounds::Singleton{});
  mixed_pointee.As<ir::BufferParam>()->has_sandbox_opaque_fields = true;
  auto pointee = std::make_shared<ir::Parameter>(std::move(mixed_pointee));
  ir::Parameter pp{
      .name = "pp",
      .type = PointerTo(pointee->type),
      .payload =
          ir::BufferParam{
              .direction = PointerDir::kIn,
              .bounds = ir::bounds::Singleton{},
              .pointee = pointee,
          },
  };
  // Synced `out_ptr` members, with and without `SANDBOX_OPAQUE_PTR` fields.
  auto holder_sync = [&](absl::string_view name, ir::BufferBounds bounds) {
    auto member = [&](absl::string_view member_name, bool opaque) {
      return ir::StructMemberSync{
          .member_name = std::string(member_name),
          .parent_prefix = absl::StrCat(name, "->"),
          .direction = PointerDir::kOut,
          .bounds = ir::bounds::Singleton{},
          .has_sandbox_opaque_fields = opaque,
      };
    };
    ir::StructMemberSync retained = member("retained", true);
    retained.context_bound.retain_and_bind =
        RetainAndBind{.context = "ctx", .binding_name = "slot"};
    return ir::Parameter{
        .name = std::string(name),
        .type = PointerTo(holder_type),
        .payload =
            ir::StructSyncParam{
                .direction = PointerDir::kInOut,
                .members = {member("mixed", true), member("plain", false),
                            std::move(retained)},
                .array_bounds = std::move(bounds),
            },
    };
  };
  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "fill_mixed",
      .parameters =
          {
              ir::Parameter{
                  .name = "ctx",
                  .type = PointerTo(VoidType()),
                  .payload =
                      ir::OpaquePointerParam{
                          .direction = PointerDir::kSandboxOpaque,
                      },
              },
              std::move(pp),
              holder_sync("holder", ir::bounds::Singleton{}),
              holder_sync("holders", ElemCount("count")),
              ScalarArg("count", "size_t"),
          },
  });
  ASSERT_THAT(src, IsOk());
  // The zeroed host buffer goes in between the allocation and the call.
  constexpr absl::string_view kZeroedArrIn =
      R"(memset\(sapi_arr->GetData\(\), 0, sapi_arr->GetSize\(\)\);\s*)"
      R"(sandbox->Check\(sandbox->TransferToSandboxee\(sapi_arr\.get\(\)\)\);)";
  EXPECT_THAT(
      *src,
      AllOf(
          // Multi-level pointer: the `out_ptr` pointee.
          ContainsRegex(absl::StrCat(
              R"(Allocate\(sapi_arr\.get\(\), /\*automatic_free=\*/true\)\);\s*)",
              kZeroedArrIn, R"(\s*sapi_remote_pp = )")),
          // Members of a single struct.
          ContainsRegex(
              R"(memset\(reinterpret_cast<char\*>\(holder->mixed\), 0,\s*sapi_member_size_holder_mixed\);\s*sandbox->Check\(\s*sandbox->rpc_channel\(\)\s*->CopyToSandbox\(\s*reinterpret_cast<uintptr_t>\(sapi_sb_copy_holder_mixed\))"),
          ContainsRegex(
              R"(memset\(reinterpret_cast<char\*>\(holder->retained\), 0,\s*sapi_member_size_holder_retained\);)"),
          Not(HasSubstr("memset(reinterpret_cast<char*>(holder->plain)")),
          Not(ContainsRegex(
              R"(CopyToSandbox\(\s*reinterpret_cast<uintptr_t>\(sapi_sb_copy_holder_plain\))")),
          // Members of the struct array elements.
          ContainsRegex(absl::StrCat(
              R"(sapi_cap_holders_mixed\[sapi_i\] = sapi_arr->GetSize\(\);\s*)",
              R"(sandbox->Check\(\s*sandbox->Allocate\(sapi_arr\.get\(\), )",
              R"(/\*automatic_free=\*/true\)\);\s*)", kZeroedArrIn)),
          ContainsRegex(
              R"(/\*automatic_free=\*/false\)\);\s*memset\(sapi_arr\.GetData\(\), 0, sapi_arr\.GetSize\(\)\);\s*sandbox->Check\(sandbox->TransferToSandboxee\(&sapi_arr\)\);)"),
          Not(ContainsRegex(absl::StrCat(
              R"(sapi_cap_holders_plain\[sapi_i\] = sapi_arr->GetSize\(\);\s*)",
              R"(sandbox->Check\(\s*sandbox->Allocate\(sapi_arr\.get\(\), )",
              R"(/\*automatic_free=\*/true\)\);\s*memset)")))));
}

TEST(EmitHostSrcTest, NullTerminatedStructArrayZeroesTrailingSentinel) {
  ir::Parameter ops{
      .name = "ops",
      .type = PointerTo(ir::TypeInfo{.kind = ir::TypeKind::kStruct,
                                     .canonical_name = "const OpEntry",
                                     .is_const = true}),
      .payload =
          ir::StructSyncParam{
              .direction = PointerDir::kIn,
              .unsynced_pointer_paths = {"host_ptr"},
              .is_shallow = true,
              .array_bounds = ir::bounds::NullTerminated{},
          },
  };
  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "apply_ops",
      .parameters = {std::move(ops)},
  });
  ASSERT_THAT(src, IsOk());
  // `std::vector` runs default member initializers on the sentinel, which the
  // per-element scrub loop never visits. Thus, all its bytes are zeroed after
  // the loop and before the array goes to the sandboxee.
  const size_t scrub_pos =
      src->find("sapi_structs_ops[sapi_i].host_ptr = nullptr;");
  const size_t sentinel_pos = src->find(
      "memset(static_cast<void*>(&sapi_structs_ops[sapi_count_ops]), 0,");
  const size_t transfer_pos = src->find("sapi::v::Array<char> sapi_tmp_ops(");
  ASSERT_NE(scrub_pos, std::string::npos);
  ASSERT_NE(sentinel_pos, std::string::npos);
  ASSERT_NE(transfer_pos, std::string::npos);
  EXPECT_LT(scrub_pos, sentinel_pos);
  EXPECT_LT(sentinel_pos, transfer_pos);
  EXPECT_THAT(
      *src,
      ContainsRegex(
          R"(memset\(static_cast<void\*>\(&sapi_structs_ops\[sapi_count_ops\]\),\s*0,\s*sizeof\(OpEntry\)\);)"));
}

TEST(EmitHostSrcTest, CallbackOnlyOutStructZeroesCallbackFieldsBeforeCall) {
  ir::Parameter hooks_out{
      .name = "out_hooks",
      .type = PointerTo(ir::TypeInfo{.kind = ir::TypeKind::kStruct,
                                     .canonical_name = "CalculatorHooks"}),
      .payload =
          ir::StructSyncParam{
              .direction = PointerDir::kOut,
              .callbacks =
                  {
                      ir::StructCallbackField{
                          .member_name = "combine",
                          .typedef_name = "adder",
                      },
                  },
          },
  };
  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "get_hooks",
      .parameters = {std::move(hooks_out)},
  });
  ASSERT_THAT(src, IsOk());
  // The staging copy goes in with `PtrBoth()`. Its callback field must not
  // keep a default member initializer that points into the host.
  const size_t zero_pos =
      src->find("sapi_tmp_out_hooks.mutable_data()->combine = nullptr;");
  const size_t call_pos = src->find("api.sapi_wrapper_get_hooks(");
  ASSERT_NE(zero_pos, std::string::npos);
  ASSERT_NE(call_pos, std::string::npos);
  EXPECT_LT(zero_pos, call_pos);
  EXPECT_THAT(*src, AllOf(HasSubstr("sapi::v::Struct<CalculatorHooks> "
                                    "sapi_tmp_out_hooks((CalculatorHooks){});"),
                          HasSubstr("sapi_tmp_out_hooks.PtrBoth()")));
}

TEST(EmitHostSrcTest,
     CompileCheckedSizeExprHandlesPrecedenceSubtractionAndTernary) {
  ir::Function func{
      .name = "compute_slice",
      .parameters =
          {
              BufferArg("buf", ScalarType("uint8_t"), PointerDir::kIn,
                        ByteCount("header + rows * cols - 1")),
              BufferArg("non_empty", ScalarType("int"), PointerDir::kIn,
                        ElemCount("ndims > 0 ? ndims * 2 : 1")),
              // A `*` after `sizeof` is a dereference, and a `*` before `)` is
              // a pointer declarator. Neither one is a multiplication.
              BufferArg("deref_size", ScalarType("uint8_t"), PointerDir::kIn,
                        ByteCount("sizeof *buf")),
              BufferArg("by_ptr_width", ScalarType("int"), PointerDir::kIn,
                        ElemCount("sizeof(void*) == 8 ? rows : cols")),
              BufferArg("by_ptr_cast", ScalarType("int"), PointerDir::kIn,
                        ElemCount("(char*)buf != nullptr ? rows : cols")),
              ScalarArg("header", "int"),
              ScalarArg("rows", "int"),
              ScalarArg("cols", "int"),
              ScalarArg("ndims", "int"),
          },
  };
  absl::StatusOr<std::string> src = HostSrc(std::move(func));
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          ContainsRegex(
              R"(sapi::lwbox::CheckedSub\(\s*sapi::lwbox::CheckedAdd\(\s*sapi::lwbox::CheckedToSizeT\(header\),\s*sapi::lwbox::CheckedMultiply\(\s*sapi::lwbox::CheckedToSizeT\(rows\),\s*sapi::lwbox::CheckedToSizeT\(cols\)\)\),\s*1\))"),
          ContainsRegex(
              R"(ndims > 0\s*\?\s*sapi::lwbox::CheckedMultiply\(\s*sapi::lwbox::CheckedToSizeT\(ndims\),\s*2\)\s*:\s*1)"),
          ContainsRegex(R"(\(deref_size\)\),\s*sizeof\s*\*\s*buf\))"),
          ContainsRegex(
              R"(sizeof\(void\s*\*\)\s*==\s*8\s*\?\s*sapi::lwbox::CheckedToSizeT\(rows\)\s*:\s*sapi::lwbox::CheckedToSizeT\(cols\))"),
          ContainsRegex(
              R"(\(char\s*\*\)buf\s*!=\s*nullptr\s*\?\s*sapi::lwbox::CheckedToSizeT\(rows\)\s*:\s*sapi::lwbox::CheckedToSizeT\(cols\))")));
}

TEST(EmitHostSrcTest, CompileCheckedSizeExprRejectsUncheckableOperators) {
  // Each size expression either lowers into checked `size_t` arithmetic or
  // becomes an expression that fails to compile. No expression falls back to
  // unchecked native arithmetic.
  ir::Function func{
      .name = "uncheckable_sizes",
      .parameters =
          {
              BufferArg("divided", ScalarType("uint8_t"), PointerDir::kIn,
                        ByteCount("total / parts")),
              BufferArg("aligned", ScalarType("uint8_t"), PointerDir::kIn,
                        ByteCount("(total + 3) & ~3")),
              BufferArg("modulo", ScalarType("uint8_t"), PointerDir::kIn,
                        ByteCount("total % parts")),
              BufferArg("shifted", ScalarType("uint8_t"), PointerDir::kIn,
                        ByteCount("total << 1")),
              BufferArg("cond_math", ScalarType("uint8_t"), PointerDir::kIn,
                        ByteCount("total * parts > 0 ? total : 0")),
              BufferArg("negated", ScalarType("uint8_t"), PointerDir::kIn,
                        ByteCount("-total")),
              // An operator or cast that runs before `CheckedToSizeT` cannot be
              // checked and must fail compilation.
              BufferArg("cast_sum", ScalarType("uint8_t"), PointerDir::kIn,
                        ByteCount("(size_t)(total + parts)")),
              BufferArg("c_cast_narrow", ScalarType("uint8_t"), PointerDir::kIn,
                        ByteCount("(uint32_t)total")),
              BufferArg("c_cast_paren", ScalarType("uint8_t"), PointerDir::kIn,
                        ByteCount("(uint32_t)(total)")),
              BufferArg("func_cast", ScalarType("uint8_t"), PointerDir::kIn,
                        ByteCount("uint32_t(total)")),
              BufferArg("brace_cast", ScalarType("uint8_t"), PointerDir::kIn,
                        ByteCount("uint32_t{total}")),
              BufferArg("ptr_cast", ScalarType("uint8_t"), PointerDir::kIn,
                        ByteCount("*(int*)cursor")),
              BufferArg("call_product", ScalarType("uint8_t"), PointerDir::kIn,
                        ByteCount("std::max(total, parts * 2)")),
              BufferArg("index_diff", ScalarType("uint8_t"), PointerDir::kIn,
                        ByteCount("lens[parts - 1]")),
              BufferArg("digit_sep_sum", ScalarType("uint8_t"), PointerDir::kIn,
                        ByteCount("1'000 + total")),
              BufferArg("digit_sep_bitand", ScalarType("uint8_t"),
                        PointerDir::kIn, ByteCount("1'000 + (total & parts)")),
              // A unary `*` or parenthesized array base is not arithmetic, so
              // these subscripts remain checked leaves.
              BufferArg("index_deref", ScalarType("uint8_t"), PointerDir::kIn,
                        ByteCount("lens[*cursor]")),
              BufferArg("paren_base", ScalarType("uint8_t"), PointerDir::kIn,
                        ByteCount("(lens)[0]")),
              // A checked call stays verbatim only if its arguments (also in
              // nested checked calls) cannot run unchecked arithmetic.
              BufferArg("call_arg_math", ScalarType("uint8_t"), PointerDir::kIn,
                        ByteCount("sapi::lwbox::Product(lens, parts * 2)")),
              BufferArg(
                  "nested_call_arg_math", ScalarType("uint8_t"),
                  PointerDir::kIn,
                  ByteCount("sapi::lwbox::CheckedAdd("
                            "sapi::lwbox::CheckedToSizeT(total * parts), 1)")),
              BufferArg(
                  "lowered_call", ScalarType("uint8_t"), PointerDir::kIn,
                  ByteCount("sapi::lwbox::CheckedMultiply("
                            "sapi::lwbox::CheckedToSizeT(total), "
                            "(parts > 0 ? sapi::lwbox::CheckedToSizeT(parts) "
                            ": 1))")),
              ScalarArg("total", "size_t"),
              ScalarArg("parts", "size_t"),
              BufferArg("lens", ScalarType("size_t"), PointerDir::kIn,
                        ElemCount("parts")),
              BufferArg("cursor", ScalarType("size_t"), PointerDir::kIn,
                        ir::bounds::Singleton{}),
          },
  };
  absl::StatusOr<std::string> src = HostSrc(std::move(func));
  ASSERT_THAT(src, IsOk());
  // The generated code is formatted, which splits long string literals across
  // lines. Join the pieces again before matching the messages.
  std::string joined;
  for (size_t i = 0; i < src->size(); ++i) {
    if ((*src)[i] == '"') {
      size_t next = i + 1;
      while (next < src->size() && absl::ascii_isspace((*src)[next])) {
        ++next;
      }
      if (next < src->size() && (*src)[next] == '"' &&
          absl::StrContains(src->substr(i, next - i), '\n')) {
        i = next;
        continue;
      }
    }
    joined.push_back((*src)[i]);
  }
  EXPECT_THAT(
      joined,
      AllOf(
          ContainsRegex(
              R"(sapi::lwbox::CheckedDivide\(\s*sapi::lwbox::CheckedToSizeT\(total\),\s*sapi::lwbox::CheckedToSizeT\(parts\)\))"),
          ContainsRegex(
              R"(sapi::lwbox::CheckedAdd\(\s*1'000,\s*sapi::lwbox::CheckedToSizeT\(total\)\))"),
          HasSubstr("cannot overflow-check size expression '(total + 3) & ~3': "
                    "operator '&' is not supported"),
          HasSubstr("cannot overflow-check size expression 'total % parts': "
                    "operator '%' is not supported"),
          HasSubstr("cannot overflow-check size expression 'total << 1': "
                    "operator '<<' is not supported"),
          HasSubstr("cannot overflow-check size expression 'total * parts > 0 "
                    "? total : 0': the condition uses arithmetic operator "
                    "'*'"),
          HasSubstr("cannot overflow-check size expression '-total': a "
                    "negated value is not a size"),
          HasSubstr("cannot overflow-check size expression "
                    "'(size_t)(total + parts)': operator '+' is inside a "
                    "call, cast, or subscript"),
          HasSubstr("cannot overflow-check size expression '(uint32_t)total': "
                    "cast '(uint32_t)' is not supported"),
          HasSubstr("cannot overflow-check size expression "
                    "'(uint32_t)(total)': cast '(uint32_t)' is not supported"),
          HasSubstr("cannot overflow-check size expression 'uint32_t(total)': "
                    "cast 'uint32_t' is not supported"),
          HasSubstr("cannot overflow-check size expression 'uint32_t{total}': "
                    "braced expressions are not supported"),
          HasSubstr("cannot overflow-check size expression '*(int*)cursor': "
                    "cast '(int*)' is not supported"),
          HasSubstr("cannot overflow-check size expression "
                    "'std::max(total, parts * 2)': operator '*' is inside a "
                    "call, cast, or subscript"),
          HasSubstr("cannot overflow-check size expression 'lens[parts - 1]': "
                    "operator '-' is inside a call, cast, or subscript"),
          HasSubstr("cannot overflow-check size expression 'total & parts': "
                    "operator '&' is not supported"),
          ContainsRegex(
              R"(sapi::lwbox::CheckedAdd\(\s*1'000,\s*\(\[\]\(\)\s*->\s*size_t)"),
          ContainsRegex(
              R"(sapi::lwbox::CheckedToSizeT\(\s*lens\[\*cursor\]\))"),
          ContainsRegex(R"(sapi::lwbox::CheckedToSizeT\(\s*\(lens\)\[0\]\))"),
          HasSubstr("cannot overflow-check size expression "
                    "'sapi::lwbox::Product(lens, parts * 2)': operator '*' is "
                    "inside a call, cast, or subscript"),
          HasSubstr("cannot overflow-check size expression "
                    "'sapi::lwbox::CheckedAdd(sapi::lwbox::CheckedToSizeT("
                    "total * parts), 1)': operator '*' is inside a call, "
                    "cast, or subscript"),
          ContainsRegex(
              R"(\(lowered_call\)\),\s*sapi::lwbox::CheckedMultiply\(\s*sapi::lwbox::CheckedToSizeT\(total\),\s*\(parts\s*>\s*0\s*\?\s*sapi::lwbox::CheckedToSizeT\(parts\)\s*:\s*1\)\))"),
          Not(HasSubstr("CheckedToSizeT((total + 3) & ~3)")),
          Not(HasSubstr("CheckedToSizeT(total % parts)")),
          Not(HasSubstr("CheckedToSizeT((size_t)(total + parts))")),
          Not(HasSubstr("CheckedToSizeT((uint32_t)total)")),
          Not(HasSubstr("CheckedToSizeT((uint32_t)(total))")),
          Not(HasSubstr("CheckedToSizeT(uint32_t(total))")),
          Not(HasSubstr("CheckedToSizeT(uint32_t{total})")),
          Not(HasSubstr("CheckedToSizeT(std::max(total, parts * 2))")),
          Not(HasSubstr("CheckedToSizeT(lens[parts - 1])")),
          Not(HasSubstr("CheckedToSizeT(1'000 + (total & parts))"))));
}

TEST(EmitHostSrcTest,
     CopyFromAndBindOutPtrRecomputesSizeAndGuardsNullableOutparam) {
  ir::Parameter ret{
      .name = "sapi_ret_arg",
      .type = PointerTo(ScalarType("const int")),
      .is_return_value = true,
      .payload =
          ir::BufferParam{
              .direction = PointerDir::kOut,
              // Parentheses must not drop the null check of `out_count`.
              .bounds = ElemCount("(*out_count)"),
              .context_bound =
                  ContextBoundAnnotations{
                      .copy_from_and_bind =
                          CopyFromAndBindOutPtr{
                              .context = "ctx",
                              .binding_name = "decoded_ints",
                          },
                  },
          },
  };
  ir::Parameter ctx_param{
      .name = "ctx",
      .type = PointerTo(VoidType()),
      .payload =
          ir::OpaquePointerParam{.direction = PointerDir::kSandboxOpaque},
  };
  ir::Parameter out_count =
      BufferArg("out_count", ScalarType("int"), PointerDir::kOut,
                ir::bounds::Singleton{});
  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "decode_ctx_ints",
      .return_value = std::move(ret),
      .parameters = {std::move(ctx_param), std::move(out_count)},
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          ContainsRegex(
              R"(size_t sapi_binding_size =\s*sandbox->CheckedMultiply\(\s*sizeof\(\*sapi_returned_sb_ptr\),\s*\(\(out_count == nullptr\s*\?\s*0\s*:\s*sapi::lwbox::CheckedToSizeT\(\*out_count\)\)\)\);)"),
          ContainsRegex(
              R"(HostBufferFor\(\s*\*sandbox,\s*ctx,\s*"decoded_ints",\s*sapi_sb_ptr,\s*sapi_binding_size\))"),
          ContainsRegex(
              R"(SyncFromSandboxToHost\(\s*\*sandbox,\s*sapi_sb_ptr,\s*sapi_host_copy,\s*sapi_binding_size\))")));
}

// A bound return buffer sized by an out-parameter reads its size from that
// out-parameter. A null out-parameter gives a size of 0.
TEST(EmitHostSrcTest, CopyFromAndBindReturnSizedByOutparamReadsOutparam) {
  auto host_src_for = [](ir::BufferBounds bounds) {
    ir::Parameter ret{
        .name = "sapi_ret_arg",
        .type = PointerTo(ScalarType("const int")),
        .is_return_value = true,
        .payload =
            ir::BufferParam{
                .direction = PointerDir::kOut,
                .bounds = std::move(bounds),
                .context_bound =
                    ContextBoundAnnotations{
                        .copy_from_and_bind =
                            CopyFromAndBindOutPtr{
                                .context = "ctx",
                                .binding_name = "ints",
                            },
                    },
            },
    };
    ir::Parameter ctx_param{
        .name = "ctx",
        .type = PointerTo(VoidType()),
        .payload =
            ir::OpaquePointerParam{.direction = PointerDir::kSandboxOpaque},
    };
    return HostSrc(ir::Function{
        .name = "get_ints",
        .return_value = std::move(ret),
        .parameters = {std::move(ctx_param),
                       BufferArg("out_count", ScalarType("size_t"),
                                 PointerDir::kOut, ir::bounds::Singleton{})},
    });
  };

  absl::StatusOr<std::string> elem_src = host_src_for(
      ir::bounds::ElemSizedByOutparam{.outparam_name = "out_count"});
  ASSERT_THAT(elem_src, IsOk());
  EXPECT_THAT(
      *elem_src,
      ContainsRegex(
          R"(size_t sapi_binding_size =\s*\(out_count == nullptr\s*\?\s*0\s*:\s*sandbox->CheckedMultiply\(\s*sizeof\(\*sapi_returned_sb_ptr\),\s*sapi::lwbox::CheckedToSizeT\(\*out_count\)\)\);)"));

  absl::StatusOr<std::string> byte_src = host_src_for(
      ir::bounds::ByteSizedByOutparam{.outparam_name = "out_count"});
  ASSERT_THAT(byte_src, IsOk());
  EXPECT_THAT(
      *byte_src,
      ContainsRegex(
          R"(size_t sapi_binding_size =\s*\(out_count == nullptr\s*\?\s*0\s*:\s*sapi::lwbox::CheckedToSizeT\(\*out_count\)\);)"));
}

TEST(EmitHostSrcTest, OutSlotsAndStructSyncWithCallbacksOrOpaqueUsePtrBoth) {
  ir::Parameter hooks_out{
      .name = "out_hooks",
      .type = PointerTo(ir::TypeInfo{.kind = ir::TypeKind::kStruct,
                                     .canonical_name = "CalculatorHooks"}),
      .payload =
          ir::StructSyncParam{
              .direction = PointerDir::kOut,
              .callbacks =
                  {
                      ir::StructCallbackField{
                          .member_name = "combine",
                          .typedef_name = "adder",
                      },
                  },
          },
  };
  ir::Parameter ctx_param{
      .name = "ctx",
      .type = PointerTo(VoidType()),
      .payload =
          ir::OpaquePointerParam{.direction = PointerDir::kSandboxOpaque},
  };
  ir::Parameter bound_out =
      BufferArg("bound_buf", ScalarType("const char"), PointerDir::kOut,
                ir::bounds::Singleton{});
  bound_out.As<ir::BufferParam>()->context_bound.copy_from_and_bind =
      CopyFromAndBindOutPtr{.context = "ctx", .binding_name = "slot"};

  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "populate_outputs",
      .parameters =
          {
              std::move(ctx_param),
              std::move(hooks_out),
              std::move(bound_out),
          },
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(*src, AllOf(HasSubstr("sapi_tmp_out_hooks.PtrBoth()"),
                          HasSubstr("sapi_tmp_bound_buf.PtrBoth()")));
}

TEST(EmitHostSrcTest, AliasHostPtrReturnVerifiesRemoteIdentity) {
  ir::Parameter ret{
      .name = "sapi_ret_arg",
      .type = PointerTo(ScalarType("char")),
      .is_return_value = true,
      .payload =
          ir::BufferParam{
              .direction = PointerDir::kOut,
              .bounds = ir::bounds::Singleton{},
              .lifetime = ir::lifetime::AliasHostPtr{.host_param_name = "dst"},
          },
  };
  ir::Parameter dst =
      BufferArg("dst", ScalarType("char"), PointerDir::kInOut, ByteCount("n"));
  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "fill_and_return_dst",
      .return_value = ret,
      .parameters = {std::move(dst), ScalarArg("n", "size_t")},
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(HasSubstr("CHECK_EQ(reinterpret_cast<uintptr_t>(sapi_ret_arg."
                      "GetValue()),"),
            HasSubstr("reinterpret_cast<uintptr_t>(sapi_tmp_dst.GetRemote()))"),
            HasSubstr("return sapi_ret_arg.GetValue() ? dst : nullptr;")));

  // A retained `dst` (`SANDBOX_RETAIN_AND_BIND`) is a `sapi::v::RemotePtr`, so
  // the return must match its remote address value.
  ir::Parameter retained_dst =
      BufferArg("dst", ScalarType("char"), PointerDir::kInOut, ByteCount("n"));
  retained_dst.As<ir::BufferParam>()->context_bound.retain_and_bind =
      RetainAndBind{.context = "ctx", .binding_name = "dst"};
  absl::StatusOr<std::string> retained_src = HostSrc(ir::Function{
      .name = "fill_and_return_retained_dst",
      .return_value = std::move(ret),
      .parameters =
          {
              ir::Parameter{
                  .name = "ctx",
                  .type = PointerTo(VoidType()),
                  .payload =
                      ir::OpaquePointerParam{
                          .direction = PointerDir::kSandboxOpaque,
                      },
              },
              std::move(retained_dst),
              ScalarArg("n", "size_t"),
          },
  });
  ASSERT_THAT(retained_src, IsOk());
  EXPECT_THAT(
      *retained_src,
      AllOf(
          ContainsRegex(
              R"(CHECK_EQ\(reinterpret_cast<uintptr_t>\(sapi_ret_arg\.GetValue\(\)\),\s*sapi_tmp_dst\.GetRemoteValue\(\)\);)"),
          Not(HasSubstr("sapi_tmp_dst.GetRemote()")),
          HasSubstr("return sapi_ret_arg.GetValue() ? dst : nullptr;")));
}

TEST(EmitHostSrcTest, NullTerminatedInputCStringIsNullGuardedWithOptional) {
  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "log_name",
      .parameters =
          {
              BufferArg("name", ScalarType("const char"), PointerDir::kIn,
                        ir::bounds::NullTerminated{}),
          },
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(HasSubstr("#include <optional>"),
            HasSubstr("std::optional<sapi::v::ConstCStr> sapi_tmp_name;"),
            HasSubstr("if (name != nullptr) {"),
            HasSubstr("sapi_tmp_name.emplace(name);"),
            HasSubstr("sapi_tmp_name ? sapi_tmp_name->PtrBefore() : nullptr"),
            Not(HasSubstr("sapi::v::ConstCStr sapi_tmp_name(name);"))));
}

TEST(EmitHostSrcTest, AliasHostPtrReturnWorksWithOptionalConstCStr) {
  ir::Parameter ret{
      .name = "sapi_ret_arg",
      .type = PointerTo(ScalarType("const char")),
      .is_return_value = true,
      .payload =
          ir::BufferParam{
              .direction = PointerDir::kOut,
              .bounds = ir::bounds::Singleton{},
              .lifetime = ir::lifetime::AliasHostPtr{.host_param_name = "s"},
          },
  };
  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "identity_cstr",
      .return_value = std::move(ret),
      .parameters =
          {
              BufferArg("s", ScalarType("const char"), PointerDir::kIn,
                        ir::bounds::NullTerminated{}),
          },
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          ContainsRegex(
              R"(reinterpret_cast<uintptr_t>\(\s*sapi_tmp_s \? sapi_tmp_s->GetRemote\(\)\s*: nullptr\))"),
          Not(HasSubstr("sapi_tmp_s.GetRemote()")),
          HasSubstr("return sapi_ret_arg.GetValue() ? s : nullptr;")));
}

TEST(EmitHostSrcTest, OutSingletonPlainStructValueInitializesWithoutReading) {
  ir::TypeInfo plain_struct{.kind = ir::TypeKind::kStruct,
                            .canonical_name = "PlainRecord"};
  absl::StatusOr<std::string> src = HostSrc(ir::Function{
      .name = "fill_records",
      .parameters =
          {
              BufferArg("out_rec", plain_struct, PointerDir::kOut,
                        ir::bounds::Singleton{}),
              BufferArg("in_rec", plain_struct, PointerDir::kIn,
                        ir::bounds::Singleton{}),
              BufferArg("inout_rec", plain_struct, PointerDir::kInOut,
                        ir::bounds::Singleton{}),
          },
  });
  ASSERT_THAT(src, IsOk());
  EXPECT_THAT(
      *src,
      AllOf(
          HasSubstr("sapi::v::Struct<PlainRecord> sapi_tmp_out_rec("
                    "(PlainRecord){});"),
          Not(HasSubstr("out_rec != nullptr ? *out_rec")),
          HasSubstr(
              "out_rec == nullptr ? nullptr : sapi_tmp_out_rec.PtrAfter()"),
          Not(HasSubstr("sapi_tmp_out_rec.PtrBoth()")),
          Not(HasSubstr("memset(static_cast<void*>(sapi_tmp_out_rec")),
          ContainsRegex(
              R"(sapi::v::Struct<PlainRecord> sapi_tmp_in_rec\(\s*in_rec != nullptr \? \*in_rec : \(PlainRecord\)\{\}\);)"),
          ContainsRegex(
              R"(sapi::v::Struct<PlainRecord> sapi_tmp_inout_rec\(\s*inout_rec != nullptr \? \*inout_rec : \(PlainRecord\)\{\}\);)")));
}

}  // namespace
}  // namespace sapi
