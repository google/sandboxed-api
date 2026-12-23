// Copyright 2019 Google LLC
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

#include <fcntl.h>
#include <limits.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "benchmark/benchmark.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "sandboxed_api/call.h"
#include "sandboxed_api/examples/stringop/stringop-sapi.sapi.h"
#include "sandboxed_api/examples/stringop/stringop_params.pb.h"
#include "sandboxed_api/examples/sum/sum-sapi.sapi.h"
#include "sandboxed_api/lenval_core.h"
#include "sandboxed_api/passthrough_backend.h"
#include "sandboxed_api/rpcchannel.h"
#include "sandboxed_api/sandbox.h"
#include "sandboxed_api/sandbox2/result.h"
#include "sandboxed_api/sandbox_config.h"
#include "sandboxed_api/testing.h"
#include "sandboxed_api/tests/sapi_test-sapi.sapi.h"
#include "sandboxed_api/transaction.h"
#include "sandboxed_api/util/fileops.h"
#include "sandboxed_api/util/thread.h"
#include "sandboxed_api/var_abstract.h"
#include "sandboxed_api/var_array.h"
#include "sandboxed_api/var_callback.h"
#include "sandboxed_api/var_int.h"
#include "sandboxed_api/var_lenval.h"
#include "sandboxed_api/var_proto.h"
#include "sandboxed_api/var_ptr.h"
#include "sandboxed_api/var_reg.h"
#include "sandboxed_api/var_struct.h"

namespace sapi {

class Sandbox2BackendPeer {
 public:
  static size_t NumThreadLocalChannels(const Sandbox2Backend& backend) {
    return backend.NumThreadLocalChannels();
  }
};

namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::ContainerEq;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Gt;
using ::testing::HasSubstr;
using ::testing::IsNull;
using ::testing::NotNull;

// Functions that will be used during the benchmarks:

// Function causing no load in the sandboxee.
absl::Status InvokeNop(SandboxBase* sandbox) {
  StringopApi api(sandbox);
  return api.nop();
}

// Function that makes use of our special protobuf (de)-serialization code
// inside SAPI (including the back-synchronization of the structure).
absl::Status InvokeStringReversal(SandboxBase* sandbox) {
  StringopApi api(sandbox);
  stringop::StringReverse proto;
  proto.set_input("Hello");
  ABSL_ASSIGN_OR_RETURN(auto pp,
                        v::Proto<stringop::StringReverse>::FromMessage(proto));
  ABSL_ASSIGN_OR_RETURN(int return_code, api.pb_reverse_string(pp.PtrBoth()));
  TRANSACTION_FAIL_IF_NOT(return_code != 0, "pb_reverse_string failed");
  ABSL_ASSIGN_OR_RETURN(auto pb_result, pp.GetMessage());
  TRANSACTION_FAIL_IF_NOT(pb_result.output() == "olleH", "Incorrect output");
  return absl::OkStatus();
}

// Benchmark functions:

// Restart SAPI sandbox by letting the sandbox object go out of scope.
// Minimal case for measuring the minimum overhead of restarting the sandbox.
void BenchmarkSandboxRestartOverhead(benchmark::State& state) {
  for (auto _ : state) {
    BasicTransaction st(std::make_unique<StringopSandbox>());
    // Invoke nop() to make sure that our sandbox is running.
    CHECK_OK(st.Run(InvokeNop));
  }
}
BENCHMARK(BenchmarkSandboxRestartOverhead);

void BenchmarkSandboxRestartForkserverOverhead(benchmark::State& state) {
  sapi::BasicTransaction st(std::make_unique<StringopSandbox>());
  for (auto _ : state) {
    CHECK_OK(st.Run(InvokeNop));
    CHECK_OK(st.sandbox()->Restart(true));
  }
}
BENCHMARK(BenchmarkSandboxRestartForkserverOverhead);

void BenchmarkSandboxRestartForkserverOverheadForced(benchmark::State& state) {
  sapi::BasicTransaction st{std::make_unique<StringopSandbox>()};
  for (auto _ : state) {
    CHECK_OK(st.Run(InvokeNop));
    CHECK_OK(st.sandbox()->Restart(false));
  }
}
BENCHMARK(BenchmarkSandboxRestartForkserverOverheadForced);

// Reuse the sandbox. Used to measure the overhead of the call invocation.
void BenchmarkCallOverhead(benchmark::State& state) {
  BasicTransaction st(std::make_unique<StringopSandbox>());
  for (auto _ : state) {
    CHECK_OK(st.Run(InvokeNop));
  }
}
BENCHMARK(BenchmarkCallOverhead);

// Make use of protobufs.
void BenchmarkProtobufHandling(benchmark::State& state) {
  BasicTransaction st(std::make_unique<StringopSandbox>());
  for (auto _ : state) {
    CHECK_OK(st.Run(InvokeStringReversal));
  }
}
BENCHMARK(BenchmarkProtobufHandling);

// Measure overhead of synchronizing data.
void BenchmarkIntDataSynchronization(benchmark::State& state) {
  auto sandbox = StringopSandbox();
  CHECK_OK(sandbox.Init());

  long current_val = 0;  // NOLINT
  v::Long long_var;
  // Allocate remote memory.
  CHECK_OK(sandbox.Allocate(&long_var, false));

  for (auto _ : state) {
    // Write current_val to the process.
    long_var.SetValue(current_val);
    CHECK_OK(sandbox.TransferToSandboxee(&long_var));
    // Invalidate value to make sure that the next call
    // is not simply a noop.
    long_var.SetValue(-1);
    // Read value back.
    CHECK_OK(sandbox.TransferFromSandboxee(&long_var));
    auto val = long_var.GetValue();
    benchmark::DoNotOptimize(val);

    CHECK_EQ(val, current_val);

    ++current_val;
  }
}
BENCHMARK(BenchmarkIntDataSynchronization);

// Measure overhead of synchronizing `sapi::v::Ptr`s. The numbers are on
// par with BenchmarkCallOverhead when invoked with "0" (no pointer
// synchronization).
void BenchmarkVariableSynchronizationOverhead(benchmark::State& state) {
  auto sandbox = SapiTestSandbox();
  CHECK_OK(sandbox.Init());
  SapiTestApi api(&sandbox);
  for (auto _ : state) {
    // We allocate new sapi::v::Int on the stack for each iteration on
    // purpose, since code analysis indicates that this is a common pattern in
    // some of our clients' code (i.e. having wrapper functions allocating
    // sapi::v::* on stack and passing their pointers to sapi functions).
    // Using std::array ensures actual stack allocation without heap/allocator
    // noise from std::vector.
    std::array<sapi::v::Ptr*, 8> ptrs = {};
    std::array<sapi::v::Int, 8> vars;
    for (int i = 0; i < state.range(0); ++i) {
      vars[i].SetValue(i);
      ptrs[i] = vars[i].PtrBefore();
    }
    absl::StatusOr<int> res = api.accumulate(
        ptrs[0], ptrs[1], ptrs[2], ptrs[3], ptrs[4], ptrs[5], ptrs[6], ptrs[7]);
    CHECK_OK(res.status());
    benchmark::DoNotOptimize(*res);
  }
}
BENCHMARK(BenchmarkVariableSynchronizationOverhead)->Range(0, 8);

// Test whether stack trace generation works.
TEST(SapiTest, HasStackTraces) {
  SKIP_SANITIZERS_AND_COVERAGE;

  auto sandbox = std::make_unique<StringopSandbox>();
  ASSERT_THAT(sandbox->Init(), IsOk());
  StringopApi api(sandbox.get());
  EXPECT_THAT(api.violate(), StatusIs(absl::StatusCode::kUnavailable));
  const auto& result = sandbox->backend().AwaitSandbox2Result();
  EXPECT_THAT(
      result.GetStackTrace(),
      // Check that at least one expected function is present in the stack
      // trace.
      // Note: Typically, in optimized builds, on x86-64, only
      // "ViolateIndirect()" will be present in the stack trace. On POWER, all
      // stack frames are generated, but libunwind will be unable to track
      // "ViolateIndirect()" on the stack and instead show its IP as zero.
      AnyOf(HasSubstr("ViolateIndirect"), HasSubstr("violate")));
  EXPECT_THAT(result.final_status(), Eq(sandbox2::Result::VIOLATION));
}

// Various tests:

// Leaks a file descriptor inside the sandboxee.
int LeakFileDescriptor(sapi::SandboxBase* sandbox, const char* path) {
  int raw_fd = open(path, O_RDONLY);
  sapi::v::Fd fd(raw_fd);  // Takes ownership of the raw fd.
  EXPECT_THAT(sandbox->TransferToSandboxee(&fd), IsOk());
  // We want to leak the remote FD. The local FD will still be closed.
  fd.OwnRemoteFd(false);
  return fd.GetRemoteFd();
}

class SandboxTest : public ::testing::TestWithParam<bool> {
 protected:
  SandboxConfig GetDefaultConfig() {
    SandboxConfig config;
    if (GetParam()) {
      config.sandbox2.shared_memory_config.emplace();
      config.sandbox2.enable_shared_memory_comms = true;
    }
    return config;
  }
};

// Make sure that restarting the sandboxee works (= fresh set of FDs).
TEST_P(SandboxTest, RestartSandboxFD) {
  sapi::BasicTransaction st{std::make_unique<SumSandbox>(GetDefaultConfig())};

  auto test_body = [](sapi::SandboxBase* sandbox) -> absl::Status {
    // Open some FDs and check their value.
    int first_remote_fd = LeakFileDescriptor(sandbox, "/proc/self/exe");
    EXPECT_THAT(LeakFileDescriptor(sandbox, "/proc/self/exe"),
                Gt(first_remote_fd));
    ABSL_RETURN_IF_ERROR(sandbox->Restart(false));
    // We should have a fresh sandbox now = FDs open previously should be
    // closed now.
    EXPECT_THAT(LeakFileDescriptor(sandbox, "/proc/self/exe"),
                Eq(first_remote_fd));
    return absl::OkStatus();
  };

  EXPECT_THAT(st.Run(test_body), IsOk());
}

TEST_P(SandboxTest, RestartTransactionSandboxFD) {
  sapi::BasicTransaction st{std::make_unique<SumSandbox>(GetDefaultConfig())};

  int fd_no = -1;
  ASSERT_THAT(st.Run([&fd_no](sapi::SandboxBase* sandbox) -> absl::Status {
    fd_no = LeakFileDescriptor(sandbox, "/proc/self/exe");
    return absl::OkStatus();
  }),
              IsOk());

  EXPECT_THAT(st.Run([fd_no](sapi::SandboxBase* sandbox) -> absl::Status {
    EXPECT_THAT(LeakFileDescriptor(sandbox, "/proc/self/exe"), Gt(fd_no));
    return absl::OkStatus();
  }),
              IsOk());

  EXPECT_THAT(st.Restart(), IsOk());

  EXPECT_THAT(st.Run([fd_no](sapi::SandboxBase* sandbox) -> absl::Status {
    EXPECT_THAT(LeakFileDescriptor(sandbox, "/proc/self/exe"), Eq(fd_no));
    return absl::OkStatus();
  }),
              IsOk());
}

TEST_P(SandboxTest, ReturnFdFromCall) {
  SumSandbox sandbox(GetDefaultConfig());
  ASSERT_THAT(sandbox.Init(), IsOk());

  int pipe_fds[2];
  ASSERT_EQ(pipe(pipe_fds), 0);
  sapi::file_util::fileops::FDCloser read_end(pipe_fds[0]);
  v::Fd write_fd(pipe_fds[1]);
  ASSERT_THAT(sandbox.TransferToSandboxee(&write_fd), IsOk());

  // Returning a valid remote FD transfers a duplicated host FD back.
  {
    v::Fd ret_fd;
    v::Int remote_fd_arg(write_fd.GetRemoteFd());
    v::Int zero(0);
    ASSERT_THAT(sandbox.Call("sum", &ret_fd, &remote_fd_arg, &zero), IsOk());
    EXPECT_EQ(ret_fd.GetRemoteFd(), write_fd.GetRemoteFd());
    ASSERT_GE(ret_fd.GetValue(), 0);
    constexpr char kPayload[] = "fd";
    ASSERT_EQ(write(ret_fd.GetValue(), kPayload, sizeof(kPayload)),
              static_cast<ssize_t>(sizeof(kPayload)));
    char buf[sizeof(kPayload)] = {};
    ASSERT_EQ(read(read_end.get(), buf, sizeof(buf)),
              static_cast<ssize_t>(sizeof(buf)));
    EXPECT_STREQ(buf, kPayload);
  }

  // Returning -1 succeeds without transferring an FD or closing host stdin.
  {
    v::Fd ret_fd;
    v::Int neg_one(-1);
    v::Int zero(0);
    ASSERT_THAT(sandbox.Call("sum", &ret_fd, &neg_one, &zero), IsOk());
    EXPECT_EQ(ret_fd.GetRemoteFd(), -1);
    EXPECT_EQ(ret_fd.GetValue(), -1);
  }

  // Passing a v::Fd with an existing local FD (including FD 0) fails instead of
  // overwriting or closing it.
  {
    v::Fd stdin_fd(0);
    stdin_fd.OwnLocalFd(false);
    v::Int neg_one(-1);
    v::Int zero(0);
    EXPECT_THAT(sandbox.Call("sum", &stdin_fd, &neg_one, &zero),
                StatusIs(absl::StatusCode::kFailedPrecondition));
    stdin_fd.SetRemoteFd(write_fd.GetRemoteFd());
    EXPECT_THAT(sandbox.TransferFromSandboxee(&stdin_fd),
                StatusIs(absl::StatusCode::kFailedPrecondition));
  }
}

// Make sure we can recover from a dying sandbox.
TEST_P(SandboxTest, RestartSandboxAfterCrash) {
  SumSandbox sandbox(GetDefaultConfig());
  ASSERT_THAT(sandbox.Init(), IsOk());
  SumApi api(&sandbox);

  // Crash the sandbox.
  EXPECT_THAT(api.crash(), StatusIs(absl::StatusCode::kUnavailable));
  EXPECT_THAT(api.sum(1, 2).status(), StatusIs(absl::StatusCode::kUnavailable));
  EXPECT_THAT(sandbox.backend().AwaitSandbox2Result().final_status(),
              Eq(sandbox2::Result::SIGNALED));

  // Restart the sandbox.
  ASSERT_THAT(sandbox.Restart(false), IsOk());

  // The sandbox should now be responsive again.
  SAPI_ASSERT_OK_AND_ASSIGN(int result, api.sum(1, 2));
  EXPECT_THAT(result, Eq(3));
}

TEST_P(SandboxTest, RestartSandboxAfterViolation) {
  SumSandbox sandbox(GetDefaultConfig());
  ASSERT_THAT(sandbox.Init(), IsOk());
  SumApi api(&sandbox);

  // Violate the sandbox policy.
  EXPECT_THAT(api.violate(), StatusIs(absl::StatusCode::kUnavailable));
  EXPECT_THAT(api.sum(1, 2).status(), StatusIs(absl::StatusCode::kUnavailable));
  EXPECT_THAT(sandbox.backend().AwaitSandbox2Result().final_status(),
              Eq(sandbox2::Result::VIOLATION));

  // Restart the sandbox.
  ASSERT_THAT(sandbox.Restart(false), IsOk());

  // The sandbox should now be responsive again.
  SAPI_ASSERT_OK_AND_ASSIGN(int result, api.sum(1, 2));
  EXPECT_THAT(result, Eq(3));
}

TEST_P(SandboxTest, NoRaceInAwaitResult) {
  StringopSandbox sandbox(GetDefaultConfig());
  ASSERT_THAT(sandbox.Init(), IsOk());
  StringopApi api(&sandbox);

  EXPECT_THAT(api.violate(), StatusIs(absl::StatusCode::kUnavailable));
  absl::SleepFor(absl::Milliseconds(200));  // Make sure we lose the race
  const auto& result = sandbox.backend().AwaitSandbox2Result();
  EXPECT_THAT(result.final_status(), Eq(sandbox2::Result::VIOLATION));
}

TEST_P(SandboxTest, NoRaceInConcurrentTerminate) {
  SumSandbox sandbox(GetDefaultConfig());
  ASSERT_THAT(sandbox.Init(), IsOk());
  SumApi api(&sandbox);
  sapi::Thread th([&sandbox] {
    // Sleep so that the call already starts
    absl::SleepFor(absl::Seconds(1));
    sandbox.Terminate(/*attempt_graceful_exit=*/false);
  });
  EXPECT_THAT(api.sleep_for_sec(10), StatusIs(absl::StatusCode::kUnavailable));
  th.Join();
  const auto& result = sandbox.backend().AwaitSandbox2Result();
  EXPECT_THAT(result.final_status(), Eq(sandbox2::Result::EXTERNAL_KILL));
}

TEST_P(SandboxTest, UseUnotifyMonitor) {
  SandboxConfig config = GetDefaultConfig();
  config.sandbox2.use_unotify_monitor = true;
  SumSandbox sandbox(std::move(config));
  ASSERT_THAT(sandbox.Init(), IsOk());
  SumApi api(&sandbox);

  // Violate the sandbox policy.
  EXPECT_THAT(api.violate(), StatusIs(absl::StatusCode::kUnavailable));
  EXPECT_THAT(api.sum(1, 2).status(), StatusIs(absl::StatusCode::kUnavailable));
  EXPECT_THAT(sandbox.backend().AwaitSandbox2Result().final_status(),
              Eq(sandbox2::Result::VIOLATION));

  // Restart the sandbox.
  ASSERT_THAT(sandbox.Restart(false), IsOk());

  // The sandbox should now be responsive again.
  SAPI_ASSERT_OK_AND_ASSIGN(int result, api.sum(1, 2));
  EXPECT_THAT(result, Eq(3));
}

TEST_P(SandboxTest, AllocateAndTransferTest) {
  std::string test_string("This is a test");
  std::vector<uint8_t> test_string_vector(test_string.begin(),
                                          test_string.end());

  absl::Span<uint8_t> buffer_input(
      reinterpret_cast<uint8_t*>(test_string_vector.data()),
      test_string_vector.size());
  std::vector<uint8_t> buffer_output(test_string_vector.size());

  SumSandbox sandbox(GetDefaultConfig());
  ASSERT_THAT(sandbox.Init(), IsOk());
  SumApi api(&sandbox);

  SAPI_ASSERT_OK_AND_ASSIGN(
      auto sapi_array, sandbox.AllocateAndTransferToSandboxee(buffer_input));
  ASSERT_THAT(sapi_array, NotNull());
  sapi::v::Array<const uint8_t> sapi_buffer_output(
      reinterpret_cast<const uint8_t*>(buffer_output.data()),
      buffer_output.size());
  sapi_buffer_output.SetRemote(sapi_array->GetRemote());
  ASSERT_THAT(sandbox.TransferFromSandboxee(&sapi_buffer_output), IsOk());
  EXPECT_THAT(test_string_vector, ContainerEq(buffer_output));
}

TEST_P(SandboxTest, LongFunctionNameTruncation) {
  SumSandbox sandbox(GetDefaultConfig());
  ASSERT_THAT(sandbox.Init(), IsOk());

  std::string long_func_name(FuncCall::kFuncNameMax, 'a');
  absl::Status status = sandbox.Call(long_func_name, nullptr);
  EXPECT_THAT(status, StatusIs(absl::StatusCode::kInvalidArgument,
                               HasSubstr("Function name is too long")));
}

// Calls a function with `FuncCall::kArgsMax` arguments, so every argument slot
// of the call message carries a value.
TEST_P(SandboxTest, CallWithMaxArgs) {
  static_assert(FuncCall::kArgsMax == 16,
                "Update weighted_sum16 to use every argument slot");
  SapiTestSandbox sandbox(GetDefaultConfig());
  ASSERT_THAT(sandbox.Init(), IsOk());
  SapiTestApi api(&sandbox);

  // 1*1 + 2*2 + ... + 16*16 = 1496.
  EXPECT_THAT(
      api.weighted_sum16(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16),
      IsOkAndHolds(1496));
}

TEST_P(SandboxTest, AllocateAndTransferTestLarge) {
  const size_t kLargeSize = getpagesize() * (IOV_MAX + 1);
  const std::string test_string(kLargeSize, 'A');
  std::vector<uint8_t> test_string_vector(test_string.begin(),
                                          test_string.end());

  absl::Span<uint8_t> buffer_input(
      reinterpret_cast<uint8_t*>(test_string_vector.data()),
      test_string_vector.size());
  std::vector<uint8_t> buffer_output(test_string_vector.size());

  SumSandbox sandbox(GetDefaultConfig());
  ASSERT_THAT(sandbox.Init(), IsOk());
  SumApi api(&sandbox);

  SAPI_ASSERT_OK_AND_ASSIGN(
      auto sapi_array, sandbox.AllocateAndTransferToSandboxee(buffer_input));
  ASSERT_THAT(sapi_array, NotNull());
  sapi::v::Array<const uint8_t> sapi_buffer_output(
      reinterpret_cast<const uint8_t*>(buffer_output.data()),
      buffer_output.size());
  sapi_buffer_output.SetRemote(sapi_array->GetRemote());
  ASSERT_THAT(sandbox.TransferFromSandboxee(&sapi_buffer_output), IsOk());
  EXPECT_THAT(test_string_vector, ContainerEq(buffer_output));
}

TEST(VarsTest, MoveOperations) {
  {
    v::Array<const uint8_t> array_orig(128);  // Allocates locally
    const uint8_t* data_before = array_orig.GetData();

    v::Array<const uint8_t> array_new(std::move(array_orig));
    array_orig = std::move(array_new);  // Move back

    const uint8_t* data_after = array_orig.GetData();
    EXPECT_THAT(data_before, Eq(data_after));
  }
  {
    constexpr absl::string_view kData = "Physcially fit";
    v::LenVal len_val_orig(kData.data(), kData.size());
    const uint8_t* data_before = len_val_orig.GetData();

    v::LenVal len_val_new(std::move(len_val_orig));
    len_val_orig = std::move(len_val_new);  // Move back

    const uint8_t* data_after = len_val_orig.GetData();
    EXPECT_THAT(data_before, Eq(data_after));
  }
  {
    stringop::StringDuplication underlying_proto;
    SAPI_ASSERT_OK_AND_ASSIGN(
        auto proto_orig,
        v::Proto<stringop::StringDuplication>::FromMessage(underlying_proto));

    v::Proto<stringop::StringDuplication> proto_new(std::move(proto_orig));
    proto_orig = std::move(proto_new);  // Move back
  }
  {
    v::Reg<uint64_t> reg_orig(0x414141);
    uint64_t value_before = reg_orig.GetValue();

    v::Reg<uint64_t> reg_new(std::move(reg_orig));
    reg_orig = std::move(reg_new);  // Move back

    uint64_t value_after = reg_orig.GetValue();
    EXPECT_THAT(value_before, Eq(value_after));
  }
  {
    struct MyStruct {
      int member = 0x414141;
    };
    v::Struct<MyStruct> struct_orig;
    MyStruct* data_before = struct_orig.mutable_data();

    v::Struct<MyStruct> struct_new(std::move(struct_orig));
    struct_orig = std::move(struct_new);  // Move back

    MyStruct* data_after = struct_orig.mutable_data();
    EXPECT_THAT(data_before, Eq(data_after));
  }
}

TEST(VarsTest, ArraySizeOverflow) {
  constexpr size_t kOverflowNelem =
      (std::numeric_limits<size_t>::max() / sizeof(uint64_t)) + 1;
  uint64_t dummy = 0;
  EXPECT_DEATH(v::Array<uint64_t>(&dummy, kOverflowNelem), "");
  EXPECT_DEATH(v::Array<uint64_t>{kOverflowNelem}, "");

  v::Array<uint64_t> arr(1);
  EXPECT_THAT(arr.Resize(/*rpc_channel=*/nullptr, kOverflowNelem),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST(VarsTest, ArrayZeroInitializesOwnedStorage) {
  // Dirty a similarly sized heap chunk first so an unzeroed allocator reuse
  // would expose non-zero bytes.
  void* dirty = malloc(64);
  ASSERT_THAT(dirty, NotNull());
  std::memset(dirty, 0xAB, 64);
  free(dirty);

  v::Array<uint8_t> arr(64);
  for (size_t i = 0; i < arr.GetNElem(); ++i) {
    EXPECT_EQ(arr[i], 0) << "at index " << i;
  }

  // Growing an owned buffer zero-fills the new tail and keeps the old bytes.
  Sandbox<PassthroughBackend> sandbox(PassthroughBackend(
      SandboxConfig{}, [](const FuncCall&, FuncRet*) {},
      [](const char*, FuncRet*) {}));
  ASSERT_THAT(sandbox.Init(), IsOk());
  v::Array<uint8_t> grow_arr(4);
  for (size_t i = 0; i < 4; ++i) {
    grow_arr[i] = 0x5A;
  }
  ASSERT_THAT(sandbox.Allocate(&grow_arr, /*automatic_free=*/true), IsOk());
  ASSERT_THAT(grow_arr.Resize(sandbox.rpc_channel(), 32), IsOk());
  for (size_t i = 0; i < 4; ++i) {
    EXPECT_EQ(grow_arr[i], 0x5A) << "at index " << i;
  }
  for (size_t i = 4; i < 32; ++i) {
    EXPECT_EQ(grow_arr[i], 0) << "at index " << i;
  }
}

TEST(VarsTest, StructZeroInitializesStorageAndPadding) {
  struct Padded {
    uint8_t a;
    uint64_t b;
  };
  v::Struct<Padded> default_s;
  const auto* raw_default =
      reinterpret_cast<const unsigned char*>(&default_s.data());
  for (size_t i = 0; i < sizeof(Padded); ++i) {
    EXPECT_EQ(raw_default[i], 0) << "at byte " << i;
  }

  alignas(Padded) unsigned char dirty_bytes[sizeof(Padded)];
  std::memset(dirty_bytes, 0xFF, sizeof(dirty_bytes));
  Padded src;
  std::memcpy(&src, dirty_bytes, sizeof(src));
  src.a = 0x12;
  src.b = 0x3456789ABCDEF012ULL;
  v::Struct<Padded> copied_s(src);
  EXPECT_EQ(copied_s.data().a, 0x12);
  EXPECT_EQ(copied_s.data().b, 0x3456789ABCDEF012ULL);
#if defined(__has_builtin)
#if __has_builtin(__builtin_clear_padding)
  // Padding bytes copied from `src` are cleared only when the compiler
  // provides `__builtin_clear_padding`.
  const auto* raw_copied =
      reinterpret_cast<const unsigned char*>(&copied_s.data());
  for (size_t i = 1; i < offsetof(Padded, b); ++i) {
    EXPECT_EQ(raw_copied[i], 0) << "padding byte " << i;
  }
#endif
#endif

  // Move-assignment keeps both target and moved-from `local_` pointers bound
  // to their own inline storage rather than cross-pointing into each other.
  v::Struct<Padded> assigned_s;
  assigned_s = std::move(copied_s);
  EXPECT_EQ(assigned_s.GetLocal(), assigned_s.mutable_data());
  // NOLINTNEXTLINE(bugprone-use-after-move)
  EXPECT_EQ(copied_s.GetLocal(), copied_s.mutable_data());
}

TEST(VarsTest, BoolNormalizesNonCanonicalBytes) {
  v::Bool b(false);
  EXPECT_FALSE(b.GetValue());
  EXPECT_EQ(b.ToString(), "0");
  // A sandboxee can return any byte value (`0x02..0xff`) for a `bool`.
  const uint8_t non_canonical = 0x7F;
  std::memcpy(b.GetLocal(), &non_canonical, sizeof(non_canonical));
  EXPECT_TRUE(b.GetValue());
  EXPECT_EQ(b.ToString(), "1");

  v::Bool moved_b(false);
  moved_b = std::move(b);
  EXPECT_TRUE(moved_b.GetValue());
  // After the move, each `local_` points at its own storage, so a write
  // through the moved-from object does not change the target.
  const uint8_t zero = 0;
  // NOLINTNEXTLINE(bugprone-use-after-move)
  std::memcpy(b.GetLocal(), &zero, sizeof(zero));
  EXPECT_FALSE(b.GetValue());
  EXPECT_TRUE(moved_b.GetValue());
}

TEST(VarsTest, LongDoublePaddingIsZeroed) {
  // The x87 80-bit format uses 10 value bytes. The remaining bytes of the
  // 16-byte `long double` are padding and must not carry host data.
  auto expect_zero_padding = [](const v::Reg<long double>& reg) {
    if constexpr (std::numeric_limits<long double>::digits == 64 &&
                  sizeof(long double) == 16) {
      const auto* bytes = static_cast<const unsigned char*>(reg.GetLocal());
      for (size_t i = 10; i < sizeof(long double); ++i) {
        EXPECT_EQ(bytes[i], 0) << "padding byte " << i;
      }
    }
  };

  v::Reg<long double> ld(1.5L);
  expect_zero_padding(ld);

  std::memset(ld.GetLocal(), 0xAB, sizeof(long double));
  ld.SetValue(2.5L);
  expect_zero_padding(ld);
  EXPECT_DOUBLE_EQ(static_cast<double>(ld.GetValue()), 2.5);

  v::Reg<long double> target;
  std::memset(target.GetLocal(), 0xCD, sizeof(long double));
  target = std::move(ld);
  expect_zero_padding(target);
  EXPECT_DOUBLE_EQ(static_cast<double>(target.GetValue()), 2.5);
}

TEST(VarsTest, ZeroSizedBuffersAndPassthroughResize) {
  std::vector<uint8_t> empty_vec;
  v::LenVal from_empty_vec(empty_vec);
  EXPECT_THAT(from_empty_vec.GetDataSize(), Eq(0));
  EXPECT_THAT(from_empty_vec.GetData(), NotNull());

  v::LenVal zero_sized(size_t{0});
  EXPECT_THAT(zero_sized.GetDataSize(), Eq(0));
  EXPECT_THAT(zero_sized.GetData(), NotNull());

  Sandbox<PassthroughBackend> sandbox(PassthroughBackend(
      SandboxConfig{}, [](const FuncCall&, FuncRet*) {},
      [](const char*, FuncRet*) {}));
  ASSERT_THAT(sandbox.Init(), IsOk());

  v::Array<int> arr(4);
  ASSERT_THAT(sandbox.Allocate(&arr, /*automatic_free=*/true), IsOk());
  ASSERT_THAT(arr.Resize(sandbox.rpc_channel(), 0), IsOk());
  EXPECT_THAT(arr.GetSize(), Eq(0));
  EXPECT_THAT(arr.GetData(), NotNull());
  ASSERT_THAT(arr.Resize(sandbox.rpc_channel(), 2), IsOk());
  arr[0] = 7;
  arr[1] = 8;
  ASSERT_THAT(sandbox.TransferToSandboxee(&arr), IsOk());
  arr[0] = 0;
  ASSERT_THAT(sandbox.TransferFromSandboxee(&arr), IsOk());
  EXPECT_THAT(arr[0], Eq(7));
}

TEST_P(SandboxTest, LenValAndProtoShrinkToZero) {
  SapiTestSandbox sandbox(GetDefaultConfig());
  ASSERT_THAT(sandbox.Init(), IsOk());
  SapiTestApi api(&sandbox);

  for (bool free_data : {false, true}) {
    std::vector<uint8_t> initial = {1, 2, 3, 4, 5};
    v::LenVal owned_len_val(initial);
    ASSERT_THAT(api.clear_lenval(owned_len_val.PtrBoth(), free_data), IsOk());
    EXPECT_THAT(owned_len_val.GetDataSize(), Eq(0));
    EXPECT_THAT(owned_len_val.GetData(), NotNull());

    constexpr absl::string_view kPayload = "payload";
    v::LenVal unowned_len_val(kPayload.data(), kPayload.size());
    ASSERT_THAT(api.clear_lenval(unowned_len_val.PtrBoth(), free_data), IsOk());
    EXPECT_THAT(unowned_len_val.GetDataSize(), Eq(0));
    EXPECT_THAT(unowned_len_val.GetData(), NotNull());

    v::LenVal null_len_val(nullptr, 0);
    ASSERT_THAT(api.clear_lenval(null_len_val.PtrBoth(), free_data), IsOk());
    EXPECT_THAT(null_len_val.GetDataSize(), Eq(0));
    EXPECT_THAT(sandbox.Free(&null_len_val), IsOk());
  }

  v::Struct<LenValStruct> remote_header;
  stringop::StringReverse proto;
  proto.set_input("Hello");
  SAPI_ASSERT_OK_AND_ASSIGN(
      v::Proto<stringop::StringReverse> sapi_proto,
      v::Proto<stringop::StringReverse>::FromMessage(proto));
  ASSERT_THAT(sandbox.Allocate(&sapi_proto, /*automatic_free=*/true), IsOk());
  ASSERT_THAT(sandbox.TransferToSandboxee(&sapi_proto), IsOk());
  remote_header.SetRemote(sapi_proto.GetRemote());
  ASSERT_THAT(sandbox.TransferFromSandboxee(&remote_header), IsOk());
  remote_header.mutable_data()->size = 0;
  ASSERT_THAT(sandbox.TransferToSandboxee(&remote_header), IsOk());
  ASSERT_THAT(sandbox.TransferFromSandboxee(&sapi_proto), IsOk());
  SAPI_ASSERT_OK_AND_ASSIGN(stringop::StringReverse out_proto,
                            sapi_proto.GetMessage());
  EXPECT_THAT(out_proto.payload_case(),
              Eq(stringop::StringReverse::PAYLOAD_NOT_SET));
}

TEST_P(SandboxTest, ResizeToZero) {
  SapiTestSandbox sandbox(GetDefaultConfig());
  ASSERT_THAT(sandbox.Init(), IsOk());

  v::Array<int> arr(8);
  ASSERT_THAT(sandbox.Allocate(&arr, /*automatic_free=*/true), IsOk());
  ASSERT_THAT(arr.Resize(sandbox.rpc_channel(), 0), IsOk());
  EXPECT_THAT(arr.GetNElem(), Eq(0));
  EXPECT_THAT(arr.GetData(), NotNull());
  ASSERT_THAT(arr.Resize(sandbox.rpc_channel(), 4), IsOk());
  arr[0] = 10;
  arr[1] = 11;
  arr[2] = 12;
  arr[3] = 13;
  ASSERT_THAT(sandbox.TransferToSandboxee(&arr), IsOk());
  arr[0] = 0;
  arr[3] = 0;
  ASSERT_THAT(sandbox.TransferFromSandboxee(&arr), IsOk());
  EXPECT_THAT(absl::MakeConstSpan(arr.GetData(), arr.GetNElem()),
              ElementsAre(10, 11, 12, 13));

  v::Array<const int> const_arr(4);
  ASSERT_THAT(sandbox.Allocate(&const_arr, /*automatic_free=*/true), IsOk());
  ASSERT_THAT(const_arr.Resize(sandbox.rpc_channel(), 0), IsOk());
  EXPECT_THAT(const_arr.GetNElem(), Eq(0));

  v::LenVal len_val(12);
  ASSERT_THAT(sandbox.Allocate(&len_val, /*automatic_free=*/true), IsOk());
  ASSERT_THAT(len_val.ResizeData(sandbox.rpc_channel(), 0), IsOk());
  EXPECT_THAT(len_val.GetDataSize(), Eq(0));
  EXPECT_THAT(len_val.GetData(), NotNull());
  ASSERT_THAT(len_val.ResizeData(sandbox.rpc_channel(), 6), IsOk());
  memcpy(len_val.GetData(), "123456", 6);
  ASSERT_THAT(sandbox.TransferToSandboxee(&len_val), IsOk());
  memset(len_val.GetData(), 0, 6);
  ASSERT_THAT(sandbox.TransferFromSandboxee(&len_val), IsOk());
  EXPECT_THAT(
      absl::string_view(reinterpret_cast<const char*>(len_val.GetData()),
                        len_val.GetDataSize()),
      Eq("123456"));
}

TEST_P(SandboxTest, InvalidBufferPointersRejected) {
  SapiTestSandbox sandbox(GetDefaultConfig());
  ASSERT_THAT(sandbox.Init(), IsOk());

  v::Array<uint8_t> invalid_unowned_arr(nullptr, 4);
  ASSERT_THAT(sandbox.Allocate(&invalid_unowned_arr, /*automatic_free=*/true),
              IsOk());
  EXPECT_THAT(sandbox.TransferToSandboxee(&invalid_unowned_arr),
              StatusIs(absl::StatusCode::kFailedPrecondition));
  EXPECT_THAT(sandbox.TransferFromSandboxee(&invalid_unowned_arr),
              StatusIs(absl::StatusCode::kFailedPrecondition));
  EXPECT_THAT(invalid_unowned_arr.Resize(sandbox.rpc_channel(), 8),
              StatusIs(absl::StatusCode::kFailedPrecondition));

  v::Array<uint8_t> unallocated_nonempty_arr(4);
  EXPECT_THAT(sandbox.TransferFromSandboxee(&unallocated_nonempty_arr),
              StatusIs(absl::StatusCode::kFailedPrecondition));
}

TEST(VarTest, MovePreservesPtrCacheOwner) {
  auto expect_ptrs_owned_by = [](v::Var& var) {
    EXPECT_THAT(var.PtrNone()->GetPointedVar(), Eq(&var));
    EXPECT_THAT(var.PtrBoth()->GetPointedVar(), Eq(&var));
    EXPECT_THAT(var.PtrBefore()->GetPointedVar(), Eq(&var));
    EXPECT_THAT(var.PtrAfter()->GetPointedVar(), Eq(&var));
  };

  std::optional<v::LenVal> holder;
  {
    v::LenVal tmp("hello", 5);
    expect_ptrs_owned_by(tmp);
    holder.emplace(std::move(tmp));
  }
  expect_ptrs_owned_by(*holder);

  v::LenVal moved(0);
  expect_ptrs_owned_by(moved);
  moved = std::move(*holder);
  expect_ptrs_owned_by(moved);

  // Reusing the moved-from instance must keep its Ptr caches bound to itself
  // rather than pointing at `moved`.
  *holder = v::LenVal("world", 5);
  expect_ptrs_owned_by(*holder);
}

TEST(VarTest, ArrayMoveAssignmentTransfersOwnedBuffer) {
  v::Array<int> dst(2);
  dst[0] = 1;
  {
    v::Array<int> src(4);
    src[0] = 42;
    dst = std::move(src);
  }
  EXPECT_THAT(dst.GetNElem(), Eq(4));
  EXPECT_THAT(dst[0], Eq(42));
}

TEST_P(SandboxTest, MovedLenValAndProtoPreserveDisableSharedMemory) {
  StringopSandbox sandbox(GetDefaultConfig());
  ASSERT_THAT(sandbox.Init(), IsOk());
  StringopApi api(&sandbox);

  // Move-construct a LenVal (delegating to Var::operator=(Var&&) with
  // destination disable_shared_memory_ == false) so growing outputs triggering
  // sandboxee realloc still keep data off shared memory.
  std::optional<v::LenVal> moved;
  {
    v::LenVal tmp("hello", 5);
    moved.emplace(std::move(tmp));
  }
  ASSERT_THAT(api.duplicate_string(moved->PtrBoth()), IsOkAndHolds(1));
  EXPECT_THAT(absl::string_view(reinterpret_cast<const char*>(moved->GetData()),
                                moved->GetDataSize()),
              Eq("hellohello"));

  // Exercise the same path via Proto<T>::FromMessage() move-construction.
  stringop::StringDuplication dup;
  dup.set_input("HelloWorld");
  SAPI_ASSERT_OK_AND_ASSIGN(
      v::Proto<stringop::StringDuplication> moved_proto,
      v::Proto<stringop::StringDuplication>::FromMessage(dup));
  ASSERT_THAT(api.pb_duplicate_string(moved_proto.PtrBoth()), IsOkAndHolds(1));
  SAPI_ASSERT_OK_AND_ASSIGN(stringop::StringDuplication out_dup,
                            moved_proto.GetMessage());
  EXPECT_THAT(out_dup.output(), Eq("HelloWorldHelloWorld"));
}

TEST_P(SandboxTest, ProtoExplicitFreeClearsRemotePointer) {
  StringopSandbox sandbox(GetDefaultConfig());
  ASSERT_THAT(sandbox.Init(), IsOk());
  stringop::StringReverse proto;
  proto.set_input("Hello");
  SAPI_ASSERT_OK_AND_ASSIGN(
      v::Proto<stringop::StringReverse> sapi_proto,
      v::Proto<stringop::StringReverse>::FromMessage(proto));
  ASSERT_THAT(sandbox.Allocate(&sapi_proto, /*automatic_free=*/false), IsOk());
  ASSERT_THAT(sapi_proto.GetRemote(), NotNull());
  ASSERT_THAT(sandbox.Free(&sapi_proto), IsOk());
  EXPECT_THAT(sapi_proto.GetRemote(), IsNull());
}

TEST_P(SandboxTest, ProtoPtrBeforeSkipsSandboxeeReserialization) {
  StringopSandbox sandbox(GetDefaultConfig());
  ASSERT_THAT(sandbox.Init(), IsOk());
  StringopApi api(&sandbox);

  // PtrBefore: sandboxee runs pb_duplicate_string, but FunctionCallPreparer
  // skips re-serializing back into LenValStruct, so manual
  // TransferFromSandboxee still sees the original input payload rather than the
  // duplicated output.
  stringop::StringDuplication dup;
  dup.set_input("ReadOnlyInput");
  SAPI_ASSERT_OK_AND_ASSIGN(
      auto proto_before,
      v::Proto<stringop::StringDuplication>::FromMessage(dup));
  ASSERT_THAT(api.pb_duplicate_string(proto_before.PtrBefore()),
              IsOkAndHolds(1));
  ASSERT_THAT(sandbox.TransferFromSandboxee(&proto_before), IsOk());
  SAPI_ASSERT_OK_AND_ASSIGN(auto read_back, proto_before.GetMessage());
  EXPECT_THAT(read_back.input(), Eq("ReadOnlyInput"));
  EXPECT_FALSE(read_back.has_output());

  // PtrNone (with manual Allocate/TransferTo/TransferFrom) must NOT set
  // kArgFlagReadOnly so the sandboxee still serializes the updated output.
  SAPI_ASSERT_OK_AND_ASSIGN(
      auto proto_none, v::Proto<stringop::StringDuplication>::FromMessage(dup));
  ASSERT_THAT(sandbox.Allocate(&proto_none, /*automatic_free=*/true), IsOk());
  ASSERT_THAT(sandbox.TransferToSandboxee(&proto_none), IsOk());
  ASSERT_THAT(api.pb_duplicate_string(proto_none.PtrNone()), IsOkAndHolds(1));
  ASSERT_THAT(sandbox.TransferFromSandboxee(&proto_none), IsOk());
  SAPI_ASSERT_OK_AND_ASSIGN(auto none_out, proto_none.GetMessage());
  EXPECT_THAT(none_out.output(), Eq("ReadOnlyInputReadOnlyInput"));
}

TEST_P(SandboxTest, ProtoPtrAfterAndUnallocatedPtrNone) {
  StringopSandbox sandbox(GetDefaultConfig());
  ASSERT_THAT(sandbox.Init(), IsOk());
  StringopApi api(&sandbox);

  // Unallocated default-constructed Proto with PtrAfter leaves an empty message
  // on the sandboxee and synchronizes back cleanly.
  {
    v::Proto<stringop::StringDuplication> empty_out;
    ASSERT_THAT(api.pb_duplicate_string(empty_out.PtrAfter()), IsOkAndHolds(0));
    SAPI_ASSERT_OK_AND_ASSIGN(auto out, empty_out.GetMessage());
    EXPECT_EQ(out.payload_case(), stringop::StringDuplication::PAYLOAD_NOT_SET);
  }

  // Explicitly allocated Proto with PtrAfter (without prior
  // TransferToSandboxee) transfers type metadata and skips parsing input bytes.
  {
    stringop::StringDuplication dup;
    dup.set_input("StaleInput");
    SAPI_ASSERT_OK_AND_ASSIGN(
        auto proto, v::Proto<stringop::StringDuplication>::FromMessage(dup));
    ASSERT_THAT(sandbox.Allocate(&proto, /*automatic_free=*/true), IsOk());
    ASSERT_THAT(api.pb_duplicate_string(proto.PtrAfter()), IsOkAndHolds(0));
    SAPI_ASSERT_OK_AND_ASSIGN(auto out, proto.GetMessage());
    EXPECT_EQ(out.payload_case(), stringop::StringDuplication::PAYLOAD_NOT_SET);
  }

  // Passing PtrNone on an unallocated Proto fails with FailedPrecondition.
  {
    v::Proto<stringop::StringDuplication> unalloc;
    EXPECT_THAT(api.pb_duplicate_string(unalloc.PtrNone()),
                StatusIs(absl::StatusCode::kFailedPrecondition));
  }
}

TEST_P(SandboxTest, UnallocatedNonProtoPtrNonePassesNullptr) {
  SapiTestSandbox sandbox(GetDefaultConfig());
  ASSERT_THAT(sandbox.Init(), IsOk());
  SapiTestApi api(&sandbox);

  v::Int present(5);
  v::Int unallocated(42);
  EXPECT_THAT(
      api.accumulate(present.PtrBefore(), unallocated.PtrNone(), nullptr,
                     nullptr, nullptr, nullptr, nullptr, nullptr),
      IsOkAndHolds(5));
}

TEST_P(SandboxTest, MapFd) {
  sapi::file_util::fileops::FDCloser dev_null(open("/dev/null", O_WRONLY));
  ASSERT_NE(dev_null.get(), -1);
  std::vector<std::pair<sapi::file_util::fileops::FDCloser, int>> fds;
  fds.push_back(std::make_pair(std::move(dev_null), STDERR_FILENO));

  SandboxConfig config = GetDefaultConfig();
  config.fd_mappings = std::move(fds);
  SumSandbox sandbox(std::move(config));
  ASSERT_THAT(sandbox.Init(), IsOk());
  SumApi api(&sandbox);

  SAPI_ASSERT_OK_AND_ASSIGN(int result, api.sum(1, 2));
  EXPECT_THAT(result, Eq(3));

  // Restart multiple times
  for (int i = 0; i < 5; ++i) {
    ASSERT_THAT(sandbox.Restart(true), IsOk());
    SAPI_ASSERT_OK_AND_ASSIGN(result, api.sum(1, 2));
    EXPECT_THAT(result, Eq(3));
  }
}

TEST_P(SandboxTest, CallbackTest) {
  SandboxConfig config = GetDefaultConfig();
  SapiTestSandbox sandbox(std::move(config));
  ASSERT_THAT(sandbox.Init(), IsOk());
  SapiTestApi api(&sandbox);

  auto host_cb = [](int a, int b) -> int {
    LOG(INFO) << "Host callback called with: " << a << ", " << b;
    return a + b;
  };

  sapi::v::Callback cb(host_cb);

  SAPI_ASSERT_OK_AND_ASSIGN(int result,
                            api.call_callback(cb.PtrBefore(), 10, 20));
  EXPECT_THAT(result, Eq(30));
}

TEST_P(SandboxTest, CallbackSlotReuseTest) {
  SandboxConfig config = GetDefaultConfig();
  SapiTestSandbox sandbox(std::move(config));
  ASSERT_THAT(sandbox.Init(), IsOk());

  auto host_cb = [](int a, int b) -> int { return a + b; };

  // Fill all 64 slots
  std::vector<std::unique_ptr<sapi::v::Callback>> callbacks;
  for (int i = 0; i < 64; ++i) {
    auto cb = std::make_unique<sapi::v::Callback>(host_cb);
    ASSERT_THAT(sandbox.Allocate(cb.get(), /*automatic_free=*/true), IsOk());
    callbacks.push_back(std::move(cb));
  }

  // Verify 65th fails
  {
    sapi::v::Callback extra_cb(host_cb);
    EXPECT_THAT(sandbox.Allocate(&extra_cb, /*automatic_free=*/true),
                StatusIs(absl::StatusCode::kResourceExhausted));
  }

  // Free one callback (index 42)
  callbacks.erase(callbacks.begin() + 42);

  // Register a new one, it should succeed by reusing the slot
  {
    auto cb = std::make_unique<sapi::v::Callback>(host_cb);
    EXPECT_THAT(sandbox.Allocate(cb.get(), /*automatic_free=*/true), IsOk());
    callbacks.push_back(std::move(cb));
  }

  // Verify 65th still fails
  {
    sapi::v::Callback extra_cb(host_cb);
    EXPECT_THAT(sandbox.Allocate(&extra_cb, /*automatic_free=*/true),
                StatusIs(absl::StatusCode::kResourceExhausted));
  }
}

TEST_P(SandboxTest, CallbackRegistrationValidatesStackArgGroup) {
  SandboxConfig config = GetDefaultConfig();
  SapiTestSandbox sandbox(std::move(config));
  ASSERT_THAT(sandbox.Init(), IsOk());
  RPCChannel* channel = sandbox.rpc_channel();
  auto handler = [](absl::Span<const uint64_t>) -> uint64_t { return 0; };

  EXPECT_THAT(channel->RegisterCallbackWithStackArgs(handler, 5),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("exceeding maximum 4")));

  SAPI_ASSERT_OK_AND_ASSIGN(uintptr_t trampoline,
                            channel->RegisterCallbackWithStackArgs(handler, 2));
  // Each stack-argument group has 64 trampolines of 16 bytes (see
  // `trampolines.S`), so this address is the same slot in group 0.
  constexpr uintptr_t kGroupBytes = 64 * 16;
  EXPECT_THAT(channel->UnregisterCallback(trampoline - 2 * kGroupBytes),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("stack-arg group")));
  EXPECT_THAT(channel->UnregisterCallback(trampoline), IsOk());
}

TEST_P(SandboxTest, CallbackSignPreservationTest) {
  SandboxConfig config = GetDefaultConfig();
  SapiTestSandbox sandbox(std::move(config));
  ASSERT_THAT(sandbox.Init(), IsOk());
  SapiTestApi api(&sandbox);

  auto host_cb = [](int a, int b) -> int {
    EXPECT_THAT(a, Eq(-10));
    EXPECT_THAT(b, Eq(-20));
    return a + b;
  };

  sapi::v::Callback cb(host_cb);

  SAPI_ASSERT_OK_AND_ASSIGN(int result,
                            api.call_callback(cb.PtrBefore(), -10, -20));
  EXPECT_THAT(result, Eq(-30));
}

TEST_P(SandboxTest, CallbackWithPtrTest) {
  SandboxConfig config = GetDefaultConfig();
  SapiTestSandbox sandbox(std::move(config));
  ASSERT_THAT(sandbox.Init(), IsOk());
  SapiTestApi api(&sandbox);

  sapi::v::Int shared_val(42);

  auto host_cb = [&sandbox](sapi::v::RemotePtr remote_ptr) -> int {
    sapi::v::Int val;
    val.SetRemote(reinterpret_cast<void*>(remote_ptr.GetRemoteValue()));
    EXPECT_THAT(sandbox.TransferFromSandboxee(&val), IsOk());
    return val.GetValue() * 2;
  };

  sapi::v::Callback cb(host_cb);

  SAPI_ASSERT_OK_AND_ASSIGN(
      int result,
      api.call_callback_with_ptr(cb.PtrBefore(), shared_val.PtrBefore()));
  EXPECT_THAT(result, Eq(84));
}

TEST_P(SandboxTest, CallbackLoopTest) {
  SandboxConfig config = GetDefaultConfig();
  SapiTestSandbox sandbox(std::move(config));
  ASSERT_THAT(sandbox.Init(), IsOk());
  SapiTestApi api(&sandbox);

  auto host_cb = [](int a) -> int { return a * 2; };

  sapi::v::Callback cb(host_cb);

  SAPI_ASSERT_OK_AND_ASSIGN(int result,
                            api.call_callback_loop(cb.PtrBefore(), 5));
  EXPECT_THAT(result, Eq(20));
}

TEST_P(SandboxTest, NestedCallbacks) {
  SandboxConfig config = GetDefaultConfig();
  config.sandbox2.enable_multithreading = true;
  SapiTestSandbox sandbox(std::move(config));
  ASSERT_THAT(sandbox.Init(), IsOk());
  SapiTestApi api(&sandbox);

  auto host_cb2 = [](int a, int b) -> int { return a + b; };
  sapi::v::Callback cb2(host_cb2);

  auto host_cb1 = [&api, &cb2](int a, int b) -> int {
    auto res = api.call_callback(cb2.PtrBefore(), a * 10, b * 10);
    if (!res.ok()) {
      LOG(ERROR) << "Nested call failed: " << res.status();
      return -1;
    }
    return *res;
  };
  sapi::v::Callback cb1(host_cb1);

  SAPI_ASSERT_OK_AND_ASSIGN(int result,
                            api.call_callback(cb1.PtrBefore(), 1, 2));
  EXPECT_THAT(result, Eq(30));
}

TEST_P(SandboxTest, DoubleNestedCallbacks) {
  SandboxConfig config = GetDefaultConfig();
  config.sandbox2.enable_multithreading = true;
  SapiTestSandbox sandbox(std::move(config));
  ASSERT_THAT(sandbox.Init(), IsOk());
  SapiTestApi api(&sandbox);

  auto host_cb3 = [](int a, int b) -> int { return a + b; };
  sapi::v::Callback cb3(host_cb3);

  auto host_cb2 = [&api, &cb3](int a, int b) -> int {
    auto res = api.call_callback(cb3.PtrBefore(), a * 10, b * 10);
    if (!res.ok()) {
      LOG(ERROR) << "Nested call 2 failed: " << res.status();
      return -1;
    }
    return *res;
  };
  sapi::v::Callback cb2(host_cb2);

  auto host_cb1 = [&api, &cb2](int a, int b) -> int {
    auto res = api.call_callback(cb2.PtrBefore(), a * 10, b * 10);
    if (!res.ok()) {
      LOG(ERROR) << "Nested call 1 failed: " << res.status();
      return -1;
    }
    return *res;
  };
  sapi::v::Callback cb1(host_cb1);

  SAPI_ASSERT_OK_AND_ASSIGN(int result,
                            api.call_callback(cb1.PtrBefore(), 1, 2));
  EXPECT_THAT(result, Eq(300));
}

TEST_P(SandboxTest, NestedCallbacksNoMultithreading) {
  SandboxConfig config = GetDefaultConfig();
  config.sandbox2.enable_multithreading = false;
  SapiTestSandbox sandbox(std::move(config));
  ASSERT_THAT(sandbox.Init(), IsOk());
  SapiTestApi api(&sandbox);

  auto host_cb2 = [](int a, int b) -> int { return a + b; };
  sapi::v::Callback cb2(host_cb2);

  auto host_cb1 = [&api, &cb2](int a, int b) -> int {
    auto res = api.call_callback(cb2.PtrBefore(), a * 10, b * 10);
    if (!res.ok()) {
      LOG(ERROR) << "Nested call failed: " << res.status();
      return -1;
    }
    return *res;
  };
  sapi::v::Callback cb1(host_cb1);

  SAPI_ASSERT_OK_AND_ASSIGN(int result,
                            api.call_callback(cb1.PtrBefore(), 1, 2));
  EXPECT_THAT(result, Eq(30));
}

TEST_P(SandboxTest, CompareSelfSymbol) {
  SandboxConfig config = GetDefaultConfig();
  SapiTestSandbox sandbox(std::move(config));
  ASSERT_THAT(sandbox.Init(), IsOk());
  SapiTestApi api(&sandbox);
  void* symbol = nullptr;
  ABSL_ASSERT_OK(sandbox.Symbol("compare_self_symbol", &symbol));
  EXPECT_THAT(symbol, NotNull());
  sapi::v::RemotePtr remote_symbol(symbol);
  EXPECT_THAT(api.compare_self_symbol(&remote_symbol), IsOkAndHolds(true));
}

TEST_P(SandboxTest, MultithreadedSum) {
  SandboxConfig config = GetDefaultConfig();
  config.sandbox2.enable_multithreading = true;
  SumSandbox sandbox(std::move(config));
  ASSERT_THAT(sandbox.Init(), IsOk());
  SumApi api(&sandbox);

  constexpr int kNumThreads = 10;
  constexpr int kNumIterations = 100;
  std::vector<sapi::Thread> threads;
  threads.reserve(kNumThreads);

  for (int t = 0; t < kNumThreads; ++t) {
    threads.emplace_back([&api, t]() {
      for (int i = 0; i < kNumIterations; ++i) {
        auto res = api.sum(t, i);
        ASSERT_THAT(res.status(), IsOk());
        EXPECT_EQ(*res, t + i);
      }
    });
  }

  for (auto& t : threads) {
    t.Join();
  }
}

TEST_P(SandboxTest, ParallelCalls) {
  SandboxConfig config = GetDefaultConfig();
  config.sandbox2.enable_multithreading = true;
  SumSandbox sandbox(std::move(config));
  ASSERT_THAT(sandbox.Init(), IsOk());

  constexpr int kNumThreads = 10;
  std::vector<sapi::Thread> threads;
  threads.reserve(kNumThreads);

  absl::Time start = absl::Now();

  for (int i = 0; i < kNumThreads; ++i) {
    threads.emplace_back([&sandbox]() {
      SumApi api(&sandbox);
      EXPECT_THAT(api.sleep_for_sec(1), IsOk());
    });
  }

  for (auto& t : threads) {
    t.Join();
  }

  absl::Duration elapsed = absl::Now() - start;
  EXPECT_LT(elapsed, absl::Seconds(5));
}

TEST_P(SandboxTest, MultithreadedCallbacks) {
  SandboxConfig config = GetDefaultConfig();
  config.sandbox2.enable_multithreading = true;
  SapiTestSandbox sandbox(std::move(config));
  ASSERT_THAT(sandbox.Init(), IsOk());

  constexpr int kNumThreads = 10;
  constexpr int kNumIterations = 100;
  std::vector<sapi::Thread> threads;
  threads.reserve(kNumThreads);

  for (int t = 0; t < kNumThreads; ++t) {
    threads.emplace_back([&sandbox, t]() {
      SapiTestApi api(&sandbox);
      auto host_cb = [t](int a, int b) -> int { return a + b + t; };
      sapi::v::Callback cb(host_cb);
      for (int i = 0; i < kNumIterations; ++i) {
        auto res = api.call_callback(cb.PtrBefore(), t, i);
        ASSERT_THAT(res.status(), IsOk());
        EXPECT_EQ(*res, t + i + t);
      }
    });
  }

  for (auto& t : threads) {
    t.Join();
  }
}

TEST_P(SandboxTest, MultithreadingCleanup) {
  SandboxConfig config = GetDefaultConfig();
  config.sandbox2.enable_multithreading = true;
  SumSandbox sandbox(std::move(config));
  ASSERT_THAT(sandbox.Init(), IsOk());
  SumApi api(&sandbox);

  EXPECT_EQ(Sandbox2BackendPeer::NumThreadLocalChannels(sandbox.backend()), 0);

  absl::Notification thread_started;
  absl::Notification thread_can_exit;

  sapi::Thread thread([&api, &thread_started, &thread_can_exit]() {
    auto res = api.sum(1, 2);
    ASSERT_THAT(res.status(), IsOk());
    EXPECT_EQ(*res, 3);
    thread_started.Notify();
    thread_can_exit.WaitForNotification();
  });

  thread_started.WaitForNotification();
  // The thread has made a call, so it should have a channel.
  EXPECT_EQ(Sandbox2BackendPeer::NumThreadLocalChannels(sandbox.backend()), 1);

  thread_can_exit.Notify();
  thread.Join();

  // After join, the thread has exited, so the channel should be cleaned up.
  EXPECT_EQ(Sandbox2BackendPeer::NumThreadLocalChannels(sandbox.backend()), 0);
}

TEST_P(SandboxTest, RestartClearsThreadLocalChannels) {
  SandboxConfig config = GetDefaultConfig();
  config.sandbox2.enable_multithreading = true;
  SumSandbox sandbox(std::move(config));
  ASSERT_THAT(sandbox.Init(), IsOk());
  SumApi api(&sandbox);

  absl::Notification first_call_done;
  absl::Notification sandbox_restarted;

  sapi::Thread worker([&api, &first_call_done, &sandbox_restarted]() {
    EXPECT_THAT(api.sum(1, 2), IsOkAndHolds(3));
    first_call_done.Notify();
    sandbox_restarted.WaitForNotification();
    // After Restart(), the persistent worker thread must transparently spawn a
    // fresh channel on the new sandboxee rather than reusing the closed socket.
    EXPECT_THAT(api.sum(3, 4), IsOkAndHolds(7));
  });

  first_call_done.WaitForNotification();
  EXPECT_EQ(Sandbox2BackendPeer::NumThreadLocalChannels(sandbox.backend()), 1);

  ASSERT_THAT(sandbox.Restart(true), IsOk());
  EXPECT_EQ(Sandbox2BackendPeer::NumThreadLocalChannels(sandbox.backend()), 0);

  sandbox_restarted.Notify();
  worker.Join();
}

INSTANTIATE_TEST_SUITE_P(SAPI, SandboxTest, ::testing::Values(false, true),
                         [](const ::testing::TestParamInfo<bool>& info) {
                           return info.param ? "EnableSharedMemory"
                                             : "DisableSharedMemory";
                         });

}  // namespace
}  // namespace sapi
