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

#include "sandboxed_api/sandbox2/policy.h"

#include <sys/mman.h>
#include <syscall.h>

#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/log/check.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "sandboxed_api/config.h"
#include "sandboxed_api/sandbox2/allowlists/all_syscalls.h"
#include "sandboxed_api/sandbox2/allowlists/map_exec.h"
#include "sandboxed_api/sandbox2/allowlists/seccomp_speculation.h"
#include "sandboxed_api/sandbox2/allowlists/speculative_store_bypass.h"
#include "sandboxed_api/sandbox2/executor.h"
#include "sandboxed_api/sandbox2/notify.h"
#include "sandboxed_api/sandbox2/policybuilder.h"
#include "sandboxed_api/sandbox2/result.h"
#include "sandboxed_api/sandbox2/sandbox2.h"
#include "sandboxed_api/sandbox2/syscall.h"
#include "sandboxed_api/sandbox2/util/bpf_helper.h"
#include "sandboxed_api/sandbox2/util/seccomp_unotify.h"
#include "sandboxed_api/testing.h"
#include "sandboxed_api/util/path.h"

namespace sandbox2 {
class PolicyBuilderPeer {
 public:
  static PolicyBuilder& OverridableBlockSyscallWithErrno(PolicyBuilder& builder,
                                                         uint32_t num,
                                                         int error) {
    return builder.OverridableBlockSyscallWithErrno(num, error);
  }

  static PolicyBuilder& OverridableAddPolicyOnSyscalls(
      PolicyBuilder& builder, absl::Span<const uint32_t> nums,
      absl::Span<const sock_filter> policy) {
    return builder.OverridableAddPolicyOnSyscalls(nums, policy);
  }
};

namespace {

using ::absl_testing::IsOk;
using ::sapi::CreateDefaultPermissiveTestPolicy;
using ::sapi::GetTestSourcePath;
using ::testing::Eq;

std::string GetBinaryFromArgs(const std::vector<std::string>& args) {
  return !absl::StrContains(args[0], "/")
             ? GetTestSourcePath(
                   sapi::file::JoinPath("sandbox2/testcases", args[0]))
             : args[0];
}

class PolicyTest : public ::testing::TestWithParam<bool> {
 public:
  std::unique_ptr<Sandbox2> CreateTestSandbox(
      const std::vector<std::string>& args, PolicyBuilder builder,
      bool sandbox_pre_execve = true) {
    CHECK(!args.empty());
    if (GetParam()) {
      builder.CollectStacktracesOnSignal(false);
    }
    auto executor = std::make_unique<Executor>(GetBinaryFromArgs(args), args);
    executor->set_enable_sandbox_before_exec(sandbox_pre_execve);
    auto sandbox =
        std::make_unique<Sandbox2>(std::move(executor), builder.BuildOrDie());
    if (GetParam()) {
      CHECK_OK(sandbox->EnableUnotifyMonitor());
    }
    return sandbox;
  }

  std::unique_ptr<Sandbox2> CreatePermissiveTestSandbox(
      std::vector<std::string> args, bool sandbox_pre_execve = true) {
    return CreateTestSandbox(
        args, CreateDefaultPermissiveTestPolicy(GetBinaryFromArgs(args)),
        sandbox_pre_execve);
  }
};

#ifdef SAPI_X86_64

// Test that 32-bit syscalls from 64-bit are disallowed.
TEST_P(PolicyTest, AMD64Syscall32PolicyAllowed) {
  Result result = CreatePermissiveTestSandbox({"policy", "1"})->Run();

  ASSERT_THAT(result.final_status(), Eq(Result::VIOLATION));
  EXPECT_THAT(result.reason_code(), Eq(Result::VIOLATION_ARCH));
  EXPECT_THAT(result.GetSyscallArch(), Eq(sapi::cpu::kX86));
  ASSERT_TRUE(result.GetSyscall() != nullptr);
  EXPECT_THAT(result.GetSyscall()->nr(), Eq(1));  // __NR_exit in 32-bit
}

// Test that 32-bit syscalls from 64-bit for FS checks are disallowed.
TEST_P(PolicyTest, AMD64Syscall32FsAllowed) {
  Result result = CreatePermissiveTestSandbox({"policy", "2"})->Run();

  ASSERT_THAT(result.final_status(), Eq(Result::VIOLATION));

  EXPECT_THAT(result.reason_code(), Eq(Result::VIOLATION_ARCH));
  EXPECT_THAT(result.GetSyscallArch(), Eq(sapi::cpu::kX86));
  ASSERT_TRUE(result.GetSyscall() != nullptr);
  EXPECT_THAT(result.GetSyscall()->nr(), Eq(33));  // __NR_access in 32-bit
}

#endif  // SAPI_X86_64

// Test that ptrace(2) is disallowed.
TEST_P(PolicyTest, PtraceDisallowed) {
  Result result = CreatePermissiveTestSandbox({"policy", "3"})->Run();

  ASSERT_THAT(result.final_status(), Eq(Result::VIOLATION));
  EXPECT_THAT(result.reason_code(), Eq(Result::VIOLATION_SYSCALL));
  ASSERT_TRUE(result.GetSyscall() != nullptr);
  EXPECT_THAT(result.GetSyscall()->nr(), Eq(__NR_ptrace));
}

// Test that clone(2) with flag CLONE_UNTRACED is disallowed with PtraceMonitor.
TEST_P(PolicyTest, CloneUntrace) {
  Result result = CreatePermissiveTestSandbox({"policy", "4"})->Run();

  if (GetParam()) {
    ASSERT_THAT(result.final_status(), Eq(Result::OK));
    EXPECT_THAT(result.reason_code(), Eq(EXIT_FAILURE));
  } else {
    ASSERT_THAT(result.final_status(), Eq(Result::VIOLATION));
    EXPECT_THAT(result.reason_code(), Eq(Result::VIOLATION_SYSCALL));
    ASSERT_TRUE(result.GetSyscall() != nullptr);
    EXPECT_THAT(result.GetSyscall()->nr(), Eq(__NR_clone));
  }
}

// Test that bpf(2) is disallowed.
TEST_P(PolicyTest, BpfDisallowed) {
  Result result = CreatePermissiveTestSandbox({"policy", "5"})->Run();

  ASSERT_THAT(result.final_status(), Eq(Result::VIOLATION));
  EXPECT_THAT(result.reason_code(), Eq(Result::VIOLATION_SYSCALL));
  ASSERT_TRUE(result.GetSyscall() != nullptr);
  EXPECT_THAT(result.GetSyscall()->nr(), Eq(__NR_bpf));
}

// Test that ptrace/bpf can return EPERM.
TEST_P(PolicyTest, BpfPtracePermissionDenied) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/policy");
  std::unique_ptr<Sandbox2> s2 = CreateTestSandbox(
      {"policy", "7"},
      CreateDefaultPermissiveTestPolicy(path).BlockSyscallsWithErrno(
          {__NR_ptrace, __NR_bpf}, EPERM));
  Result result = s2->Run();

  // ptrace/bpf is not a violation due to explicit policy. EPERM is expected.
  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(0));
}

// Test that we can allow safe uses of bpf().
TEST_P(PolicyTest, BpfAllowSafe) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/policy");
  {
    std::unique_ptr<Sandbox2> s2 = CreateTestSandbox(
        {"policy", "9"},  // Calls TestSafeBpf()
        CreateDefaultPermissiveTestPolicy(path).AllowSafeBpf());
    Result result = s2->Run();

    ASSERT_THAT(result.final_status(), Eq(Result::OK));
    EXPECT_THAT(result.reason_code(), Eq(0));
  }
  {
    std::unique_ptr<Sandbox2> s2 = CreateTestSandbox(
        {"policy", "5"},  // Calls TestBpf()
        CreateDefaultPermissiveTestPolicy(path).AllowSafeBpf());
    Result result = s2->Run();

    ASSERT_THAT(result.final_status(), Eq(Result::VIOLATION));
    EXPECT_THAT(result.reason_code(), Eq(Result::VIOLATION_SYSCALL));
    ASSERT_TRUE(result.GetSyscall() != nullptr);
    EXPECT_THAT(result.GetSyscall()->nr(), Eq(__NR_bpf));
  }
}

// Test that bpf can return EPERM even after AllowSafeBpf() is called.
TEST_P(PolicyTest, BpfAllowSafeButBlock) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/policy");
  {
    std::unique_ptr<Sandbox2> s2 =
        CreateTestSandbox({"policy", "8"},  // Calls TestBpfBlocked()
                          CreateDefaultPermissiveTestPolicy(path)
                              .AllowSafeBpf()
                              .BlockSyscallWithErrno(__NR_bpf, EPERM));
    Result result = s2->Run();

    ASSERT_THAT(result.final_status(), Eq(Result::OK));
    EXPECT_THAT(result.reason_code(), Eq(0));
  }
  {
    std::unique_ptr<Sandbox2> s2 =
        CreateTestSandbox({"policy", "9"},  // Calls TestSafeBpf()
                          CreateDefaultPermissiveTestPolicy(path)
                              .AllowSafeBpf()
                              .BlockSyscallWithErrno(__NR_bpf, EPERM));
    Result result = s2->Run();

    ASSERT_THAT(result.final_status(), Eq(Result::OK));
    EXPECT_THAT(result.reason_code(), Eq(0));
  }
}

TEST_P(PolicyTest, IsattyAllowed) {
  SKIP_SANITIZERS;
  std::unique_ptr<Sandbox2> s2 =
      CreateTestSandbox({"policy", "6"}, PolicyBuilder()
                                             .AllowStaticStartup()
                                             .AllowExit()
                                             .AllowRead()
                                             .AllowWrite()
                                             .AllowTCGETS()
                                             .AllowLlvmCoverage());
  Result result = s2->Run();

  ASSERT_THAT(result.final_status(), Eq(Result::OK));
}

PolicyBuilder PosixTimersPolicyBuilder() {
  return PolicyBuilder()
      // Required by google infra / logging.
      .AllowDynamicStartup(sandbox2::MapExec())
      .AllowWrite()
      .AllowSyscall(__NR_getcwd)
      .AllowMmapWithoutExec()
      .AllowMlock()
      .AllowMkdir()
      .AllowGetIDs()
      .AllowExit()
      .AllowRestartableSequences(PolicyBuilder::kAllowSlowFences)
      .AllowSyscall(__NR_rt_sigtimedwait)
      // Features used by the binary.
      .AllowHandleSignals()
      .AllowGetPIDs()
      .AllowTime()
      .AllowSleep()
      .AllowAlarm()
      // Posix timers themselves.
      .AllowPosixTimers();
}

TEST_P(PolicyTest, PosixTimersWorkIfAllowed) {
  SKIP_SANITIZERS;
  for (absl::string_view kind : {"SIGEV_NONE", "SIGEV_SIGNAL",
                                 "SIGEV_THREAD_ID", "syscall(SIGEV_THREAD)"}) {
    std::unique_ptr<Sandbox2> s2 = CreateTestSandbox(
        {"posix_timers", "--sigev_notify_kind", std::string(kind)},
        PosixTimersPolicyBuilder());
    Result result = s2->Run();
    EXPECT_EQ(result.final_status(), Result::OK) << kind;
  }
}

TEST_P(PolicyTest, PosixTimersCannotCreateThreadsIfThreadsAreProhibited) {
  SKIP_SANITIZERS;
  std::unique_ptr<Sandbox2> s2 = CreateTestSandbox(
      {"posix_timers",
       // SIGEV_THREAD creates a thread as an implementation detail.
       "--sigev_notify_kind=SIGEV_THREAD"},
      PosixTimersPolicyBuilder());
  Result result = s2->Run();
  EXPECT_EQ(result.final_status(), Result::VIOLATION);
}

TEST_P(PolicyTest, PosixTimersCanCreateThreadsIfThreadsAreAllowed) {
  SKIP_SANITIZERS;
  std::unique_ptr<Sandbox2> s2 =
      CreateTestSandbox({"posix_timers", "--sigev_notify_kind=SIGEV_THREAD"},
                        PosixTimersPolicyBuilder()
                            .AllowFork()
                            // For Arm.
                            .AllowSyscall(__NR_madvise));
  Result result = s2->Run();
  EXPECT_EQ(result.final_status(), Result::OK);
}

PolicyBuilder MinimalTestcasePolicyBuilder() {
  return PolicyBuilder().AllowStaticStartup().AllowExit().AllowLlvmCoverage();
}

// Test that we can sandbox a minimal static binary returning 0.
// If this starts failing, it means something changed, maybe in the way we
// compile static binaries, and we need to update the policy just above.
TEST_P(PolicyTest, MinimalBinaryWorks) {
  SKIP_SANITIZERS;
  std::unique_ptr<Sandbox2> s2 =
      CreateTestSandbox({"minimal"}, MinimalTestcasePolicyBuilder());
  Result result = s2->Run();

  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(EXIT_SUCCESS));
}

// Test that we can sandbox a minimal non-static binary returning 0.
TEST_P(PolicyTest, MinimalSharedBinaryWorks) {
  SKIP_SANITIZERS;
  const std::string path =
      GetTestSourcePath("sandbox2/testcases/minimal_dynamic");
  std::unique_ptr<Sandbox2> s2 =
      CreateTestSandbox({path}, PolicyBuilder()
                                    .AddLibrariesForBinary(path)
                                    .AllowDynamicStartup(sandbox2::MapExec())
                                    .AllowExit()
                                    .AllowLlvmCoverage());
  Result result = s2->Run();

  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(EXIT_SUCCESS));
}

TEST_P(PolicyTest, MinimalSharedBinaryFailsWithoutLibrariesAdded) {
  SKIP_SANITIZERS;
  const std::string path =
      GetTestSourcePath("sandbox2/testcases/minimal_dynamic");
  std::unique_ptr<Sandbox2> s2 =
      CreateTestSandbox({path}, PolicyBuilder()
                                    .AllowDynamicStartup(sandbox2::MapExec())
                                    .DefaultAction(AllowAllSyscalls())
                                    .AllowLlvmCoverage());
  Result result = s2->Run();

  if (GetParam()) {
    // Unotify monitor does not detect failed execveat.
    EXPECT_THAT(result.final_status(), Eq(Result::OK));
  } else {
    EXPECT_THAT(result.final_status(), Eq(Result::SETUP_ERROR));
  }
}

// Test that the AllowSystemMalloc helper works as expected.
TEST_P(PolicyTest, SystemMallocWorks) {
  SKIP_SANITIZERS;
  const std::string path =
      GetTestSourcePath("sandbox2/testcases/malloc_system");
  std::unique_ptr<Sandbox2> s2 =
      CreateTestSandbox({path}, PolicyBuilder()
                                    .AllowStaticStartup()
                                    .AllowSystemMalloc()
                                    .AllowExit()
                                    .AllowLlvmCoverage());
  Result result = s2->Run();

  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(EXIT_SUCCESS));
}

// Test that AllowMultithreading() allows creating threads and running
// scheduling queries and yields (e.g. from contended absl::Mutex) without
// AllowTcMalloc().
TEST_P(PolicyTest, AllowMultithreadingWorks) {
  SKIP_SANITIZERS;
  std::unique_ptr<Sandbox2> s2 =
      CreateTestSandbox({"policy", "18"}, MinimalTestcasePolicyBuilder()
                                              .AllowSystemMalloc()
                                              .AllowMultithreading()
                                              .AllowWrite()
                                              .AllowSyscall(__NR_futex)
                                              .AllowSyscall(__NR_madvise));
  Result result = s2->Run();

  ASSERT_THAT(result.final_status(), Eq(Result::OK)) << result.ToString();
  EXPECT_THAT(result.reason_code(), Eq(EXIT_SUCCESS));
}

// Complicated test to see that AddPolicyOnSyscalls work as
// expected. Specifically a worrisome corner-case would be that the logic was
// almost correct, but that the jump targets were off slightly. This uses the
// AddPolicyOnSyscall multiple times in a row to make any miscalculation
// unlikely to pass this check.
TEST_P(PolicyTest, AddPolicyOnSyscallsWorks) {
  SKIP_SANITIZERS_AND_COVERAGE;
  const std::string path =
      GetTestSourcePath("sandbox2/testcases/add_policy_on_syscalls");
  std::unique_ptr<Sandbox2> s2 = CreateTestSandbox(
      {path}, PolicyBuilder()
                  .AllowStaticStartup()
                  .AllowTcMalloc()
                  .AllowExit()
                  .AddPolicyOnSyscalls(
                      {
                          __NR_getuid,
                          __NR_getgid,
                          __NR_geteuid,
                          __NR_getegid,
#ifdef __NR_getuid32
                          __NR_getuid32,
#endif
#ifdef __NR_getgid32
                          __NR_getgid32,
#endif
#ifdef __NR_geteuid32
                          __NR_geteuid32,
#endif
#ifdef __NR_getegid32
                          __NR_getegid32,
#endif
                      },
                      {ALLOW})
                  .AddPolicyOnSyscalls(
                      {
                          __NR_getresuid,
                          __NR_getresgid,
#ifdef __NR_getresuid32
                          __NR_getresuid32,
#endif
#ifdef __NR_getresgid32
                          __NR_getresgid32,
#endif
                      },
                      {ERRNO(42)})
                  .AddPolicyOnSyscalls({__NR_write}, {ERRNO(43)})
                  .AddPolicyOnSyscall(__NR_umask, {DENY}));
  Result result = s2->Run();

  ASSERT_THAT(result.final_status(), Eq(Result::VIOLATION));
  EXPECT_THAT(result.reason_code(), Eq(Result::VIOLATION_SYSCALL));
  ASSERT_TRUE(result.GetSyscall() != nullptr);
  EXPECT_THAT(result.GetSyscall()->nr(), Eq(__NR_umask));
}

// Test that util::kMagicSyscallNo is returns ENOSYS or util::kMagicSyscallErr.
TEST_P(PolicyTest, DetectSandboxSyscall) {
  const std::string path =
      GetTestSourcePath("sandbox2/testcases/sandbox_detection");
  std::unique_ptr<Sandbox2> s2 =
      CreatePermissiveTestSandbox({path}, /*sandbox_pre_execve=*/false);
  Result result = s2->Run();

  // The test binary should exit with success.
  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(0));
}

TEST_P(PolicyTest, ExecveatNotAllowedByDefault) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/execveat");

  std::unique_ptr<Sandbox2> s2 = CreateTestSandbox(
      {path, "1"},
      CreateDefaultPermissiveTestPolicy(path).BlockSyscallWithErrno(
          __NR_execveat, EPERM),
      /*sandbox_pre_execve=*/false);
  Result result = s2->Run();

  // The test binary should exit with success.
  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(0));
}

TEST_P(PolicyTest, SecondExecveatNotAllowedByDefault) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/execveat");

  std::unique_ptr<Sandbox2> s2 = CreateTestSandbox(
      {path, "2"},
      CreateDefaultPermissiveTestPolicy(path).BlockSyscallWithErrno(
          __NR_execveat, EPERM));
  Result result = s2->Run();

  // The test binary should exit with success.
  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(0));
}

TEST_P(PolicyTest, SecondExecveatWithMagicNotAllowedByDefault) {
  if (GetParam() && !util::SeccompUnotify::IsContinueSupported()) {
    GTEST_SKIP() << "SECCOMP_USER_NOTIF_FLAG_CONTINUE not supported";
  }
  const std::string path = GetTestSourcePath("sandbox2/testcases/execveat");

  std::unique_ptr<Sandbox2> s2 = CreateTestSandbox(
      {path, "3"},
      CreateDefaultPermissiveTestPolicy(path).BlockSyscallWithErrno(
          __NR_execveat, EPERM));
  Result result = s2->Run();

  ASSERT_THAT(result.final_status(), Eq(Result::VIOLATION));
  EXPECT_THAT(result.reason_code(), Eq(Result::VIOLATION_SYSCALL));
  ASSERT_TRUE(result.GetSyscall() != nullptr);
  EXPECT_THAT(result.GetSyscall()->nr(), Eq(__NR_execveat));
}

TEST_P(PolicyTest, MmapWithoutExecWorksAsExpected) {
  SKIP_SANITIZERS;

  for (bool allow_map_exec : {false, true}) {
    PolicyBuilder builder =
        MinimalTestcasePolicyBuilder().AllowMmapWithoutExec();
    if (allow_map_exec) {
      builder.Allow(MapExec());
    }
    std::unique_ptr<Sandbox2> s2 = CreateTestSandbox({"mmap", "1"}, builder);
    Result result = s2->Run();

    ASSERT_THAT(result.final_status(), Eq(Result::VIOLATION));
    EXPECT_THAT(result.reason_code(), Eq(Result::VIOLATION_SYSCALL));
    ASSERT_TRUE(result.GetSyscall() != nullptr);
    EXPECT_THAT(result.GetSyscall()->nr(), Eq(__NR_mmap));
    EXPECT_THAT(result.GetSyscall()->args()[2],
                Eq(uint64_t{PROT_READ | PROT_WRITE | PROT_EXEC}));
  }
}

TEST_P(PolicyTest, MmapWithExecAllowed) {
  SKIP_SANITIZERS;

  std::unique_ptr<Sandbox2> s2 = CreateTestSandbox(
      {"mmap", "1"}, MinimalTestcasePolicyBuilder().AllowMmap(MapExec()));
  Result result = s2->Run();

  // The test binary should exit with success.
  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(EXIT_SUCCESS));
}

TEST_P(PolicyTest, MprotectWithoutExecWorksAsExpected) {
  SKIP_SANITIZERS;

  for (bool allow_map_exec : {false, true}) {
    PolicyBuilder builder = MinimalTestcasePolicyBuilder()
                                .AllowMmapWithoutExec()
                                .AllowMprotectWithoutExec();
    if (allow_map_exec) {
      builder.Allow(MapExec());
    }
    std::unique_ptr<Sandbox2> s2 = CreateTestSandbox({"mmap", "2"}, builder);
    Result result = s2->Run();

    ASSERT_THAT(result.final_status(), Eq(Result::VIOLATION));
    EXPECT_THAT(result.reason_code(), Eq(Result::VIOLATION_SYSCALL));
    ASSERT_TRUE(result.GetSyscall() != nullptr);
    EXPECT_THAT(result.GetSyscall()->nr(), Eq(__NR_mprotect));
    EXPECT_THAT(result.GetSyscall()->args()[2],
                Eq(uint64_t{PROT_READ | PROT_WRITE | PROT_EXEC}));
  }
}

TEST_P(PolicyTest, MprotectWithExecAllowed) {
  SKIP_SANITIZERS;

  std::unique_ptr<Sandbox2> s2 = CreateTestSandbox(
      {"mmap", "2"},
      MinimalTestcasePolicyBuilder().AllowMmapWithoutExec().AllowMprotect(
          MapExec()));
  Result result = s2->Run();

  // The test binary should exit with success.
  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(EXIT_SUCCESS));
}

TEST_P(PolicyTest, PkeyMprotectWithoutExecWorksAsExpected) {
  SKIP_SANITIZERS;

  for (bool allow_map_exec : {false, true}) {
    PolicyBuilder builder = MinimalTestcasePolicyBuilder()
                                .AllowMmapWithoutExec()
                                .AllowPkeyMprotectWithoutExec();
    if (allow_map_exec) {
      builder.Allow(MapExec());
    }
    std::unique_ptr<Sandbox2> s2 = CreateTestSandbox({"mmap", "3"}, builder);
    Result result = s2->Run();

    ASSERT_THAT(result.final_status(), Eq(Result::VIOLATION));
    EXPECT_THAT(result.reason_code(), Eq(Result::VIOLATION_SYSCALL));
    ASSERT_TRUE(result.GetSyscall() != nullptr);
    EXPECT_THAT(result.GetSyscall()->nr(), Eq(__NR_pkey_mprotect));
    EXPECT_THAT(result.GetSyscall()->args()[2],
                Eq(uint64_t{PROT_READ | PROT_WRITE | PROT_EXEC}));
  }
}

TEST_P(PolicyTest, PkeyMprotectWithExecAllowed) {
  SKIP_SANITIZERS;

  std::unique_ptr<Sandbox2> s2 = CreateTestSandbox(
      {"mmap", "3"},
      MinimalTestcasePolicyBuilder().AllowMmapWithoutExec().AllowPkeyMprotect(
          MapExec()));
  Result result = s2->Run();

  // The test binary should exit with success.
  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(EXIT_SUCCESS));
}

#ifdef SAPI_X86_64
TEST_P(PolicyTest, SpeculationAllowed) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/policy");
  std::unique_ptr<Sandbox2> s2 = CreateTestSandbox(
      {"policy", "11"},  // Calls TestSpeculationAllowed()
      CreateDefaultPermissiveTestPolicy(path).Allow(SeccompSpeculation()));
  Result result = s2->Run();

  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(0));
}

TEST_P(PolicyTest, SpeculationBlockedByDefault) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/policy");
  std::unique_ptr<Sandbox2> s2 =
      CreateTestSandbox({"policy", "12"},  // Calls TestSpeculationBlocked()
                        CreateDefaultPermissiveTestPolicy(path));
  Result result = s2->Run();

  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(0));
}

TEST_P(PolicyTest, SpeculativeStoreBypassAllowed) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/policy");
  std::unique_ptr<Sandbox2> s2 = CreateTestSandbox(
      {"policy", "15"},  // Calls TestSpeculativeStoreBypassAllowed()
      CreateDefaultPermissiveTestPolicy(path).Allow(SpeculativeStoreBypass()));
  Result result = s2->Run();

  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(0));
}
#endif  // SAPI_X86_64

PolicyBuilder PolicyTestcasePolicyBuilder() {
  return MinimalTestcasePolicyBuilder().AllowWrite();
}

// Test that clone3(2) fails with ENOSYS, so that glibc can fall back to
// clone(2). The default policy must contain this rule also when the build
// headers do not define __NR_clone3.
TEST_P(PolicyTest, Clone3FailsWithEnosys) {
  SKIP_SANITIZERS;
  std::unique_ptr<Sandbox2> s2 = CreateTestSandbox(
      // Calls TestSyscall(435 /* clone3 */, 0, ENOSYS).
      {"policy", "13", "435", "0", absl::StrCat(ENOSYS)},
      PolicyTestcasePolicyBuilder());
  Result result = s2->Run();

  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(0));
}

TEST_P(PolicyTest, OverridableBlockSyscallWithErrnoWorks) {
  SKIP_SANITIZERS;
  PolicyBuilder policy_builder = PolicyTestcasePolicyBuilder();
  PolicyBuilderPeer::OverridableBlockSyscallWithErrno(policy_builder, 1337, 2);
  policy_builder.AddPolicyOnSyscall(1337, {
                                              ARG_32(0),
                                              JEQ32(1, ERRNO(1)),
                                          });
  std::unique_ptr<Sandbox2> s2 =
      CreateTestSandbox({"policy", "13", "1337", "1", "1"}, policy_builder);
  Result result = s2->Run();

  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(0));
  s2 = CreateTestSandbox({"policy", "13", "1337", "2", "2"}, policy_builder);
  result = s2->Run();

  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(0));
}

TEST_P(PolicyTest, InvalidSeccomp) {
  SKIP_SANITIZERS;
  PolicyBuilder policy_builder = PolicyTestcasePolicyBuilder();
  policy_builder.AddPolicyOnSyscall(1337,
                                    {
                                        // Invalid load - memory uninitialized.
                                        BPF_STMT(BPF_LD | BPF_MEM, 0),
                                        ERRNO(2),
                                    });
  std::unique_ptr<Sandbox2> s2 =
      CreateTestSandbox({"policy", "13", "1337", "1", "2"}, policy_builder);
  Result result = s2->Run();

  ASSERT_THAT(result.final_status(),
              Eq(GetParam() ? Result::SETUP_ERROR : Result::SIGNALED));
  EXPECT_THAT(result.reason_code(),
              Eq(GetParam() ? Result::FAILED_NOTIFY : SIGABRT));
}

TEST_P(PolicyTest, OverridablePolicyOnSyscallsWorks) {
  SKIP_SANITIZERS;
  PolicyBuilder policy_builder = PolicyTestcasePolicyBuilder();
  PolicyBuilderPeer::OverridableAddPolicyOnSyscalls(policy_builder, {1337},
                                                    {
                                                        ARG_32(0),
                                                        JEQ32(1, ERRNO(1)),
                                                        JEQ32(2, ERRNO(3)),
                                                    });
  policy_builder.AddPolicyOnSyscall(1337, {
                                              ARG_32(0),
                                              JEQ32(2, ERRNO(2)),
                                          });
  std::unique_ptr<Sandbox2> s2 =
      CreateTestSandbox({"policy", "13", "1337", "1", "1"}, policy_builder);
  Result result = s2->Run();

  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(0));

  s2 = CreateTestSandbox({"policy", "13", "1337", "2", "2"}, policy_builder);
  result = s2->Run();

  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(0));
}

TEST_P(PolicyTest, InstallSharedMemoryWithWrongPolicy) {
  SKIP_SANITIZERS;
  // The policy doesn't allow installing shared memory, so the sandboxee won't
  // be able to map the shared memory region.
  sandbox2::PolicyBuilder builder;
  builder.AllowStaticStartup();
  builder.AllowMmapWithoutExec();
  builder.AllowTcMalloc();
  builder.AllowExit();
  auto s2 = CreateTestSandbox({"shared_memory", "2"}, builder);
  ASSERT_THAT(s2->CreateSharedMemoryMapping({.size = 100ULL << 20}), IsOk());
  auto result = s2->Run();

  ASSERT_EQ(result.final_status(), sandbox2::Result::VIOLATION);
  EXPECT_EQ(result.reason_code(), sandbox2::Result::VIOLATION_SYSCALL);
  ASSERT_TRUE(result.GetSyscall() != nullptr);
  EXPECT_THAT(result.GetSyscall()->nr(), Eq(__NR_fstat));
}

TEST_P(PolicyTest, InstallSharedMemoryWithMinimalPolicy) {
  SKIP_SANITIZERS;
  // The policy allows installing shared memory, so the sandboxee will be able
  // to map the shared memory region, even though we enabled sandbox before
  // execve.
  sandbox2::PolicyBuilder builder;
  builder.AllowStaticStartup()
      .AllowSharedMemory()
      .AllowTcMalloc()
      .AllowExit()
      .AllowLlvmCoverage();
  auto s2 = CreateTestSandbox({"shared_memory", "2"}, builder);
  SAPI_ASSERT_OK_AND_ASSIGN(
      auto res, s2->CreateSharedMemoryMapping({.size = 100ULL << 20}));
  res->data()[0] = 'Z';
  auto result = s2->Run();

  ASSERT_EQ(result.final_status(), sandbox2::Result::OK);
  EXPECT_EQ(result.reason_code(), 0);
  EXPECT_EQ(res->data()[0], 'A');
}

class AllowAllTraceNotify : public Notify {
 public:
  TraceAction EventSyscallTrace(const Syscall& syscall) override {
    trace_called_ = true;
    return TraceAction::kAllow;
  }

  bool trace_called() const { return trace_called_; }

 private:
  bool trace_called_ = false;
};

#ifdef SAPI_X86_64
TEST_P(PolicyTest, StackedSeccompTraceStillReportsArchViolation) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/policy");
  std::vector<std::string> args = {path, "16"};
  PolicyBuilder builder = CreateDefaultPermissiveTestPolicy(path);
  if (GetParam()) {
    builder.CollectStacktracesOnSignal(false);
  }
  auto notify = std::make_unique<AllowAllTraceNotify>();
  AllowAllTraceNotify* notify_ptr = notify.get();
  Sandbox2 s2(std::make_unique<Executor>(path, args), builder.BuildOrDie(),
              std::move(notify));
  if (GetParam()) {
    ASSERT_THAT(s2.EnableUnotifyMonitor(), IsOk());
  }

  Result result = s2.Run();

  EXPECT_FALSE(notify_ptr->trace_called());
  ASSERT_THAT(result.final_status(), Eq(Result::VIOLATION));
  EXPECT_THAT(result.reason_code(), Eq(Result::VIOLATION_ARCH));
  EXPECT_THAT(result.GetSyscallArch(), Eq(sapi::cpu::kX86));
  ASSERT_TRUE(result.GetSyscall() != nullptr);
  EXPECT_THAT(result.GetSyscall()->nr(), Eq(1));
}
#endif  // SAPI_X86_64

TEST_P(PolicyTest, StackedSeccompTraceOutOfRangeDataStillViolates) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/policy");
  std::vector<std::string> args = {path, "17"};
  PolicyBuilder builder =
      CreateDefaultPermissiveTestPolicy(path).AddPolicyOnSyscall(
          __NR_personality, {SANDBOX2_TRACE});
  if (GetParam()) {
    builder.CollectStacktracesOnSignal(false);
  }
  auto executor = std::make_unique<Executor>(path, args);
  executor->limits()->set_walltime_limit(absl::Seconds(10));
  Sandbox2 s2(std::move(executor), builder.BuildOrDie());
  if (GetParam()) {
    ASSERT_THAT(s2.EnableUnotifyMonitor(), IsOk());
  }

  Result result = s2.Run();

  ASSERT_THAT(result.final_status(), Eq(Result::VIOLATION));
  EXPECT_THAT(result.reason_code(), Eq(Result::VIOLATION_SYSCALL));
  ASSERT_TRUE(result.GetSyscall() != nullptr);
  EXPECT_THAT(result.GetSyscall()->nr(), Eq(__NR_personality));
}

INSTANTIATE_TEST_SUITE_P(Sandbox2, PolicyTest, ::testing::Values(false, true),
                         [](const ::testing::TestParamInfo<bool>& info) {
                           return info.param ? "UnotifyMonitor"
                                             : "PtraceMonitor";
                         });

}  // namespace
}  // namespace sandbox2
