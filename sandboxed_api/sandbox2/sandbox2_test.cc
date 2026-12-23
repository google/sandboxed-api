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

#include "sandboxed_api/sandbox2/sandbox2.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <syscall.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "benchmark/benchmark.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/base/log_severity.h"
#include "absl/cleanup/cleanup.h"
#include "absl/flags/flag.h"
#include "absl/log/check.h"
#include "absl/log/globals.h"
#include "absl/log/log.h"
#include "absl/log/scoped_mock_log.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "sandboxed_api/config.h"
#include "sandboxed_api/sandbox2/allowlists/all_syscalls.h"
#include "sandboxed_api/sandbox2/allowlists/enable_landlock.h"
#include "sandboxed_api/sandbox2/allowlists/namespaces.h"
#include "sandboxed_api/sandbox2/allowlists/unrestricted_networking.h"
#include "sandboxed_api/sandbox2/comms.h"
#include "sandboxed_api/sandbox2/executor.h"
#include "sandboxed_api/sandbox2/flags.h"
#include "sandboxed_api/sandbox2/fork_client.h"
#include "sandboxed_api/sandbox2/global_forkclient.h"
#include "sandboxed_api/sandbox2/notify.h"
#include "sandboxed_api/sandbox2/policy.h"
#include "sandboxed_api/sandbox2/policybuilder.h"
#include "sandboxed_api/sandbox2/result.h"
#include "sandboxed_api/sandbox2/util.h"
#include "sandboxed_api/testing.h"
#include "sandboxed_api/util/file_helpers.h"
#include "sandboxed_api/util/fileops.h"
#include "sandboxed_api/util/path.h"
#include "sandboxed_api/util/temp_file.h"
#include "sandboxed_api/util/thread.h"

namespace sandbox2 {

class Sandbox2TestPeer {
 public:
  static void TestOnlyOverrideVersion(Sandbox2& sandbox, int version) {
    sandbox.testonly_override_version_ = version;
  }
};

namespace {

using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;
using ::sapi::CreateDefaultPermissiveTestPolicy;
using ::sapi::GetTestSourcePath;
using ::testing::AllOf;
using ::testing::Eq;
using ::testing::Gt;
using ::testing::HasSubstr;
using ::testing::InSequence;
using ::testing::IsEmpty;
using ::testing::IsFalse;
using ::testing::IsTrue;
using ::testing::Lt;
using ::testing::Ne;
using ::testing::Not;
using ::testing::StartsWith;

class ScopedVLogLevel {
 public:
  ScopedVLogLevel(absl::string_view module, int level)
      : module_(module), previous_level_(absl::SetVLogLevel(module, level)) {}
  ~ScopedVLogLevel() { absl::SetVLogLevel(module_, previous_level_); }

  ScopedVLogLevel(const ScopedVLogLevel&) = delete;
  ScopedVLogLevel& operator=(const ScopedVLogLevel&) = delete;

 private:
  std::string module_;
  int previous_level_;
};

class Sandbox2Test : public ::testing::TestWithParam<bool> {
 public:
  PolicyBuilder CreateDefaultTestPolicy(absl::string_view path) {
    PolicyBuilder builder = CreateDefaultPermissiveTestPolicy(path);
    if (GetParam()) {
      builder.CollectStacktracesOnSignal(false);
    }
    return builder;
  }
  absl::Status SetUpSandbox(Sandbox2* sandbox) {
    return GetParam() ? sandbox->EnableUnotifyMonitor() : absl::OkStatus();
  }
};

// Test that aborting inside a sandbox with all userspace core dumping
// disabled reports the signal.
TEST_P(Sandbox2Test, AbortWithoutCoreDumpReturnsSignaled) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/abort");
  std::vector<std::string> args = {
      path,
  };
  auto executor = std::make_unique<Executor>(path, args);

  SAPI_ASSERT_OK_AND_ASSIGN(
      auto policy,
      CreateDefaultTestPolicy(path)
          .TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  ASSERT_THAT(SetUpSandbox(&sandbox), IsOk());
  auto result = sandbox.Run();

  ASSERT_THAT(result.final_status(), Eq(Result::SIGNALED));
  EXPECT_THAT(result.reason_code(), Eq(SIGABRT));
}

// Test that with TSYNC we are able to sandbox when multithreaded.
TEST_P(Sandbox2Test, TsyncNoMemoryChecks) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/tsync");

  auto executor =
      std::make_unique<Executor>(path, std::vector<std::string>{path});
  executor->set_enable_sandbox_before_exec(false);

  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultTestPolicy(path).TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  ASSERT_THAT(SetUpSandbox(&sandbox), IsOk());
  auto result = sandbox.Run();

  // With TSYNC, SandboxMeHere should be able to sandbox when multithreaded.
  ASSERT_EQ(result.final_status(), Result::OK);
  ASSERT_EQ(result.reason_code(), 0);
}

// Test that SandboxMeHere succeeds when already-attached threads spawn new
// threads while PtraceMonitor::InitPtraceAttach is attaching.
TEST_P(Sandbox2Test, TsyncSpawningThreads) {
  SKIP_SANITIZERS;
  const std::string path =
      GetTestSourcePath("sandbox2/testcases/tsync_spawning_threads");

  auto executor =
      std::make_unique<Executor>(path, std::vector<std::string>{path});
  executor->set_enable_sandbox_before_exec(false);

  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultTestPolicy(path).TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  ASSERT_THAT(SetUpSandbox(&sandbox), IsOk());
  auto result = sandbox.Run();

  ASSERT_EQ(result.final_status(), Result::OK);
  ASSERT_EQ(result.reason_code(), 0);
}

// Tests whether Executor(fd, std::vector<std::string>{path}, envp) constructor
// works as expected.
TEST(ExecutorTest, ExecutorFdConstructor) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  int fd = open(path.c_str(), O_RDONLY);
  ASSERT_NE(fd, -1);

  std::vector<std::string> args = {absl::StrCat("FD:", fd)};
  auto executor = std::make_unique<Executor>(fd, args);

  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultPermissiveTestPolicy(path).TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  auto result = sandbox.Run();

  EXPECT_THAT(sandbox.IsTerminated(), IsTrue());
  ASSERT_EQ(result.final_status(), Result::OK);
}

// Test that rusage is returned correctly.
TEST_P(Sandbox2Test, GetRUsageSandboxee) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  auto executor =
      std::make_unique<Executor>(path, std::vector<std::string>{path});
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultTestPolicy(path).TryBuild());

  Sandbox2 sandbox(std::move(executor), std::move(policy));
  ASSERT_THAT(SetUpSandbox(&sandbox), IsOk());
  auto result = sandbox.Run();

  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  ASSERT_TRUE(result.GetRUsageSandboxee().has_value());
  EXPECT_THAT(result.GetRUsageSandboxee()->ru_maxrss, Gt(0));
}

// Tests that we return the correct state when the sandboxee was killed by an
// external signal. Also make sure that we do not have the stack trace.
TEST_P(Sandbox2Test, SandboxeeExternalKill) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/sleep");

  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);

  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultTestPolicy(path).TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  ASSERT_THAT(SetUpSandbox(&sandbox), IsOk());
  ASSERT_TRUE(sandbox.RunAsync());
  EXPECT_THAT(sandbox.IsTerminated(), IsFalse());
  absl::SleepFor(absl::Seconds(1));
  sandbox.Kill();
  auto result = sandbox.AwaitResult();
  EXPECT_THAT(sandbox.IsTerminated(), IsTrue());
  EXPECT_EQ(result.final_status(), Result::EXTERNAL_KILL);
  EXPECT_THAT(result.stack_trace(), IsEmpty());
}

TEST_P(Sandbox2Test, SandboxeeExternalKillEnabledStacktraces) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/sleep");

  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);

  SAPI_ASSERT_OK_AND_ASSIGN(
      auto policy,
      CreateDefaultTestPolicy(path).CollectStacktracesOnKill(true).TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  ASSERT_THAT(SetUpSandbox(&sandbox), IsOk());
  ASSERT_TRUE(sandbox.RunAsync());
  EXPECT_THAT(sandbox.IsTerminated(), IsFalse());
  absl::SleepFor(absl::Seconds(1));
  sandbox.Kill();
  auto result = sandbox.AwaitResult();
  EXPECT_THAT(sandbox.IsTerminated(), IsTrue());
  EXPECT_EQ(result.final_status(), Result::EXTERNAL_KILL);
  EXPECT_THAT(result.stack_trace(), Contains(StartsWith("main")));
}

TEST_P(Sandbox2Test, SandboxeeKillDontAwait) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/sleep");

  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);

  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultTestPolicy(path).TryBuild());
  absl::Time kill_time;
  {
    Sandbox2 sandbox(std::move(executor), std::move(policy));
    ASSERT_THAT(SetUpSandbox(&sandbox), IsOk());
    ASSERT_TRUE(sandbox.RunAsync());
    EXPECT_THAT(sandbox.IsTerminated(), IsFalse());
    absl::SleepFor(absl::Seconds(1));
    sandbox.Kill();
    kill_time = absl::Now();
  }
  absl::Duration elapsed = absl::Now() - kill_time;
  EXPECT_THAT(elapsed, Lt(absl::Milliseconds(200)));
}

// Tests that we do not collect stack traces if it was disabled (signaled).
TEST_P(Sandbox2Test, SandboxeeTimeoutDisabledStacktraces) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/sleep");

  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);

  SAPI_ASSERT_OK_AND_ASSIGN(auto policy, CreateDefaultTestPolicy(path)
                                             .CollectStacktracesOnTimeout(false)
                                             .TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  ASSERT_THAT(SetUpSandbox(&sandbox), IsOk());
  absl::Time start_time = absl::Now();
  ASSERT_TRUE(sandbox.RunAsync());
  sandbox.set_walltime_limit(absl::Seconds(1));
  auto result = sandbox.AwaitResult();
  EXPECT_EQ(result.final_status(), Result::TIMEOUT);
  auto elapsed = absl::Now() - start_time;
  EXPECT_THAT(elapsed, Lt(absl::Seconds(2)));
  EXPECT_THAT(result.stack_trace(), IsEmpty());
}

TEST_P(Sandbox2Test, SandboxeeWalltimeLimitDisarmed) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/sendrecv");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultTestPolicy(path).TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  ASSERT_THAT(SetUpSandbox(&sandbox), IsOk());
  ASSERT_THAT(sandbox.RunAsync(), IsTrue());
  sandbox.set_walltime_limit(absl::Seconds(1));
  Comms& comms = *sandbox.comms();
  bool b;
  ASSERT_THAT(comms.RecvBool(&b), IsTrue());
  EXPECT_THAT(b, IsTrue());
  sandbox.set_walltime_limit(absl::ZeroDuration());
  absl::SleepFor(absl::Seconds(2));
  ASSERT_THAT(comms.SendBool(true), IsTrue());
  auto result = sandbox.AwaitResult();
  EXPECT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(0));
}

// Kills and reaps a child process when it goes out of scope.
struct ChildReaper {
  pid_t pid;
  ~ChildReaper() {
    kill(pid, SIGKILL);
    waitpid(pid, nullptr, 0);
  }
};

// A child that the host forks and execs while a sandbox is being set up must
// not inherit the Comms socket pair. Otherwise it holds the sandboxee's end
// open, and the host's Recv blocks after the sandboxee exits.
TEST(Sandbox2Test, ExecedChildDoesNotKeepCommsOpen) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  const std::string sleep_path = GetTestSourcePath("sandbox2/testcases/sleep");
  {
    // Starts the fork server first, so only the child below could hold the
    // Comms socket.
    SAPI_ASSERT_OK_AND_ASSIGN(
        auto policy, CreateDefaultPermissiveTestPolicy(path).TryBuild());
    Sandbox2 warmup(
        std::make_unique<Executor>(path, std::vector<std::string>{path}),
        std::move(policy));
    ASSERT_THAT(warmup.Run().final_status(), Eq(Result::OK));
  }

  auto executor =
      std::make_unique<Executor>(path, std::vector<std::string>{path});
  const pid_t child = fork();
  ASSERT_NE(child, -1);
  if (child == 0) {
    execl(sleep_path.c_str(), sleep_path.c_str(), nullptr);
    _exit(127);
  }
  ChildReaper reaper{child};

  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultPermissiveTestPolicy(path).TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  ASSERT_THAT(sandbox.RunAsync(), IsTrue());
  const absl::Time start = absl::Now();
  uint32_t unused;
  EXPECT_THAT(sandbox.comms()->RecvUint32(&unused), IsFalse());
  // `sleep` runs for 10 seconds, so an inherited socket would block Recv
  // until then.
  EXPECT_THAT(absl::Now() - start, Lt(absl::Seconds(5)));
  EXPECT_THAT(sandbox.AwaitResult().final_status(), Eq(Result::OK));
}

// Tests that we do not collect stack traces if it was disabled (violation).
TEST(Sandbox2Test, SandboxeeViolationDisabledStacktraces) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/sleep");

  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);

  SAPI_ASSERT_OK_AND_ASSIGN(
      auto policy, PolicyBuilder()
                       // Don't allow anything - Make sure that we'll crash.
                       .CollectStacktracesOnViolation(false)
                       .TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  ASSERT_TRUE(sandbox.RunAsync());
  auto result = sandbox.AwaitResult();
  EXPECT_EQ(result.final_status(), Result::VIOLATION);
  EXPECT_THAT(result.stack_trace(), IsEmpty());
}

TEST_P(Sandbox2Test, SandboxeeNotKilledWhenStartingThreadFinishes) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);

  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultTestPolicy(path).TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  ASSERT_THAT(SetUpSandbox(&sandbox), IsOk());
  sapi::Thread sandbox_start_thread([&sandbox]() { sandbox.RunAsync(); });
  sandbox_start_thread.Join();
  Result result = sandbox.AwaitResult();
  EXPECT_EQ(result.final_status(), Result::OK);
}

TEST(Sandbox2Test, NonExistingForserverBinaryFails) {
  const std::string path = "/non_existing_fork_server";
  std::vector<std::string> args = {path};
  auto fork_executor = std::make_unique<Executor>(path, args);
  std::unique_ptr<ForkClient> fork_client = fork_executor->StartForkServer();
  EXPECT_THAT(fork_client.get(), Eq(nullptr));
}

TEST(Sandbox2Test, CustomForkserverCanStartOnlyOnce) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/custom_fork");
  std::vector<std::string> args = {path};
  auto fork_executor = std::make_unique<Executor>(path, args);
  std::unique_ptr<ForkClient> fork_client = fork_executor->StartForkServer();
  EXPECT_THAT(fork_client.get(), Ne(nullptr));
  fork_client.reset();
  fork_client = fork_executor->StartForkServer();
  EXPECT_THAT(fork_client.get(), Eq(nullptr));
}

TEST(Sandbox2Test, StartForkServerClosesOwnedFdsAndPreventsReuse) {
  // Disable the global forkserver so GlobalForkClient::SendRequest() returns
  // main_pid == -1, exercising StartSubProcess()'s failure path while owning
  // both `exec_fd_` and `client_comms_fd_`.
  const GlobalForkserverStartModeSet saved_mode =
      absl::GetFlag(FLAGS_sandbox2_forkserver_start_mode);
  const bool was_started = GlobalForkClient::IsStarted();
  absl::Cleanup restore_forkserver = [saved_mode, was_started]() {
    absl::SetFlag(&FLAGS_sandbox2_forkserver_start_mode, saved_mode);
    if (was_started) {
      GlobalForkClient::EnsureStarted();
    }
  };
  absl::SetFlag(&FLAGS_sandbox2_forkserver_start_mode,
                GlobalForkserverStartModeSet());
  GlobalForkClient::Shutdown();

  // Failed StartSubProcess closes its owned `exec_fd_` before returning (while
  // `executor` is still alive) and marks `started_` so a second
  // StartForkServer() call fails with FailedPreconditionError instead of
  // attempting to reuse closed FDs.
  {
    int pipe_fds[2];
    ASSERT_EQ(pipe(pipe_fds), 0);
    sapi::file_util::fileops::FDCloser read_end(pipe_fds[0]);
    Executor executor(pipe_fds[1], std::vector<std::string>{"pipe_exec"});
    EXPECT_THAT(executor.StartForkServer(), Eq(nullptr));

    struct pollfd pfd = {.fd = read_end.get(), .events = POLLIN};
    ASSERT_EQ(TEMP_FAILURE_RETRY(poll(&pfd, 1, /*timeout=*/0)), 1);
    EXPECT_NE(pfd.revents & POLLHUP, 0);

    absl::ScopedMockLog log;
    EXPECT_CALL(log, Log(absl::LogSeverity::kError, testing::_,
                         HasSubstr("This executor has already been started")));
    log.StartCapturingLogs();
    EXPECT_THAT(executor.StartForkServer(), Eq(nullptr));
  }

  // Failed StartSubProcess also closes its owned `client_comms_fd_` immediately
  // (while `sandbox` is still alive), so Sandbox2::comms() observes POLLHUP.
  {
    int pipe_fds[2];
    ASSERT_EQ(pipe(pipe_fds), 0);
    sapi::file_util::fileops::FDCloser read_end(pipe_fds[0]);
    auto executor = std::make_unique<Executor>(
        pipe_fds[1], std::vector<std::string>{"pipe_exec"});
    SAPI_ASSERT_OK_AND_ASSIGN(
        auto policy, CreateDefaultPermissiveTestPolicy(
                         GetTestSourcePath("sandbox2/testcases/minimal"))
                         .TryBuild());
    Sandbox2 sandbox(std::move(executor), std::move(policy));
    Result result = sandbox.Run();
    EXPECT_THAT(result.final_status(), Eq(Result::SETUP_ERROR));
    EXPECT_THAT(result.reason_code(), Eq(Result::FAILED_SUBPROCESS));

    struct pollfd exec_pfd = {.fd = read_end.get(), .events = POLLIN};
    ASSERT_EQ(TEMP_FAILURE_RETRY(poll(&exec_pfd, 1, /*timeout=*/0)), 1);
    EXPECT_NE(exec_pfd.revents & POLLHUP, 0);

    struct pollfd comms_pfd = {.fd = sandbox.comms()->GetConnectionFD(),
                               .events = POLLIN};
    ASSERT_EQ(TEMP_FAILURE_RETRY(poll(&comms_pfd, 1, /*timeout=*/0)), 1);
    EXPECT_NE(comms_pfd.revents & POLLHUP, 0);
  }

  // Early `open(path_, O_PATH)` failure obeys the same single-shot and
  // immediate `client_comms_fd_` close invariant.
  {
    constexpr absl::string_view kMissingPath =
        "/nonexistent/sandbox2_missing_binary";
    Executor fork_executor(kMissingPath,
                           std::vector<std::string>{std::string(kMissingPath)});
    EXPECT_THAT(fork_executor.StartForkServer(), Eq(nullptr));
    absl::ScopedMockLog log;
    EXPECT_CALL(log, Log(absl::LogSeverity::kError, testing::_,
                         HasSubstr("This executor has already been started")));
    log.StartCapturingLogs();
    EXPECT_THAT(fork_executor.StartForkServer(), Eq(nullptr));

    auto sandbox_executor = std::make_unique<Executor>(
        kMissingPath, std::vector<std::string>{std::string(kMissingPath)});
    SAPI_ASSERT_OK_AND_ASSIGN(
        auto policy, CreateDefaultPermissiveTestPolicy(
                         GetTestSourcePath("sandbox2/testcases/minimal"))
                         .TryBuild());
    Sandbox2 sandbox(std::move(sandbox_executor), std::move(policy));
    Result result = sandbox.Run();
    EXPECT_THAT(result.final_status(), Eq(Result::SETUP_ERROR));
    EXPECT_THAT(result.reason_code(), Eq(Result::FAILED_SUBPROCESS));

    struct pollfd comms_pfd = {.fd = sandbox.comms()->GetConnectionFD(),
                               .events = POLLIN};
    ASSERT_EQ(TEMP_FAILURE_RETRY(poll(&comms_pfd, 1, /*timeout=*/0)), 1);
    EXPECT_NE(comms_pfd.revents & POLLHUP, 0);
  }
}

TEST_P(Sandbox2Test, CustomForkserverWorks) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/custom_fork");
  std::vector<std::string> args = {path};
  auto fork_executor = std::make_unique<Executor>(path, args);
  std::unique_ptr<ForkClient> fork_client = fork_executor->StartForkServer();
  ASSERT_THAT(fork_client.get(), Ne(nullptr));

  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultTestPolicy(path).TryBuild());

  Sandbox2 sandbox(std::make_unique<Executor>(fork_client.get()),
                   std::move(policy));
  ASSERT_THAT(SetUpSandbox(&sandbox), IsOk());
  Result result = sandbox.Run();
  EXPECT_EQ(result.final_status(), Result::OK);
}

TEST_P(Sandbox2Test, PthreadsWork) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/pthreads");
  std::vector<std::string> args = {path};
  auto fork_executor = std::make_unique<Executor>(path, args);
  std::unique_ptr<ForkClient> fork_client = fork_executor->StartForkServer();
  ASSERT_THAT(fork_client.get(), Ne(nullptr));

  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultTestPolicy(path).TryBuild());

  Sandbox2 sandbox(std::make_unique<Executor>(fork_client.get()),
                   std::move(policy));
  ASSERT_THAT(SetUpSandbox(&sandbox), IsOk());
  Result result = sandbox.Run();
  EXPECT_EQ(result.final_status(), Result::OK);
  EXPECT_EQ(result.reason_code(), 0);
}

TEST(Sandbox2Test, PthreadsWorkNoNamespaces) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/pthreads");
  std::vector<std::string> args = {path};
  auto fork_executor = std::make_unique<Executor>(path, args);
  std::unique_ptr<ForkClient> fork_client = fork_executor->StartForkServer();
  ASSERT_THAT(fork_client.get(), Ne(nullptr));

  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            PolicyBuilder()
                                .DefaultAction(sandbox2::AllowAllSyscalls())
                                .DisableNamespaces(NamespacesToken())
                                .TryBuild());

  Sandbox2 sandbox(std::make_unique<Executor>(fork_client.get()),
                   std::move(policy));
  Result result = sandbox.Run();
  EXPECT_EQ(result.final_status(), Result::OK);
  EXPECT_EQ(result.reason_code(), 0);
}

TEST(StarvationTest, MonitorIsNotStarvedByTheSandboxee) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/starve");

  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  executor->limits()->set_walltime_limit(absl::Seconds(5));

  SAPI_ASSERT_OK_AND_ASSIGN(
      auto policy,
      CreateDefaultPermissiveTestPolicy(path)
          .CollectStacktracesOnTimeout(
              false)  // collecting the stack trace might impact timing
          .TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));

  auto start = absl::Now();
  ASSERT_THAT(sandbox.RunAsync(), IsTrue());
  auto result = sandbox.AwaitResult();
  EXPECT_THAT(result.final_status(), Eq(Result::TIMEOUT));

  auto elapsed = absl::Now() - start;
  EXPECT_THAT(elapsed, Lt(absl::Seconds(10)));
}

// Mirrors a common way of cancelling a sandboxee: SIGTERM is sent directly to
// the main PID, and if it is still running after a grace period, the sandbox is
// killed with Sandbox2::Kill().
//
// Worker processes of `starve` flood the monitor with SIGPROF stops so that
// `PidWaiter` batches statuses. SIGTERM (which `starve` survives) is sent to
// the main PID one at a time until its signal-delivery-stop is observed to be
// collected by `PidWaiter` but not yet processed. At that point the sandbox is
// killed. `KillSandboxee()` runs before the monitor processes any further
// collected statuses, so the collected SIGTERM stop is stale by the time it
// would be processed: SIGKILL has already woken the main PID from it.
class StaleSignalStopNotify : public Notify {
 public:
  ~StaleSignalStopNotify() override {
    done_.store(true, std::memory_order_relaxed);
    if (sigterm_thread_.IsJoinable()) {
      sigterm_thread_.Join();
    }
  }

  void set_sandbox(Sandbox2* sandbox) { sandbox_ = sandbox; }
  bool race_triggered() const { return killed_; }
  int stale_main_signal_events() const { return stale_main_signal_events_; }

  bool EventStarted(pid_t pid, Comms* comms) override {
    main_pid_ = pid;
    trigger_deadline_ = absl::Now() + kTriggerBudget;
    return true;
  }

  void EventSignal(pid_t pid, int sig_no) override {
    if (sandbox_ == nullptr) {
      return;
    }
    if (pid == main_pid_) {
      if (killed_) {
        // A signal-delivery-stop for the main PID was processed after the
        // sandbox was killed, i.e. a stale status was acted upon.
        ++stale_main_signal_events_;
      }
      sigterm_in_flight_.store(false, std::memory_order_release);
      return;
    }
    if (sig_no != SIGPROF || killed_) {
      return;
    }
    // Stop trying well before the walltime limit so that the timeout path
    // cannot interfere with the outcome.
    if (absl::Now() > trigger_deadline_) {
      done_.store(true, std::memory_order_relaxed);
      return;
    }
    if (!sigterm_thread_.IsJoinable()) {
      sigterm_thread_ = sapi::Thread([this]() {
        while (!done_.load(std::memory_order_relaxed)) {
          if (!sigterm_in_flight_.exchange(true, std::memory_order_acq_rel)) {
            kill(main_pid_, SIGTERM);
          }
          absl::SleepFor(absl::Microseconds(50));
        }
      });
    }
    // This runs on the monitor thread, so if the main PID is in a ptrace-stop
    // ("t") whose waitable event has already been consumed, that status must be
    // collected in `PidWaiter` and not yet processed.
    if (!sigterm_in_flight_.load(std::memory_order_acquire) ||
        !absl::StartsWith(util::GetProcStatusLine(main_pid_, "State"), "t")) {
      return;
    }
    siginfo_t info{};
    if (waitid(P_PID, main_pid_, &info, WSTOPPED | WNOHANG | WNOWAIT) != 0 ||
        info.si_pid != 0) {
      return;
    }
    done_.store(true, std::memory_order_relaxed);
    killed_ = true;
    sandbox_->Kill();
  }

 private:
  static constexpr absl::Duration kTriggerBudget = absl::Seconds(5);

  Sandbox2* sandbox_ = nullptr;
  pid_t main_pid_ = -1;
  absl::Time trigger_deadline_ = absl::InfiniteFuture();
  std::atomic<bool> sigterm_in_flight_{false};
  std::atomic<bool> done_{false};
  sapi::Thread sigterm_thread_;
  bool killed_ = false;
  int stale_main_signal_events_ = 0;
};

TEST(StarvationTest, StaleSignalStopDoesNotSkipPtraceEventExit) {
  constexpr int kMaxAttempts = 3;
  const std::string path = GetTestSourcePath("sandbox2/testcases/starve");
  for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
    std::vector<std::string> args = {path};
    auto executor = std::make_unique<Executor>(path, args);
    executor->limits()->set_walltime_limit(absl::Seconds(10));
    SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                              CreateDefaultPermissiveTestPolicy(path)
                                  .CollectStacktracesOnKill(false)
                                  .CollectStacktracesOnTimeout(false)
                                  .TryBuild());
    auto notify = std::make_unique<StaleSignalStopNotify>();
    StaleSignalStopNotify* notify_ptr = notify.get();
    Sandbox2 sandbox(std::move(executor), std::move(policy), std::move(notify));
    notify_ptr->set_sandbox(&sandbox);

    ASSERT_THAT(sandbox.RunAsync(), IsTrue());
    Result result = sandbox.AwaitResult();
    if (!notify_ptr->race_triggered()) {
      LOG(INFO) << "Attempt " << attempt
                << ": race not reproduced, result: " << result.ToString();
      continue;
    }
    EXPECT_THAT(result.final_status(), Eq(Result::EXTERNAL_KILL));
    EXPECT_THAT(notify_ptr->stale_main_signal_events(), Eq(0));
    // EventPtraceExit() must have run for the main PID to populate the regs.
    ASSERT_THAT(result.GetRegs(), Ne(nullptr));
    EXPECT_THAT(result.GetRegs()->pid(), Gt(0));
    return;
  }
  GTEST_SKIP() << "Race not reproduced in " << kMaxAttempts << " attempts";
}

TEST_P(Sandbox2Test, TerminatingProcessGroup) {
  // Scenario:
  //   Sandboxer process is moved to a new process group after the sandboxee is
  //   launched. Afterwards the process group of sandboxer's parent is killed.
  // Expected result:
  //   The sandboxee should not be killed, sandboxee's status should be properly
  //   reported to the sandboxer.
  int sv[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
  util::CharPtrArray argv = util::CharPtrArray::FromStringVector({
      GetTestSourcePath("sandbox2/testcases/terminate_process_group"),
      absl::StrCat("--comms_fd=", sv[1]),
      absl::StrCat("--unotify_monitor=", GetParam()),
  });
  Comms comms(sv[0]);
  pid_t pid = fork();
  if (pid == 0) {
    close(sv[0]);
    util::Execveat(AT_FDCWD, argv.data()[0], argv.data(), environ, 0);
    PLOG(FATAL) << "Could not exeveat";
  }
  close(sv[1]);
  bool unused;
  // Wait for the sandboxee to be started
  ASSERT_TRUE(comms.RecvBool(&unused));
  // Kill sandboxer's parent process group.
  ASSERT_EQ(kill(-pid, SIGTERM), 0);
  // Wait for sandboxer's parent termination.
  int status;
  ASSERT_THAT(waitpid(pid, &status, 0), Eq(pid))
      << absl::ErrnoToStatus(errno, "waiting for process to be terimnated");
  ASSERT_TRUE(WIFSIGNALED(status));
  EXPECT_THAT(WTERMSIG(status), Eq(SIGTERM));
  // Wait for sandboxee to be potentially killed as a result of the parent
  // termination.
  absl::SleepFor(absl::Seconds(1));
  // Communicate to the sandboxee it can exit.
  ASSERT_TRUE(comms.SendBool(true));
  // Wait for notification about clean sandboxee exit.
  ASSERT_TRUE(comms.RecvBool(&unused));
}

TEST(Sandbox2Test, SharedMountNamespaceWorks) {
  SKIP_SANITIZERS;
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy, CreateDefaultPermissiveTestPolicy(path)
                                             .UseForkServerSharedNetNs()
                                             .TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  ABSL_ASSERT_OK(sandbox.EnableSharedMountNamespace());
  auto result = sandbox.Run();
  ASSERT_EQ(result.final_status(), sandbox2::Result::OK);
  EXPECT_EQ(result.reason_code(), 0);
}

TEST(Sandbox2Test, SharedMountNamespaceWorksWithUnrestrictedNetworking) {
  SKIP_SANITIZERS;

  GlobalForkClient::Shutdown();
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultPermissiveTestPolicy(path)
                                .Allow(sandbox2::UnrestrictedNetworking())
                                .TryBuild());
  Sandbox2 sandbox(std::make_unique<Executor>(path, args), std::move(policy));
  ASSERT_THAT(sandbox.EnableSharedMountNamespace(), IsOk());
  Result result = sandbox.Run();
  ASSERT_EQ(result.final_status(), Result::OK);
  EXPECT_EQ(result.reason_code(), 0);
}

TEST(Sandbox2Test, EnableUnotifyMonitorFailsWithoutNamespaces) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  PolicyBuilder builder;
  builder.DefaultAction(sandbox2::AllowAllSyscalls())
      .DisableNamespaces(sandbox2::NamespacesToken());
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy, builder.TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  EXPECT_THAT(sandbox.EnableUnotifyMonitor(),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("Unotify monitor can only be used together "
                                 "with namespaces")));
}

TEST(Sandbox2Test, EnableUnotifyMonitorFailsWithLandlock) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  PolicyBuilder builder = CreateDefaultPermissiveTestPolicy(path);
  builder.EnableLandlock(sandbox2::EnableLandlock())
      .AddNetworkProxyHandlerPolicy(/*filter_unix_sockets=*/true);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy, builder.TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  EXPECT_THAT(
      sandbox.EnableUnotifyMonitor(),
      StatusIs(absl::StatusCode::kFailedPrecondition,
               HasSubstr("Using unotify monitor with Landlock mode is not "
                         "fully supported yet")));
}

TEST(Sandbox2Test, EnableUnotifyMonitorFailsWithCollectStacktracesOnSignal) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  PolicyBuilder builder = CreateDefaultPermissiveTestPolicy(path);
  builder.CollectStacktracesOnSignal(true);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy, builder.TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  EXPECT_THAT(sandbox.EnableUnotifyMonitor(),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("Unotify monitor cannot collect stack traces "
                                 "on signal")));
}

TEST(Sandbox2Test, EnableUnotifyMonitorFailsWithCollectStacktracesOnExit) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  PolicyBuilder builder = CreateDefaultPermissiveTestPolicy(path);
  builder.CollectStacktracesOnSignal(false);
  builder.CollectStacktracesOnExit(true);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy, builder.TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  EXPECT_THAT(sandbox.EnableUnotifyMonitor(),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("Unotify monitor cannot collect stack traces "
                                 "on normal exit")));
}

TEST_P(Sandbox2Test, EnableSharedMemoryCommsWorks) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/tsync");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  executor->set_enable_sandbox_before_exec(false);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultTestPolicy(path).TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  ASSERT_THAT(SetUpSandbox(&sandbox), IsOk());
  ASSERT_THAT(sandbox.EnableSharedMemoryComms(), IsOk());
  auto result = sandbox.Run();
  EXPECT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(0));
}

TEST(Sandbox2Test, EnableSharedMemoryCommsFailsWhenAlreadyLaunched) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultPermissiveTestPolicy(path).TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  auto result = sandbox.Run();
  EXPECT_THAT(sandbox.EnableSharedMemoryComms(),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("Sandbox was already launched")));
}

TEST(Sandbox2Test, EnableSharedMemoryCommsFailsInPreExecveMode) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultPermissiveTestPolicy(path).TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  EXPECT_THAT(
      sandbox.EnableSharedMemoryComms(),
      StatusIs(absl::StatusCode::kFailedPrecondition,
               HasSubstr("Shared memory comms should be enabled manually in "
                         "pre-execve mode")));
}

TEST(Sandbox2Test, EnableSharedMemoryCommsFailsWithTooSmallSize) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  executor->set_enable_sandbox_before_exec(false);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultPermissiveTestPolicy(path).TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  EXPECT_THAT(
      sandbox.EnableSharedMemoryComms(kDefaultCommsSharedMemorySize - 1),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("Shared memory size must be at least")));
}

TEST(Sandbox2Test, EnableSharedMountNamespaceFailsWhenAlreadyLaunched) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultPermissiveTestPolicy(path).TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  auto result = sandbox.Run();
  EXPECT_THAT(sandbox.EnableSharedMountNamespace(),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("Sandbox was already launched")));
}

TEST(Sandbox2Test, EnableSharedMountNamespaceFailsWithoutNamespaces) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  PolicyBuilder builder;
  builder.DefaultAction(sandbox2::AllowAllSyscalls())
      .DisableNamespaces(sandbox2::NamespacesToken());
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy, builder.TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  EXPECT_THAT(sandbox.EnableSharedMountNamespace(),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("Shared mount namespace can only be used "
                                 "together with namespaces")));
}

TEST(Sandbox2Test, EnableSharedMountNamespaceFailsWithLandlock) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  PolicyBuilder builder = CreateDefaultPermissiveTestPolicy(path);
  builder.EnableLandlock(sandbox2::EnableLandlock())
      .AddNetworkProxyHandlerPolicy(/*filter_unix_sockets=*/true);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy, builder.TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  EXPECT_THAT(sandbox.EnableSharedMountNamespace(),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("Shared mount namespace is not supported "
                                 "together with Landlock mode")));
}

TEST(Sandbox2Test, EnableSharedMountNamespaceFailsWithPerSandboxeeNetNs) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultPermissiveTestPolicy(path).TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  EXPECT_THAT(sandbox.EnableSharedMountNamespace(),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("Shared mount namespace requires "
                                 "UseForkServerSharedNetNs() or "
                                 "UnrestrictedNetworking()")));
}

TEST(Sandbox2Test, EnableSharedMountNamespaceFailsWithTmpfsMount) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  PolicyBuilder builder = CreateDefaultPermissiveTestPolicy(path);
  builder.AddTmpfs("/tmp", 4ULL << 20).UseForkServerSharedNetNs();
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy, builder.TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  EXPECT_THAT(sandbox.EnableSharedMountNamespace(),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("Shared mount namespace cannot be used "
                                 "with tmpfs mounts.")));
}

TEST(Sandbox2Test, SharedMountNamespaceRejectsWritableRoot) {
  SKIP_SANITIZERS;

  // A writable root, like tmpfs, is implicit per-instance state that
  // should not be silently sharable -- EnableSharedMountNamespace() must
  // reject it the same way it already rejects tmpfs. The check runs
  // during policy validation, before the sandboxee is ever executed, so
  // this reuses the existing minimal testcase rather than needing a
  // purpose-built binary.
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  auto executor =
      std::make_unique<Executor>(path, std::vector<std::string>{path});
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            sandbox2::PolicyBuilder()
                                .DefaultAction(sandbox2::AllowAllSyscalls())
                                .UseForkServerSharedNetNs()
                                .SetRootWritable()
                                .TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  EXPECT_THAT(sandbox.EnableSharedMountNamespace(),
              StatusIs(absl::StatusCode::kFailedPrecondition));
}

TEST(SharedMemoryTest, SharedMemoryDataTransferWorks) {
  SKIP_SANITIZERS;
  const std::string path =
      GetTestSourcePath("sandbox2/testcases/shared_memory");
  std::vector<std::string> args = {path, "2"};
  auto executor = std::make_unique<sandbox2::Executor>(path, args);

  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultPermissiveTestPolicy(path).TryBuild());
  sandbox2::Sandbox2 s2(std::move(executor), std::move(policy));
  SAPI_ASSERT_OK_AND_ASSIGN(auto res,
                            s2.CreateSharedMemoryMapping({.size = 100 << 20}));
  // Cannot create another shared memory mapping.
  EXPECT_THAT(s2.CreateSharedMemoryMapping({.size = 100 << 20}),
              StatusIs(absl::StatusCode::kFailedPrecondition));
  res->data()[0] = 'Z';
  auto result = s2.Run();

  ASSERT_EQ(result.final_status(), sandbox2::Result::OK);
  EXPECT_EQ(result.reason_code(), 0);
  EXPECT_EQ(res->data()[0], 'A');
}

TEST(SharedMemoryTest, SharedMemoryCannotBeEnabledAfterLaunch) {
  SKIP_SANITIZERS;
  const std::string path =
      GetTestSourcePath("sandbox2/testcases/shared_memory");
  std::vector<std::string> args = {path, "2"};
  auto executor = std::make_unique<sandbox2::Executor>(path, args);

  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultPermissiveTestPolicy(path).TryBuild());
  sandbox2::Sandbox2 s2(std::move(executor), std::move(policy));
  ASSERT_THAT(s2.RunAsync(), IsTrue());

  // Cannot enable shared memory comms after the sandbox is launched.
  EXPECT_THAT(s2.CreateSharedMemoryMapping({.size = 100 << 20}),
              StatusIs(absl::StatusCode::kFailedPrecondition));

  auto result = s2.AwaitResult();
  ASSERT_EQ(result.final_status(), sandbox2::Result::OK);
}

TEST_P(Sandbox2Test, AllowAllSyscallsFlag) {
  absl::SetFlag(&FLAGS_sandbox2_danger_danger_permit_all, true);
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  PolicyBuilder builder;
  builder.CollectStacktracesOnSignal(false);
  sapi::AddSanitizerAndCoverageDirs(builder, path);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy, builder.TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));

  ASSERT_THAT(SetUpSandbox(&sandbox), IsOk());
  auto result = sandbox.Run();
  ASSERT_EQ(result.final_status(), sandbox2::Result::OK);
  EXPECT_EQ(result.reason_code(), 0);
}

TEST_P(Sandbox2Test, AllowAllSyscallsAndLogFlag) {
  SAPI_ASSERT_OK_AND_ASSIGN(
      std::string log_path,
      sapi::CreateNamedTempFileAndClose(
          sapi::file::JoinPath(sapi::GetTestTempPath(), "log")));
  absl::SetFlag(&FLAGS_sandbox2_danger_danger_permit_all_and_log, log_path);
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  PolicyBuilder builder;
  builder.CollectStacktracesOnSignal(false);
  sapi::AddSanitizerAndCoverageDirs(builder, path);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy, builder.TryBuild());
  {
    Sandbox2 sandbox(std::move(executor), std::move(policy));
    ASSERT_THAT(SetUpSandbox(&sandbox), IsOk());
    auto result = sandbox.Run();
    ASSERT_EQ(result.final_status(), sandbox2::Result::OK);
    EXPECT_EQ(result.reason_code(), 0);
  }
  std::string log_contents;
  ASSERT_THAT(
      sapi::file::GetContents(log_path, &log_contents, sapi::file::Defaults()),
      IsOk());
  EXPECT_THAT(log_contents, Not(IsEmpty()));
}

TEST_P(Sandbox2Test, PreProtobufConfigVersionWorks) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/tsync");

  auto executor =
      std::make_unique<Executor>(path, std::vector<std::string>{path});
  executor->set_enable_sandbox_before_exec(false);
  executor->ipc()->MapDupedFd(1, Comms::kSandbox2ClientCommsFD);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultTestPolicy(path).TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  // Set an old version number to trigger the pre-protobuf config version.
  Sandbox2TestPeer::TestOnlyOverrideVersion(sandbox, 1);
  ASSERT_THAT(SetUpSandbox(&sandbox), IsOk());
  auto result = sandbox.Run();
  ASSERT_EQ(result.final_status(), sandbox2::Result::OK);
  EXPECT_EQ(result.reason_code(), 0);
}

TEST_P(Sandbox2Test, MalformedSandboxeeVersionDoesNotCrashHost) {
  const std::string path =
      GetTestSourcePath("sandbox2/testcases/malformed_version");

  auto executor =
      std::make_unique<Executor>(path, std::vector<std::string>{path});
  executor->set_enable_sandbox_before_exec(false);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultTestPolicy(path).TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));

  absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
  EXPECT_CALL(log, Log(absl::LogSeverity::kError, testing::_,
                       HasSubstr("Failed to parse version from sandboxee")));
  log.StartCapturingLogs();

  ASSERT_THAT(SetUpSandbox(&sandbox), IsOk());
  // The host must not crash on an unparsable version, but the sandboxee never
  // completes the handshake, so setup is expected to fail.
  auto result = sandbox.Run();
  log.StopCapturingLogs();
  EXPECT_EQ(result.final_status(), sandbox2::Result::SETUP_ERROR);
}

TEST_P(Sandbox2Test, DumpStackTrace) {
  ScopedVLogLevel ptrace_vlog("monitor_ptrace", 1);
  ScopedVLogLevel unotify_vlog("monitor_unotify", 1);
  const std::string path = GetTestSourcePath("sandbox2/testcases/sendrecv");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultTestPolicy(path).TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  ASSERT_THAT(SetUpSandbox(&sandbox), IsOk());
  ASSERT_THAT(sandbox.RunAsync(), IsTrue());
  Comms& comms = *sandbox.comms();
  absl::ScopedMockLog log;
  std::vector<std::string> stack;
  absl::Notification log_matched;
  {
    testing::InSequence seq;
    EXPECT_CALL(log, Log(absl::LogSeverity::kInfo, testing::_,
                         StartsWith("SANDBOX STACK: PID:")));
    EXPECT_CALL(log,
                Log(absl::LogSeverity::kInfo, testing::_, StartsWith("  ")))
        .Times(testing::AtLeast(1))
        .WillRepeatedly(
            [&stack](absl::LogSeverity severity, const std::string& file_path,
                     const std::string& message) { stack.push_back(message); });
    EXPECT_CALL(log, Log(absl::LogSeverity::kInfo, testing::_, StartsWith("]")))
        .WillOnce([&log_matched] { log_matched.Notify(); });
    EXPECT_CALL(log, Log(absl::LogSeverity::kInfo, testing::_, testing::_))
        .Times(testing::AnyNumber());
  }
  bool b;
  ASSERT_THAT(comms.RecvBool(&b), IsTrue());
  EXPECT_THAT(b, IsTrue());
  log.StartCapturingLogs();
  sandbox.DumpStackTrace();
  EXPECT_THAT(log_matched.WaitForNotificationWithTimeout(absl::Seconds(5)),
              IsTrue());
  EXPECT_THAT(stack, Contains(StartsWith("  main")));
  log.StopCapturingLogs();
  ASSERT_THAT(comms.SendBool(true), IsTrue());
  auto result = sandbox.AwaitResult();
  EXPECT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(0));
}

class ScopedPidfd {
 public:
  explicit ScopedPidfd(int fd = -1) : fd_(fd) {}
  ~ScopedPidfd() {
    if (fd_ >= 0) {
      close(fd_);
    }
  }
  ScopedPidfd(const ScopedPidfd&) = delete;
  ScopedPidfd& operator=(const ScopedPidfd&) = delete;

  void Reset(int fd) {
    if (fd_ >= 0) {
      close(fd_);
    }
    fd_ = fd;
  }

  int get() const { return fd_; }

  bool WaitForExit(int timeout_ms) const {
    if (fd_ < 0) {
      return false;
    }
    pollfd pfd = {.fd = fd_, .events = POLLIN};
    int ret = TEMP_FAILURE_RETRY(poll(&pfd, 1, timeout_ms));
    return ret == 1 && (pfd.revents & POLLIN) != 0;
  }

 private:
  int fd_ = -1;
};

class PidfdCaptureNotify : public Notify {
 public:
  PidfdCaptureNotify(Sandbox2** sandbox_ptr, bool allow_start,
                     ScopedPidfd* init_pidfd, ScopedPidfd* main_pidfd)
      : sandbox_ptr_(sandbox_ptr),
        allow_start_(allow_start),
        init_pidfd_(init_pidfd),
        main_pidfd_(main_pidfd) {}

  bool EventStarted(pid_t pid, Comms* comms) override {
    main_pidfd_->Reset(util::PidfdOpen(pid));
    if (*sandbox_ptr_ != nullptr && (*sandbox_ptr_)->init_pid() > 0) {
      init_pidfd_->Reset(util::PidfdOpen((*sandbox_ptr_)->init_pid()));
    }
    return allow_start_;
  }

 private:
  Sandbox2** sandbox_ptr_;
  bool allow_start_;
  ScopedPidfd* init_pidfd_;
  ScopedPidfd* main_pidfd_;
};

void ExpectProcessExited(const ScopedPidfd& pidfd) {
  ASSERT_THAT(pidfd.get(), Gt(-1));
  bool exited = pidfd.WaitForExit(/*timeout_ms=*/2000);
  if (!exited) {
    util::PidfdSendSignal(pidfd.get(), SIGKILL);
  }
  EXPECT_THAT(exited, IsTrue());
}

TEST_P(Sandbox2Test, FailsOnInvalidLimits) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  executor->limits()->set_rlimit_as(
      rlimit64{.rlim_cur = RLIM_INFINITY, .rlim_max = 1024 * 1024 * 1024});
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultTestPolicy(path).TryBuild());
  ScopedPidfd init_pidfd;
  ScopedPidfd main_pidfd;
  Sandbox2* sandbox_ptr = nullptr;
  Sandbox2 sandbox(
      std::move(executor), std::move(policy),
      std::make_unique<PidfdCaptureNotify>(&sandbox_ptr, /*allow_start=*/true,
                                           &init_pidfd, &main_pidfd));
  sandbox_ptr = &sandbox;
  ASSERT_THAT(SetUpSandbox(&sandbox), IsOk());
  auto result = sandbox.Run();
  EXPECT_THAT(result.final_status(), Eq(Result::SETUP_ERROR));
  EXPECT_THAT(result.reason_code(), Eq(Result::FAILED_LIMITS));
  ExpectProcessExited(init_pidfd);
  ExpectProcessExited(main_pidfd);
}

TEST(Sandbox2Test, AbortOnStartKillsInitAndSandboxee) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/sleep");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  executor->set_enable_sandbox_before_exec(false);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultPermissiveTestPolicy(path).TryBuild());
  ScopedPidfd init_pidfd;
  ScopedPidfd main_pidfd;
  Sandbox2* sandbox_ptr = nullptr;
  Sandbox2 sandbox(
      std::move(executor), std::move(policy),
      std::make_unique<PidfdCaptureNotify>(&sandbox_ptr, /*allow_start=*/false,
                                           &init_pidfd, &main_pidfd));
  sandbox_ptr = &sandbox;
  auto result = sandbox.Run();
  EXPECT_THAT(result.final_status(), Eq(Result::SETUP_ERROR));
  EXPECT_THAT(result.reason_code(), Eq(Result::FAILED_NOTIFY));
  ExpectProcessExited(init_pidfd);
  ExpectProcessExited(main_pidfd);
}

TEST(Sandbox2Test, AbortOnStartKillsSandboxeeWithoutNamespaces) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/sleep");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  executor->set_enable_sandbox_before_exec(false);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            PolicyBuilder()
                                .DefaultAction(AllowAllSyscalls())
                                .DisableNamespaces(NamespacesToken())
                                .TryBuild());
  ScopedPidfd init_pidfd;
  ScopedPidfd main_pidfd;
  Sandbox2* sandbox_ptr = nullptr;
  Sandbox2 sandbox(
      std::move(executor), std::move(policy),
      std::make_unique<PidfdCaptureNotify>(&sandbox_ptr, /*allow_start=*/false,
                                           &init_pidfd, &main_pidfd));
  sandbox_ptr = &sandbox;
  auto result = sandbox.Run();
  EXPECT_THAT(result.final_status(), Eq(Result::SETUP_ERROR));
  EXPECT_THAT(result.reason_code(), Eq(Result::FAILED_NOTIFY));
  EXPECT_THAT(init_pidfd.get(), Eq(-1));
  ExpectProcessExited(main_pidfd);
}

class LowerLimitNotify : public Notify {
 public:
  bool EventStarted(pid_t pid, Comms* comms) override {
    rlimit64 rlim = {.rlim_cur = rlim64_t{100} * 1024 * 1024 * 1024,
                     .rlim_max = rlim64_t{100} * 1024 * 1024 * 1024};
    return prlimit64(pid, RLIMIT_AS, &rlim, nullptr) == 0;
  }
};

TEST_P(Sandbox2Test, IgnoresMoreLaxLimits) {
  SKIP_SANITIZERS;
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  executor->limits()->set_rlimit_as(
      rlimit64{.rlim_cur = RLIM_INFINITY, .rlim_max = RLIM_INFINITY});
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultTestPolicy(path).TryBuild());
  auto notify = std::make_unique<LowerLimitNotify>();
  Sandbox2 sandbox(std::move(executor), std::move(policy), std::move(notify));
  ASSERT_THAT(SetUpSandbox(&sandbox), IsOk());
  auto result = sandbox.Run();
  EXPECT_THAT(result.final_status(), Eq(Result::OK));
}

TEST(Sandbox2Test, VlogLogsFilesystem) {
  ScopedVLogLevel vlog("monitor_base", 1);

  absl::ScopedMockLog log;
  EXPECT_CALL(log, Log(absl::LogSeverity::kInfo, testing::_,
                       HasSubstr("Outside entries mapped to chroot:")));

  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultPermissiveTestPolicy(path).TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  log.StartCapturingLogs();
  auto result = sandbox.Run();
  ASSERT_EQ(result.final_status(), sandbox2::Result::OK);
  EXPECT_EQ(result.reason_code(), 0);
}

TEST(Sandbox2Test, LogsSetupLatencyBreakdown) {
  absl::SetFlag(&FLAGS_sandbox2_log_setup_latency_breakdown, true);

  absl::ScopedMockLog log;
  EXPECT_CALL(log, Log(absl::LogSeverity::kInfo, testing::_,
                       HasSubstr("Setup latency breakdown:")));
  EXPECT_CALL(log, Log(absl::LogSeverity::kInfo, testing::_,
                       HasSubstr("Prepare chroot:")));
  EXPECT_CALL(log, Log(absl::LogSeverity::kInfo, testing::_,
                       HasSubstr("Landlock enforcement:")))
      .Times(0);

  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultPermissiveTestPolicy(path).TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  log.StartCapturingLogs();
  auto result = sandbox.Run();
  ASSERT_EQ(result.final_status(), sandbox2::Result::OK);
  EXPECT_EQ(result.reason_code(), 0);
}

TEST_P(Sandbox2Test, MainThreadExitNetworkViolation) {
  const std::string path =
      GetTestSourcePath("sandbox2/testcases/main_thread_exit");
  std::vector<std::string> args = {path, "network_violation"};
  auto executor = std::make_unique<Executor>(path, args);
  SAPI_ASSERT_OK_AND_ASSIGN(
      auto policy,
      CreateDefaultTestPolicy(path).AddNetworkProxyPolicy().TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  ASSERT_THAT(SetUpSandbox(&sandbox), IsOk());
  auto result = sandbox.Run();
  EXPECT_THAT(result.final_status(), Eq(Result::VIOLATION));
  EXPECT_THAT(result.reason_code(), Eq(Result::VIOLATION_NETWORK));
  EXPECT_THAT(result.GetRUsageSandboxee().has_value(), IsTrue());
}

TEST_P(Sandbox2Test, MainThreadExitExternalKill) {
  const std::string path =
      GetTestSourcePath("sandbox2/testcases/main_thread_exit");
  std::vector<std::string> args = {path, "wait"};
  auto executor = std::make_unique<Executor>(path, args);
  SAPI_ASSERT_OK_AND_ASSIGN(
      auto policy,
      CreateDefaultTestPolicy(path).CollectStacktracesOnKill(false).TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  ASSERT_THAT(SetUpSandbox(&sandbox), IsOk());
  ASSERT_THAT(sandbox.RunAsync(), IsTrue());
  bool ready = false;
  ASSERT_THAT(sandbox.comms()->RecvBool(&ready), IsTrue());
  sandbox.Kill();
  auto result = sandbox.AwaitResult();
  EXPECT_THAT(result.final_status(), Eq(Result::EXTERNAL_KILL));
  EXPECT_THAT(result.reason_code(), Eq(0));
  EXPECT_THAT(result.GetRUsageSandboxee().has_value(), IsTrue());
}

TEST_P(Sandbox2Test, MainThreadExitTimeout) {
  const std::string path =
      GetTestSourcePath("sandbox2/testcases/main_thread_exit");
  std::vector<std::string> args = {path, "wait"};
  auto executor = std::make_unique<Executor>(path, args);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy, CreateDefaultTestPolicy(path)
                                             .CollectStacktracesOnTimeout(false)
                                             .TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  ASSERT_THAT(SetUpSandbox(&sandbox), IsOk());
  ASSERT_THAT(sandbox.RunAsync(), IsTrue());
  bool ready = false;
  ASSERT_THAT(sandbox.comms()->RecvBool(&ready), IsTrue());
  sandbox.set_walltime_limit(absl::Seconds(1));
  auto result = sandbox.AwaitResult();
  EXPECT_THAT(result.final_status(), Eq(Result::TIMEOUT));
  EXPECT_THAT(result.reason_code(), Eq(0));
  EXPECT_THAT(result.GetRUsageSandboxee().has_value(), IsTrue());
}

TEST_P(Sandbox2Test, MainThreadExitSignaled) {
  const std::string path =
      GetTestSourcePath("sandbox2/testcases/main_thread_exit");
  std::vector<std::string> args = {path, "signal"};
  auto executor = std::make_unique<Executor>(path, args);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultTestPolicy(path).TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  ASSERT_THAT(SetUpSandbox(&sandbox), IsOk());
  auto result = sandbox.Run();
  EXPECT_THAT(result.final_status(), Eq(Result::SIGNALED));
  EXPECT_THAT(result.reason_code(), Eq(SIGTERM));
  EXPECT_THAT(result.GetRUsageSandboxee().has_value(), IsTrue());
}

TEST_P(Sandbox2Test, PreSandboxTerminationReportsStatus) {
  const std::string path =
      GetTestSourcePath("sandbox2/testcases/main_thread_exit");
  std::vector<std::string> args = {path, "signal"};
  auto executor = std::make_unique<Executor>(path, args);
  executor->set_enable_sandbox_before_exec(false);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultTestPolicy(path).TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  ASSERT_THAT(SetUpSandbox(&sandbox), IsOk());
  auto result = sandbox.Run();
  EXPECT_THAT(result.final_status(), Eq(Result::SETUP_ERROR));
  EXPECT_THAT(result.reason_code(), Eq(Result::FAILED_CONNECTION));
  if (GetParam()) {
    EXPECT_THAT(result.GetSetupErrorDetail(),
                Eq("process terminated with signal SIGTERM [15]"));
    EXPECT_THAT(result.ToString(),
                StartsWith("SETUP_ERROR - Code: FAILED_CONNECTION "
                           "(process terminated with signal SIGTERM [15])"));
    EXPECT_THAT(result.GetRUsageSandboxee().has_value(), IsTrue());
  } else {
    EXPECT_THAT(result.GetSetupErrorDetail(), IsEmpty());
    EXPECT_THAT(result.ToString(),
                AllOf(StartsWith("SETUP_ERROR - Code: FAILED_CONNECTION"),
                      Not(HasSubstr("("))));
    EXPECT_THAT(result.GetRUsageSandboxee().has_value(), IsFalse());
  }
}

TEST_P(Sandbox2Test, PreSandboxExitReportsStatus) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path, "1"};
  auto executor = std::make_unique<Executor>(path, args);
  executor->set_enable_sandbox_before_exec(false);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultTestPolicy(path).TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  ASSERT_THAT(SetUpSandbox(&sandbox), IsOk());
  auto result = sandbox.Run();
  EXPECT_THAT(result.final_status(), Eq(Result::SETUP_ERROR));
  EXPECT_THAT(result.reason_code(), Eq(Result::FAILED_CONNECTION));
  if (GetParam()) {
    EXPECT_THAT(result.GetSetupErrorDetail(), Eq("process exited with code 1"));
    EXPECT_THAT(result.ToString(),
                StartsWith("SETUP_ERROR - Code: FAILED_CONNECTION "
                           "(process exited with code 1)"));
    EXPECT_THAT(result.GetRUsageSandboxee().has_value(), IsTrue());
  } else {
    EXPECT_THAT(result.GetSetupErrorDetail(), IsEmpty());
    EXPECT_THAT(result.ToString(),
                AllOf(StartsWith("SETUP_ERROR - Code: FAILED_CONNECTION"),
                      Not(HasSubstr("("))));
    EXPECT_THAT(result.GetRUsageSandboxee().has_value(), IsFalse());
  }
}

INSTANTIATE_TEST_SUITE_P(Sandbox2, Sandbox2Test, ::testing::Values(false, true),
                         [](const ::testing::TestParamInfo<bool>& info) {
                           return info.param ? "UnotifyMonitor"
                                             : "PtraceMonitor";
                         });

TEST(Sandbox2Test, PtraceMonitorWithoutDeadlineManager) {
  absl::SetFlag(&FLAGS_sandbox2_monitor_ptrace_use_deadline_manager, false);
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultPermissiveTestPolicy(path).TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  auto result = sandbox.Run();
  EXPECT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_EQ(result.reason_code(), 0);
}

TEST(Sandbox2Test, PtraceMonitorWithoutDeadlineManagerRespectsTimeout) {
  absl::SetFlag(&FLAGS_sandbox2_monitor_ptrace_use_deadline_manager, false);
  const std::string path = GetTestSourcePath("sandbox2/testcases/sleep");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultPermissiveTestPolicy(path).TryBuild());
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  ASSERT_THAT(sandbox.RunAsync(), IsTrue());
  sandbox.set_walltime_limit(absl::Seconds(1));
  auto result = sandbox.AwaitResult();
  EXPECT_THAT(result.final_status(), Eq(Result::TIMEOUT));
  EXPECT_EQ(result.reason_code(), 0);
}

TEST(Sandbox2Test, NonExistingTargetFails) {
  SAPI_ASSERT_OK_AND_ASSIGN(
      std::string temp_dir,
      sapi::CreateTempDir(sapi::GetTestTempPath("s2_test")));
  std::string source = sapi::file::JoinPath(temp_dir, "source");
  PCHECK(mkdir(source.c_str(), 0755) == 0);
  std::string target = sapi::file::JoinPath(temp_dir, "target");
  PCHECK(mkdir(target.c_str(), 0755) == 0);
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy, CreateDefaultPermissiveTestPolicy(path)
                                             .AddDirectory(temp_dir)
                                             .AddDirectoryAt(target, source)
                                             .TryBuild());
  PCHECK(rmdir(target.c_str()) == 0);
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  auto result = sandbox.Run();
  EXPECT_THAT(result.final_status(), Eq(Result::SETUP_ERROR));
  EXPECT_THAT(result.reason_code(), Eq(Result::FAILED_SUBPROCESS));
}

TEST(Sandbox2Test, NonExistingSourceFails) {
  SAPI_ASSERT_OK_AND_ASSIGN(
      std::string temp_dir,
      sapi::CreateTempDir(sapi::GetTestTempPath("s2_test")));
  std::string source = sapi::file::JoinPath(temp_dir, "source");
  PCHECK(mkdir(source.c_str(), 0755) == 0);
  std::string target = sapi::file::JoinPath(temp_dir, "target");
  PCHECK(mkdir(target.c_str(), 0755) == 0);
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy, CreateDefaultPermissiveTestPolicy(path)
                                             .AddDirectory(temp_dir)
                                             .AddDirectoryAt(target, source)
                                             .TryBuild());
  PCHECK(rmdir(source.c_str()) == 0);
  Sandbox2 sandbox(std::move(executor), std::move(policy));
  auto result = sandbox.Run();
  EXPECT_THAT(result.final_status(), Eq(Result::SETUP_ERROR));
  EXPECT_THAT(result.reason_code(), Eq(Result::FAILED_SUBPROCESS));
}

TEST(Sandbox2Test, GlobalForkserverRestartsAfterTermination) {
  GlobalForkClient::EnsureStarted();
  ASSERT_THAT(GlobalForkClient::IsStarted(), IsTrue());
  pid_t pid = GlobalForkClient::GetPid();
  ASSERT_THAT(pid, Ne(-1));

  ASSERT_THAT(kill(pid, SIGKILL), Eq(0));

  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  {
    auto executor = std::make_unique<Executor>(path, args);
    SAPI_ASSERT_OK_AND_ASSIGN(
        auto policy, CreateDefaultPermissiveTestPolicy(path).TryBuild());
    Sandbox2 sandbox(std::move(executor), std::move(policy));
    auto result = sandbox.Run();
    EXPECT_THAT(result.final_status(), Eq(Result::SETUP_ERROR));
    EXPECT_THAT(result.reason_code(), Eq(Result::FAILED_SUBPROCESS));
    EXPECT_THAT(GlobalForkClient::IsStarted(), IsFalse());
  }
  {
    auto executor = std::make_unique<Executor>(path, args);
    SAPI_ASSERT_OK_AND_ASSIGN(
        auto policy, CreateDefaultPermissiveTestPolicy(path).TryBuild());
    Sandbox2 sandbox(std::move(executor), std::move(policy));
    auto result = sandbox.Run();
    EXPECT_THAT(result.final_status(), Eq(Result::OK));
    EXPECT_THAT(result.reason_code(), Eq(0));
    EXPECT_THAT(GlobalForkClient::IsStarted(), IsTrue());
  }
}

void BM_MinimalSandbox(benchmark::State& state) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  const std::unique_ptr<Policy> policy_to_copy =
      CreateDefaultPermissiveTestPolicy(path).BuildOrDie();
  for (auto s : state) {
    auto executor =
        std::make_unique<Executor>(path, std::vector<std::string>{path});
    auto policy = std::make_unique<Policy>(*policy_to_copy);
    Sandbox2 sandbox(std::move(executor), std::move(policy));
    auto result = sandbox.Run();
    CHECK_EQ(result.final_status(), Result::OK);
  }
  state.SetItemsProcessed(state.iterations());
}

// UseRealTime() is required because Sandbox2 spawns the sandboxee via the
// long-running GlobalForkServer process. Process CPU time only measures the
// parent test process and misses CPU time spent in the ForkServer and
// sandboxee processes, as well as IPC/synchronization wait time across threads.
BENCHMARK(BM_MinimalSandbox)->UseRealTime()->ThreadRange(1, 8);

}  // namespace
}  // namespace sandbox2
