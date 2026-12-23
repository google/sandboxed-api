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

#include "sandboxed_api/sandbox2/stack_trace.h"

#include <limits.h>
#include <signal.h>
#include <sys/types.h>

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/algorithm/container.h"
#include "absl/base/log_severity.h"
#include "absl/flags/flag.h"
#include "absl/log/check.h"
#include "absl/log/scoped_mock_log.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "sandboxed_api/sandbox2/allowlists/all_syscalls.h"
#include "sandboxed_api/sandbox2/allowlists/enable_landlock.h"
#include "sandboxed_api/sandbox2/allowlists/map_exec.h"
#include "sandboxed_api/sandbox2/allowlists/namespaces.h"
#include "sandboxed_api/sandbox2/comms.h"
#include "sandboxed_api/sandbox2/executor.h"
#include "sandboxed_api/sandbox2/fork_client.h"
#include "sandboxed_api/sandbox2/global_forkclient.h"
#include "sandboxed_api/sandbox2/landlock.h"
#include "sandboxed_api/sandbox2/notify.h"
#include "sandboxed_api/sandbox2/policy.h"
#include "sandboxed_api/sandbox2/policybuilder.h"
#include "sandboxed_api/sandbox2/result.h"
#include "sandboxed_api/sandbox2/sandbox2.h"
#include "sandboxed_api/sandbox2/unwind/unwind.h"
#include "sandboxed_api/sandbox2/util.h"
#include "sandboxed_api/testing.h"
#include "sandboxed_api/util/file_helpers.h"
#include "sandboxed_api/util/fileops.h"

namespace sandbox2 {

using ::sandbox2::sandbox_internal::SandboxPeer;

class StackTraceTestPeer {
 public:
  static StackTraceTestPeer& GetInstance() {
    static auto* peer = new StackTraceTestPeer();
    return *peer;
  }
  std::unique_ptr<SandboxPeer> SpawnFn(std::unique_ptr<Executor> executor,
                                       std::unique_ptr<Policy> policy) {
    if (crash_unwind_) {
      policy = PolicyBuilder().CollectStacktracesOnSignal(false).BuildOrDie();
      crash_unwind_ = false;
    }
    if (fail_unwind_fork_client_ != nullptr) {
      executor = std::make_unique<Executor>(fail_unwind_fork_client_);
      fail_unwind_fork_client_ = nullptr;
    }
    return old_spawn_fn_(std::move(executor), std::move(policy));
  }
  void ReplaceSpawnFn() {
    old_spawn_fn_ = SandboxPeer::spawn_fn_;
    SandboxPeer::spawn_fn_ = +[](std::unique_ptr<Executor> executor,
                                 std::unique_ptr<Policy> policy) {
      return GetInstance().SpawnFn(std::move(executor), std::move(policy));
    };
  }
  void RestoreSpawnFn() {
    crash_unwind_ = false;
    fail_unwind_fork_client_ = nullptr;
    SandboxPeer::spawn_fn_ = old_spawn_fn_;
  }
  void CrashNextUnwind() { crash_unwind_ = true; }
  void FailNextUnwindStart(ForkClient* fork_client) {
    fail_unwind_fork_client_ = fork_client;
  }

 private:
  SandboxPeer::SpawnFn old_spawn_fn_;
  ForkClient* fail_unwind_fork_client_ = nullptr;
  bool crash_unwind_ = false;
};

struct ScopedSpawnOverride {
  ScopedSpawnOverride() { StackTraceTestPeer::GetInstance().ReplaceSpawnFn(); }
  ~ScopedSpawnOverride() { StackTraceTestPeer::GetInstance().RestoreSpawnFn(); }
  ScopedSpawnOverride(ScopedSpawnOverride&&) = delete;
  ScopedSpawnOverride& operator=(ScopedSpawnOverride&&) = delete;
  ScopedSpawnOverride(const ScopedSpawnOverride&) = delete;
  ScopedSpawnOverride& operator=(const ScopedSpawnOverride&) = delete;

  void CrashNextUnwind() {
    StackTraceTestPeer::GetInstance().CrashNextUnwind();
  }
  void FailNextUnwindStart(ForkClient* fork_client) {
    StackTraceTestPeer::GetInstance().FailNextUnwindStart(fork_client);
  }
};

namespace {

namespace file_util = ::sapi::file_util;
using ::sapi::CreateDefaultPermissiveTestPolicy;
using ::sapi::GetTestSourcePath;
using ::testing::_;
using ::testing::AllOf;
using ::testing::Contains;
using ::testing::ContainsRegex;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Gt;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Key;
using ::testing::Optional;
using ::testing::SizeIs;
using ::testing::StartsWith;

using ::sapi::file_util::fileops::FDCloser;

struct TestCase {
  std::string testname = "CrashMe";
  int testno = 1;
  int testmode = 1;
  int final_status = Result::SIGNALED;
  std::string function_name = testname;
  std::string full_function_description = "CrashMe(char)";
  std::function<void(PolicyBuilder*)> modify_policy;
  absl::Duration wall_time_limit = absl::ZeroDuration();
  bool exec_memfd = false;
  bool use_unotify = false;
};

enum class IsolationMode {
  kPtraceWithoutNamespaces,
  kPtraceWithNamespaces,
  kPtraceWithLandlock,
  kUnotifyWithNamespaces,
};

std::string ToString(IsolationMode mode) {
  switch (mode) {
    case IsolationMode::kPtraceWithoutNamespaces:
      return "PtraceWithoutNamespaces";
    case IsolationMode::kPtraceWithNamespaces:
      return "PtraceWithNamespaces";
    case IsolationMode::kPtraceWithLandlock:
      return "PtraceWithLandlock";
    case IsolationMode::kUnotifyWithNamespaces:
      return "UnotifyWithNamespaces";
  }
  return "Unknown";
}

class StackTraceTest
    : public ::testing::TestWithParam<std::tuple<TestCase, IsolationMode>> {};

class StackTraceStandaloneTest
    : public ::testing::TestWithParam<IsolationMode> {};

absl::StatusOr<FDCloser> CopyExecToMemFd(const std::string& path) {
  ABSL_ASSIGN_OR_RETURN(FDCloser fd, util::CreateMemFd("exec"));
  std::string data;
  ABSL_RETURN_IF_ERROR(
      sapi::file::GetContents(path, &data, sapi::file::Defaults()));
  if (!file_util::fileops::WriteToFD(fd.get(), data.data(), data.size())) {
    return absl::InternalError("Failed to write to memfd");
  }
  // Make the underlying file non-writable.
  if (fchmod(fd.get(),
             S_IRUSR | S_IXUSR | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH) == -1) {
    return absl::InternalError(
        absl::StrCat("Could't make FD=", fd.get(), " RX-only"));
  }
  return fd;
}

// Test that symbolization of stack traces works.
absl::StatusOr<Result> SymbolizationCommon(TestCase param = {}) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/symbolize");
  std::vector<std::string> args = {path, absl::StrCat(param.testno),
                                   absl::StrCat(param.testmode)};

  PolicyBuilder builder = CreateDefaultPermissiveTestPolicy(path);
  if (param.modify_policy) {
    param.modify_policy(&builder);
  }
  ABSL_ASSIGN_OR_RETURN(auto policy, builder.TryBuild());

  auto executor = std::make_unique<Executor>(path, args);
  if (param.exec_memfd) {
    ABSL_ASSIGN_OR_RETURN(FDCloser exec_fd, CopyExecToMemFd(path));
    executor = std::make_unique<Executor>(exec_fd.Release(), args);
  }

  Sandbox2 s2(std::move(executor), std::move(policy));
  if (param.use_unotify) {
    ABSL_RETURN_IF_ERROR(s2.EnableUnotifyMonitor());
  }
  if (!s2.RunAsync()) {
    return s2.AwaitResult();
  }
  s2.set_walltime_limit(param.wall_time_limit);
  auto result = s2.AwaitResult();
  return result;
}

void SymbolizationWorksCommon(TestCase param) {
  SAPI_ASSERT_OK_AND_ASSIGN(auto result, SymbolizationCommon(param));
  EXPECT_THAT(result.final_status(), Eq(param.final_status));
  EXPECT_THAT(result.stack_trace(), Contains(StartsWith(param.function_name)));
  // Check that demangling works as well.
  EXPECT_THAT(result.stack_trace(),
              Contains(StartsWith(param.full_function_description)));
  EXPECT_THAT(result.stack_trace(), Contains(StartsWith("RunTest")));
  EXPECT_THAT(result.stack_trace(), Contains(StartsWith("main")));
  if (param.testmode == 2) {
    EXPECT_THAT(result.stack_trace(),
                Contains(StartsWith("RecurseA")).Times(5));
    EXPECT_THAT(result.stack_trace(),
                Contains(StartsWith("RecurseB")).Times(5));
  } else if (param.testmode == 3) {
    EXPECT_THAT(result.stack_trace(), Contains(StartsWith("LibCallCallback")));
    EXPECT_THAT(result.stack_trace(), Contains(StartsWith("LibRecurse")));
    EXPECT_THAT(result.stack_trace(),
                Contains(StartsWith("LibRecurseA")).Times(5));
    EXPECT_THAT(result.stack_trace(),
                Contains(StartsWith("LibRecurseB")).Times(5));
  }
}

void SymbolizationWorksWithModifiedPolicy(
    std::function<void(PolicyBuilder*)> modify_policy,
    bool use_unotify = false) {
  TestCase test_case;
  test_case.testno = 2;
  test_case.final_status = Result::VIOLATION;
  test_case.function_name = "ViolatePolicy";
  test_case.full_function_description = "ViolatePolicy(int)";
  test_case.use_unotify = use_unotify;
  test_case.modify_policy = std::move(modify_policy);
  SymbolizationWorksCommon(test_case);
}

void ModifyPolicyForMode(IsolationMode mode, PolicyBuilder* builder) {
  if (mode == IsolationMode::kPtraceWithoutNamespaces) {
    *builder = PolicyBuilder();
    builder->DefaultAction(AllowAllSyscalls())
        .Allow(MapExec())
        .DisableNamespaces(NamespacesToken());
  } else if (mode == IsolationMode::kPtraceWithLandlock) {
    builder->AddFile(GetTestSourcePath("sandbox2/testcases/symbolize"))
        .AddDirectory("/proc", /*is_ro=*/true)
        .EnableLandlock(sandbox2::EnableLandlock())
        .AddNetworkProxyHandlerPolicy(/*filter_unix_sockets=*/true);
  } else if (mode == IsolationMode::kUnotifyWithNamespaces) {
    builder->CollectStacktracesOnSignal(false);
  }
}

TEST_P(StackTraceTest, SymbolizationWorks) {
  const auto& [test_case_param, mode] = GetParam();
  if (mode == IsolationMode::kPtraceWithLandlock &&
      !sandbox2::IsLandlockSupported()) {
    GTEST_SKIP() << "Landlock not supported on this kernel";
  }
  if (mode == IsolationMode::kPtraceWithLandlock &&
      test_case_param.exec_memfd) {
    // Landlock v6 does not support executing anonymous memfd inodes directly.
    return;
  }
  if (mode == IsolationMode::kUnotifyWithNamespaces &&
      (test_case_param.final_status == Result::SIGNALED ||
       test_case_param.final_status == Result::OK)) {
    GTEST_SKIP() << "Unotify monitor does not support collecting stack traces "
                    "on signal or normal exit";
  }
  TestCase test_case = test_case_param;
  if (mode == IsolationMode::kUnotifyWithNamespaces) {
    test_case.use_unotify = true;
  }
  auto old_modify_policy = test_case.modify_policy;
  test_case.modify_policy = [old_modify_policy, mode](PolicyBuilder* builder) {
    ModifyPolicyForMode(mode, builder);
    if (old_modify_policy) {
      old_modify_policy(builder);
    }
  };
  SymbolizationWorksCommon(test_case);
}

TEST_P(StackTraceStandaloneTest,
       SymbolizationWorksSandboxedLibunwindProcDirMounted) {
  if (GetParam() == IsolationMode::kPtraceWithLandlock &&
      !sandbox2::IsLandlockSupported()) {
    GTEST_SKIP() << "Landlock not supported on this kernel";
  }
  SymbolizationWorksWithModifiedPolicy(
      [](PolicyBuilder* builder) {
        builder->AddDirectory("/proc");
        ModifyPolicyForMode(GetParam(), builder);
      },
      /*use_unotify=*/GetParam() == IsolationMode::kUnotifyWithNamespaces);
}

TEST_P(StackTraceStandaloneTest,
       SymbolizationWorksSandboxedLibunwindProcFileMounted) {
  if (GetParam() == IsolationMode::kPtraceWithLandlock &&
      !sandbox2::IsLandlockSupported()) {
    GTEST_SKIP() << "Landlock not supported on this kernel";
  }
  SymbolizationWorksWithModifiedPolicy(
      [](PolicyBuilder* builder) {
        builder->AddFile("/proc/sys/vm/overcommit_memory");
        ModifyPolicyForMode(GetParam(), builder);
      },
      /*use_unotify=*/GetParam() == IsolationMode::kUnotifyWithNamespaces);
}

TEST_P(StackTraceStandaloneTest,
       SymbolizationWorksSandboxedLibunwindSysDirMounted) {
  if (GetParam() == IsolationMode::kPtraceWithLandlock &&
      !sandbox2::IsLandlockSupported()) {
    GTEST_SKIP() << "Landlock not supported on this kernel";
  }
  SymbolizationWorksWithModifiedPolicy(
      [](PolicyBuilder* builder) {
        builder->AddDirectory("/sys");
        ModifyPolicyForMode(GetParam(), builder);
      },
      /*use_unotify=*/GetParam() == IsolationMode::kUnotifyWithNamespaces);
}

TEST_P(StackTraceStandaloneTest,
       SymbolizationWorksSandboxedLibunwindSysFileMounted) {
  if (GetParam() == IsolationMode::kPtraceWithLandlock &&
      !sandbox2::IsLandlockSupported()) {
    GTEST_SKIP() << "Landlock not supported on this kernel";
  }
  SymbolizationWorksWithModifiedPolicy(
      [](PolicyBuilder* builder) {
        builder->AddFile("/sys/devices/system/cpu/online");
        ModifyPolicyForMode(GetParam(), builder);
      },
      /*use_unotify=*/GetParam() == IsolationMode::kUnotifyWithNamespaces);
}

size_t FileCountInDirectory(const std::string& path) {
  std::vector<std::string> fds;
  std::string error;
  CHECK(file_util::fileops::ListDirectoryEntries(path, &fds, &error));
  return fds.size();
}

TEST_F(StackTraceStandaloneTest, ForkEnterNsLibunwindDoesNotLeakFDs) {
  // Very first sanitization might create some fds (e.g. for initial
  // namespaces).
  SymbolizationWorksCommon({});

  // Get list of open FDs in the global forkserver.
  pid_t forkserver_pid = GlobalForkClient::GetPid();
  std::string forkserver_fd_path =
      absl::StrCat("/proc/", forkserver_pid, "/fd");
  size_t filecount_before = FileCountInDirectory(forkserver_fd_path);

  SymbolizationWorksCommon({});

  EXPECT_THAT(filecount_before, Eq(FileCountInDirectory(forkserver_fd_path)));
}

TEST_F(StackTraceStandaloneTest, CompactStackTrace) {
  EXPECT_THAT(CompactStackTrace({}), IsEmpty());
  EXPECT_THAT(CompactStackTrace({"_start"}), ElementsAre("_start"));
  EXPECT_THAT(CompactStackTrace({
                  "_start",
                  "main",
                  "recursive_call",
                  "recursive_call",
                  "recursive_call",
                  "tail_call",
              }),
              ElementsAre("_start", "main", "recursive_call",
                          "(previous frame repeated 2 times)", "tail_call"));
  EXPECT_THAT(CompactStackTrace({
                  "_start",
                  "main",
                  "recursive_call",
                  "recursive_call",
                  "recursive_call",
                  "recursive_call",
              }),
              ElementsAre("_start", "main", "recursive_call",
                          "(previous frame repeated 3 times)"));
}

TEST_F(StackTraceStandaloneTest, RecursiveStackTrace) {
  // Very first sandbox run will initialize spawn_fn_
  SKIP_SANITIZERS;
  ScopedSpawnOverride spawn_override;
  SymbolizationWorksCommon({});
  absl::ScopedMockLog log;
  EXPECT_CALL(
      log,
      Log(absl::LogSeverity::kInfo, _,
          ContainsRegex(
              "Libunwind execution status: SYSCALL VIOLATION.*Stack: \\w+")));
  spawn_override.CrashNextUnwind();
  const std::string path = GetTestSourcePath("sandbox2/testcases/symbolize");
  std::vector<std::string> args = {path, absl::StrCat(1), absl::StrCat(1)};
  PolicyBuilder builder = CreateDefaultPermissiveTestPolicy(path);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy, builder.TryBuild());

  Sandbox2 s2(std::make_unique<Executor>(path, args), std::move(policy));
  log.StartCapturingLogs();
  ASSERT_TRUE(s2.RunAsync());
  auto result = s2.AwaitResult();
  EXPECT_THAT(result.final_status(), Eq(Result::SIGNALED));
}

TEST_P(StackTraceStandaloneTest, CollectsAllThreadsStackTrace) {
  if (GetParam() == IsolationMode::kPtraceWithLandlock &&
      !sandbox2::IsLandlockSupported()) {
    GTEST_SKIP() << "Landlock not supported on this kernel";
  }
  SAPI_ASSERT_OK_AND_ASSIGN(
      Result result,
      SymbolizationCommon(TestCase{
          .testno = 6,
          .modify_policy =
              [](PolicyBuilder* builder) {
                ModifyPolicyForMode(GetParam(), builder);
                builder->CollectAllThreadsStacktrace(true);
              },
          .use_unotify = GetParam() == IsolationMode::kUnotifyWithNamespaces,
      }));
  EXPECT_THAT(result.final_status(), Eq(Result::VIOLATION));
  EXPECT_THAT(result.thread_stack_traces(), Not(IsEmpty()));
  EXPECT_THAT(result.thread_stack_traces(), SizeIs(Gt(1)));
  EXPECT_THAT(
      result.thread_stack_traces(),
      Contains(testing::Pair(_, Contains(testing::HasSubstr("start_thread")))));
  EXPECT_THAT(result.final_status(), Eq(Result::VIOLATION));
  EXPECT_THAT(result.thread_stack_traces(), Not(IsEmpty()));
  EXPECT_THAT(result.thread_stack_traces(), SizeIs(Gt(1)));
  EXPECT_THAT(result.thread_stack_traces(),
              Contains(Key(result.GetRegs()->pid())));
  auto it = absl::c_find_if(result.thread_stack_traces(),
                            [pid = result.GetRegs()->pid()](const auto& pair) {
                              return pair.first == pid;
                            });
  ASSERT_NE(it, result.thread_stack_traces().end());
  EXPECT_THAT(
      result.thread_stack_traces(),
      Contains(testing::Pair(_, Contains(testing::HasSubstr("start_thread")))));
}

TEST_F(StackTraceStandaloneTest, SymbolizationEnablesMonitor) {
  absl::ScopedMockLog log;
  EXPECT_CALL(log, Log(_, _, StartsWith("Failed to enable unotify monitor")))
      .Times(0);
  log.StartCapturingLogs();
  SymbolizationWorksCommon({});
}

TEST_P(StackTraceStandaloneTest, GetStackTraceWithDisabledStackTraces) {
  if (GetParam() == IsolationMode::kPtraceWithLandlock &&
      !sandbox2::IsLandlockSupported()) {
    GTEST_SKIP() << "Landlock not supported on this kernel";
  }
  absl::SetFlag(&FLAGS_sandbox_disable_all_stack_traces, true);
  absl::ScopedMockLog log;
  EXPECT_CALL(log, Log(_, _, StartsWith("Could not obtain stack trace")));
  log.StartCapturingLogs();
  SAPI_ASSERT_OK_AND_ASSIGN(
      Result result,
      SymbolizationCommon({
          .testno = 2,
          .final_status = Result::VIOLATION,
          .function_name = "ViolatePolicy",
          .full_function_description = "ViolatePolicy(int)",
          .modify_policy =
              [](PolicyBuilder* builder) {
                ModifyPolicyForMode(GetParam(), builder);
              },
          .use_unotify = GetParam() == IsolationMode::kUnotifyWithNamespaces,
      }));
  EXPECT_THAT(result.stack_trace(), IsEmpty());
}

INSTANTIATE_TEST_SUITE_P(
    Instantiation, StackTraceStandaloneTest,
    ::testing::Values(IsolationMode::kPtraceWithoutNamespaces,
                      IsolationMode::kPtraceWithNamespaces,
                      IsolationMode::kPtraceWithLandlock,
                      IsolationMode::kUnotifyWithNamespaces),
    [](const ::testing::TestParamInfo<IsolationMode>& info) {
      return ToString(info.param);
    });

class StackTraceNotify : public Notify {
 public:
  std::optional<std::vector<std::string>> stack_trace() const {
    return stack_trace_;
  }

  void EventSyscallViolation(const Syscall& syscall, ViolationType type) {
    SAPI_ASSERT_OK_AND_ASSIGN(stack_trace_,
                              RunLibUnwindAndSymbolizer(syscall.pid(), 16));
  }

 private:
  std::optional<std::vector<std::string>> stack_trace_;
};

TEST(StackTraceTest, UnsandboxedStackTrace) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/symbolize");
  // argv[1] = testno 2 (ViolatePolicy), argv[2] = testmode 1 (RunTest).
  std::vector<std::string> args = {path, absl::StrCat(2), absl::StrCat(1)};
  PolicyBuilder builder = CreateDefaultPermissiveTestPolicy(path);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy, builder.TryBuild());

  auto notify = std::make_unique<StackTraceNotify>();
  StackTraceNotify* notify_ptr = notify.get();
  Sandbox2 s2(std::make_unique<Executor>(path, args), std::move(policy),
              std::move(notify));
  ASSERT_TRUE(s2.RunAsync());

  Result result = s2.AwaitResult();
  EXPECT_THAT(result.final_status(), Eq(Result::VIOLATION));
  EXPECT_THAT(notify_ptr->stack_trace(),
              Optional(Contains(StartsWith("ViolatePolicy"))));
}

TEST(StackTraceTest, UnsandboxedStackTraceRecursiveLib) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/symbolize");
  // argv[1] = testno 2 (ViolatePolicy), argv[2] = testmode 3 (LibRecurse:
  // recurses 10 frames through LibRecurseA/LibRecurseB in libsymbolize_lib.so
  // before calling back into RunTest -> ViolatePolicy in the main binary).
  std::vector<std::string> args = {path, absl::StrCat(2), absl::StrCat(3)};
  PolicyBuilder builder = CreateDefaultPermissiveTestPolicy(path);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy, builder.TryBuild());

  auto notify = std::make_unique<StackTraceNotify>();
  StackTraceNotify* notify_ptr = notify.get();
  Sandbox2 s2(std::make_unique<Executor>(path, args), std::move(policy),
              std::move(notify));
  ASSERT_TRUE(s2.RunAsync());

  Result result = s2.AwaitResult();
  EXPECT_THAT(result.final_status(), Eq(Result::VIOLATION));
  EXPECT_THAT(notify_ptr->stack_trace(),
              Optional(AllOf(Contains(StartsWith("ViolatePolicy")),
                             Contains(StartsWith("LibCallCallback")),
                             Contains(StartsWith("LibRecurseA")),
                             Contains(StartsWith("LibRecurseB")))));
}

TEST_F(StackTraceStandaloneTest, FailedLibunwindSubprocessDoesNotDeadlock) {
  SymbolizationWorksCommon({});
  Comms dead_comms(-1);
  ForkClient dead_fork_client(/*pid=*/1, &dead_comms);
  ScopedSpawnOverride spawn_override;
  spawn_override.FailNextUnwindStart(&dead_fork_client);

  absl::ScopedMockLog log;
  EXPECT_CALL(log, Log(absl::LogSeverity::kError, _,
                       AllOf(HasSubstr("Starting sandboxed subprocess failed"),
                             HasSubstr("Failed to start sandboxee process"))));
  EXPECT_CALL(log, Log(absl::LogSeverity::kInfo, _,
                       StartsWith("Libunwind execution status: SETUP_ERROR")));

  const std::string path = GetTestSourcePath("sandbox2/testcases/symbolize");
  std::vector<std::string> args = {path, absl::StrCat(1), absl::StrCat(1)};
  PolicyBuilder builder = CreateDefaultPermissiveTestPolicy(path);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy, builder.TryBuild());

  Sandbox2 s2(std::make_unique<Executor>(path, args), std::move(policy));
  log.StartCapturingLogs();
  ASSERT_TRUE(s2.RunAsync());
  Result result = s2.AwaitResult();
  EXPECT_THAT(result.final_status(), Eq(Result::SIGNALED));
  EXPECT_THAT(result.reason_code(), Eq(SIGSEGV));
  EXPECT_THAT(result.stack_trace(), IsEmpty());
}

TEST(StackTraceTest, ExternalSigkillRespectsCollectStacktracesOnKill) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/symbolize");
  // testno = 4 (SleepForXSeconds) blocks in sleep() while we deliver external
  // signals directly to the sandboxee PID (bypassing Sandbox2::Kill(),
  // matching a kernel OOM SIGKILL).
  std::vector<std::string> args = {path, absl::StrCat(4), absl::StrCat(1)};
  char resolved_path[PATH_MAX];
  ASSERT_NE(realpath(path.c_str(), resolved_path), nullptr);
  const std::string expected_prog = file_util::fileops::Basename(resolved_path);
  auto wait_until_symbolize_sleeping = [&expected_prog](pid_t pid) {
    const absl::Time deadline = absl::Now() + absl::Seconds(5);
    while (util::GetProgName(pid) != expected_prog && absl::Now() < deadline) {
      absl::SleepFor(absl::Milliseconds(10));
    }
    ASSERT_THAT(util::GetProgName(pid), Eq(expected_prog));
    absl::SleepFor(absl::Seconds(1));
  };

  // Default policy skips launching libunwind on external SIGKILL.
  {
    absl::ScopedMockLog log;
    EXPECT_CALL(log, Log(_, _, StartsWith("Libunwind execution status:")))
        .Times(0);
    PolicyBuilder builder = CreateDefaultPermissiveTestPolicy(path);
    SAPI_ASSERT_OK_AND_ASSIGN(auto policy, builder.TryBuild());
    Sandbox2 s2(std::make_unique<Executor>(path, args), std::move(policy));
    log.StartCapturingLogs();
    ASSERT_TRUE(s2.RunAsync());
    ASSERT_NO_FATAL_FAILURE(wait_until_symbolize_sleeping(s2.pid()));
    ASSERT_EQ(kill(s2.pid(), SIGKILL), 0);
    Result result = s2.AwaitResult();
    EXPECT_THAT(result.final_status(), Eq(Result::SIGNALED));
    EXPECT_THAT(result.reason_code(), Eq(SIGKILL));
    EXPECT_THAT(result.stack_trace(), IsEmpty());
  }

  // Default policy with CollectAllThreadsStacktrace(true) also skips unwinding
  // and leaves thread_stack_traces() empty on external SIGKILL.
  {
    absl::ScopedMockLog log;
    EXPECT_CALL(log, Log(_, _, StartsWith("Libunwind execution status:")))
        .Times(0);
    PolicyBuilder builder = CreateDefaultPermissiveTestPolicy(path);
    builder.CollectAllThreadsStacktrace(true);
    SAPI_ASSERT_OK_AND_ASSIGN(auto policy, builder.TryBuild());
    Sandbox2 s2(std::make_unique<Executor>(path, args), std::move(policy));
    log.StartCapturingLogs();
    ASSERT_TRUE(s2.RunAsync());
    ASSERT_NO_FATAL_FAILURE(wait_until_symbolize_sleeping(s2.pid()));
    ASSERT_EQ(kill(s2.pid(), SIGKILL), 0);
    Result result = s2.AwaitResult();
    EXPECT_THAT(result.final_status(), Eq(Result::SIGNALED));
    EXPECT_THAT(result.reason_code(), Eq(SIGKILL));
    EXPECT_THAT(result.stack_trace(), IsEmpty());
    EXPECT_THAT(result.thread_stack_traces(), IsEmpty());
  }

  // CollectStacktracesOnKill(true) opts into unwinding external SIGKILL under
  // PtraceMonitor even when CollectStacktracesOnSignal(false) is set.
  {
    PolicyBuilder builder = CreateDefaultPermissiveTestPolicy(path);
    builder.CollectStacktracesOnSignal(false);
    builder.CollectStacktracesOnKill(true);
    SAPI_ASSERT_OK_AND_ASSIGN(auto policy, builder.TryBuild());
    Sandbox2 s2(std::make_unique<Executor>(path, args), std::move(policy));
    ASSERT_TRUE(s2.RunAsync());
    ASSERT_NO_FATAL_FAILURE(wait_until_symbolize_sleeping(s2.pid()));
    ASSERT_EQ(kill(s2.pid(), SIGKILL), 0);
    Result result = s2.AwaitResult();
    EXPECT_THAT(result.final_status(), Eq(Result::SIGNALED));
    EXPECT_THAT(result.reason_code(), Eq(SIGKILL));
    EXPECT_THAT(result.stack_trace(), Contains(StartsWith("SleepForXSeconds")));
  }

  // Non-SIGKILL fatal signals (e.g., SIGTERM) still collect a stack trace under
  // the default policy (governed by CollectStacktracesOnSignal).
  {
    PolicyBuilder builder = CreateDefaultPermissiveTestPolicy(path);
    SAPI_ASSERT_OK_AND_ASSIGN(auto policy, builder.TryBuild());
    Sandbox2 s2(std::make_unique<Executor>(path, args), std::move(policy));
    ASSERT_TRUE(s2.RunAsync());
    ASSERT_NO_FATAL_FAILURE(wait_until_symbolize_sleeping(s2.pid()));
    ASSERT_EQ(kill(s2.pid(), SIGTERM), 0);
    Result result = s2.AwaitResult();
    EXPECT_THAT(result.final_status(), Eq(Result::SIGNALED));
    EXPECT_THAT(result.reason_code(), Eq(SIGTERM));
    EXPECT_THAT(result.stack_trace(), Contains(StartsWith("SleepForXSeconds")));
  }

  // UnotifyMonitor does not intercept signal exits, so external SIGKILL leaves
  // stack_trace() empty even with CollectStacktracesOnKill(true).
  {
    PolicyBuilder builder = CreateDefaultPermissiveTestPolicy(path);
    builder.CollectStacktracesOnSignal(false);
    builder.CollectStacktracesOnKill(true);
    SAPI_ASSERT_OK_AND_ASSIGN(auto policy, builder.TryBuild());
    Sandbox2 s2(std::make_unique<Executor>(path, args), std::move(policy));
    ASSERT_THAT(s2.EnableUnotifyMonitor(), absl_testing::IsOk());
    ASSERT_TRUE(s2.RunAsync());
    ASSERT_NO_FATAL_FAILURE(wait_until_symbolize_sleeping(s2.pid()));
    ASSERT_EQ(kill(s2.pid(), SIGKILL), 0);
    Result result = s2.AwaitResult();
    EXPECT_THAT(result.final_status(), Eq(Result::SIGNALED));
    EXPECT_THAT(result.reason_code(), Eq(SIGKILL));
    EXPECT_THAT(result.stack_trace(), IsEmpty());
  }
}

INSTANTIATE_TEST_SUITE_P(
    Instantiation, StackTraceTest,
    ::testing::Combine(
        ::testing::Values(
            TestCase{
                .testname = "CrashMe",
                .testno = 1,
                .final_status = Result::SIGNALED,
                .full_function_description = "CrashMe(char)",
            },
            TestCase{
                .testname = "ViolatePolicy",
                .testno = 2,
                .final_status = Result::VIOLATION,
                .full_function_description = "ViolatePolicy(int)",
            },
            TestCase{
                .testname = "ExitNormally",
                .testno = 3,
                .final_status = Result::OK,
                .full_function_description = "ExitNormally(int)",
                .modify_policy =
                    [](PolicyBuilder* builder) {
                      builder->CollectStacktracesOnExit(true);
                    },
            },
            TestCase{
                .testname = "SleepForXSeconds",
                .testno = 4,
                .final_status = Result::TIMEOUT,
                .full_function_description = "SleepForXSeconds(int)",
                .wall_time_limit = absl::Seconds(1),
            },
            TestCase{
                .testname = "ViolatePolicyRecursive",
                .testno = 2,
                .testmode = 2,
                .final_status = Result::VIOLATION,
                .function_name = "ViolatePolicy",
                .full_function_description = "ViolatePolicy(int)",
            },
            TestCase{
                .testname = "ViolatePolicyRecursiveLib",
                .testno = 2,
                .testmode = 3,
                .final_status = Result::VIOLATION,
                .function_name = "ViolatePolicy",
                .full_function_description = "ViolatePolicy(int)",
            },
            TestCase{
                .testname = "ViolatePolicyForked",
                .testno = 5,
                .final_status = Result::VIOLATION,
                .function_name = "ViolatePolicy",
                .full_function_description = "ViolatePolicy(int)",
            },
            TestCase{
                .testname = "MemFdCrash",
                .testno = 1,
                .final_status = Result::SIGNALED,
                .function_name = "CrashMe",
                .full_function_description = "CrashMe(char)",
                .exec_memfd = true,
            }),
        ::testing::Values(IsolationMode::kPtraceWithoutNamespaces,
                          IsolationMode::kPtraceWithNamespaces,
                          IsolationMode::kPtraceWithLandlock,
                          IsolationMode::kUnotifyWithNamespaces)),
    [](const ::testing::TestParamInfo<std::tuple<TestCase, IsolationMode>>&
           info) {
      return absl::StrCat(std::get<0>(info.param).testname, "_",
                          ToString(std::get<1>(info.param)));
    });

}  // namespace
}  // namespace sandbox2
