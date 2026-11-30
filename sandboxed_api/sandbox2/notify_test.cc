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

#include "sandboxed_api/sandbox2/notify.h"

#include <sys/types.h>
#include <syscall.h>

#include <cerrno>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_join.h"
#include "absl/strings/string_view.h"
#include "sandboxed_api/sandbox2/allowlists/all_syscalls.h"
#include "sandboxed_api/sandbox2/allowlists/namespaces.h"
#include "sandboxed_api/sandbox2/allowlists/trace_all_syscalls.h"
#include "sandboxed_api/sandbox2/comms.h"
#include "sandboxed_api/sandbox2/executor.h"
#include "sandboxed_api/sandbox2/policy.h"
#include "sandboxed_api/sandbox2/policybuilder.h"
#include "sandboxed_api/sandbox2/result.h"
#include "sandboxed_api/sandbox2/sandbox2.h"
#include "sandboxed_api/sandbox2/syscall.h"
#include "sandboxed_api/testing.h"

namespace sandbox2 {
namespace {

using ::absl_testing::IsOk;
using ::sapi::CreateDefaultPermissiveTestPolicy;
using ::sapi::GetTestSourcePath;
using ::testing::Eq;
using ::testing::Gt;

// If syscall and its arguments don't match the expected ones, return the
// opposite of the requested values (allow/disallow) to indicate an error.
class PersonalityNotify : public Notify {
 public:
  explicit PersonalityNotify(bool allow) : allow_(allow) {}

  bool EventSyscallTrap(const Syscall& syscall) override {
    if (syscall.nr() != __NR_personality) {
      LOG(ERROR) << "kSyscall==" << syscall.nr();
      return (!allow_);
    }
    Syscall::Args expected_args = {0x1, 0x2, 0x3, 0x4, 0x5, 0x6};
    if (syscall.args() != expected_args) {
      LOG(ERROR) << "args=={" << absl::StrJoin(syscall.args(), ", ") << "}";
      return (!allow_);
    }
    return allow_;
  }

 private:
  // The intended return value from EventSyscallTrap in case all registers
  // match.
  bool allow_;
};

// Print the newly created PID, and exchange data over Comms before sandboxing.
class PidCommsNotify : public Notify {
 public:
  bool EventStarted(pid_t pid, Comms* comms) final {
    LOG(INFO) << "The newly created PID: " << pid;
    bool v;
    return comms->RecvBool(&v);
  }
};

class FinishedNotify : public Notify {
 public:
  bool IsFinished() { return finished_; }
  bool EventStarted(pid_t pid, Comms* comms) override {
    EXPECT_FALSE(finished_);
    return true;
  }
  void EventFinished(const Result& result) override { finished_ = true; }

 private:
  bool finished_ = false;
};

class NotifyTest : public ::testing::TestWithParam<bool> {
 public:
  // Allow typical syscalls and call SECCOMP_RET_TRACE for personality syscall,
  // chosen because unlikely to be called by a regular program.
  std::unique_ptr<Policy> NotifyTestcasePolicy(absl::string_view path) {
    sandbox2::PolicyBuilder builder =
        CreateDefaultPermissiveTestPolicy(path).AddPolicyOnSyscall(
            __NR_personality, {SANDBOX2_TRACE});
    if (GetParam()) {
      builder.CollectStacktracesOnSignal(false);
    }
    return builder.BuildOrDie();
  }
  std::unique_ptr<Policy> VforkTestcasePolicy(absl::string_view path) {
    sandbox2::PolicyBuilder builder =
        CreateDefaultPermissiveTestPolicy(path).AddPolicyOnSyscall(
            __NR_clone, {SANDBOX2_TRACE});
#ifdef __NR_vfork
    builder.AddPolicyOnSyscall(__NR_vfork, {SANDBOX2_TRACE});
#endif
    if (GetParam()) {
      builder.CollectStacktracesOnSignal(false);
    }
    return builder.BuildOrDie();
  }
  absl::Status SetUpSandbox(Sandbox2* sandbox) {
    return GetParam() ? sandbox->EnableUnotifyMonitor() : absl::OkStatus();
  }
};

// Test EventSyscallTrap on personality syscall and allow it.
TEST_P(NotifyTest, AllowPersonality) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/personality");
  std::vector<std::string> args = {path};
  Sandbox2 s2(std::make_unique<Executor>(path, args),
              NotifyTestcasePolicy(path),
              std::make_unique<PersonalityNotify>(/*allow=*/true));
  ASSERT_THAT(SetUpSandbox(&s2), IsOk());
  auto result = s2.Run();

  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(0));
}

// Test EventSyscallTrap on personality syscall and disallow it.
TEST_P(NotifyTest, DisallowPersonality) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/personality");
  std::vector<std::string> args = {path};
  Sandbox2 s2(std::make_unique<Executor>(path, args),
              NotifyTestcasePolicy(path),
              std::make_unique<PersonalityNotify>(/*allow=*/false));
  ASSERT_THAT(SetUpSandbox(&s2), IsOk());
  auto result = s2.Run();

  ASSERT_THAT(result.final_status(), Eq(Result::VIOLATION));
  EXPECT_THAT(result.reason_code(), Eq(Result::VIOLATION_SYSCALL));
  ASSERT_TRUE(result.GetSyscall() != nullptr);
  EXPECT_THAT(result.GetSyscall()->nr(), Eq(__NR_personality));
}

// Test EventStarted by exchanging data after started but before sandboxed.
TEST_P(NotifyTest, PrintPidAndComms) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/pidcomms");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);
  executor->set_enable_sandbox_before_exec(false);

  Sandbox2 s2(std::move(executor), NotifyTestcasePolicy(path),
              std::make_unique<PidCommsNotify>());
  ASSERT_THAT(SetUpSandbox(&s2), IsOk());
  auto result = s2.Run();

  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(33));
}

// Test EventFinished by exchanging data after started but before sandboxed.
TEST_P(NotifyTest, EventFinished) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  auto executor = std::make_unique<Executor>(path, args);

  auto notify = std::make_unique<FinishedNotify>();
  FinishedNotify* notify_ptr = notify.get();
  Sandbox2 s2(std::move(executor), NotifyTestcasePolicy(path),
              std::move(notify));
  ASSERT_THAT(SetUpSandbox(&s2), IsOk());
  EXPECT_FALSE(notify_ptr->IsFinished());
  auto result = s2.Run();
  EXPECT_TRUE(notify_ptr->IsFinished());

  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(0));
}

// Test EventSyscallTrap on personality syscall through TraceAllSyscalls
TEST_P(NotifyTest, TraceAllAllowPersonality) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/personality");
  std::vector<std::string> args = {path};
  auto policy = CreateDefaultPermissiveTestPolicy(path)
                    .DefaultAction(TraceAllSyscalls())
                    .BuildOrDie();
  Sandbox2 s2(std::make_unique<Executor>(path, args),
              NotifyTestcasePolicy(path),
              std::make_unique<PersonalityNotify>(/*allow=*/true));

  ASSERT_THAT(SetUpSandbox(&s2), IsOk());
  auto result = s2.Run();

  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(0));
}

class PersonalityNewNotify : public Notify {
 public:
  explicit PersonalityNewNotify(TraceAction trace_action)
      : trace_action_(trace_action) {}
  TraceAction EventSyscallTrace(const Syscall& syscall) override {
    if (syscall.nr() != __NR_personality) {
      return TraceAction::kAllow;
    }
    return trace_action_;
  }

  void EventSyscallReturn(const Syscall& syscall,
                          int64_t return_value) override {
    if (syscall.nr() != __NR_personality) {
      return;
    }
    syscall_return_called_ = true;
  }

  bool syscall_return_called() const { return syscall_return_called_; }

 private:
  TraceAction trace_action_;
  bool syscall_return_called_ = false;
};

TEST_P(NotifyTest, TraceActionErrno) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/personality");
  std::vector<std::string> args = {path};
  Sandbox2 s2(std::make_unique<Executor>(path, args),
              NotifyTestcasePolicy(path),
              std::make_unique<PersonalityNewNotify>(
                  Notify::TraceAction::RespondWithErrno(ENOSYS)));
  ASSERT_THAT(SetUpSandbox(&s2), IsOk());
  auto result = s2.Run();
  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(ENOSYS));
}

#if defined(__x86_64__)
TEST_P(NotifyTest, DisallowPersonalityWithUpperSyscallBits) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/personality");
  std::vector<std::string> args = {path, "set_upper_bits"};
  Sandbox2 s2(
      std::make_unique<Executor>(path, args), NotifyTestcasePolicy(path),
      std::make_unique<PersonalityNewNotify>(Notify::TraceAction::kDeny));
  ASSERT_THAT(SetUpSandbox(&s2), IsOk());
  auto result = s2.Run();

  ASSERT_THAT(result.final_status(), Eq(Result::VIOLATION));
  EXPECT_THAT(result.reason_code(), Eq(Result::VIOLATION_SYSCALL));
  ASSERT_TRUE(result.GetSyscall() != nullptr);
  EXPECT_THAT(result.GetSyscall()->nr(), Eq(__NR_personality));
}
#endif  // defined(__x86_64__)

TEST_P(NotifyTest, InspectAfterSyscall) {
  if (GetParam()) {
    GTEST_SKIP() << "Skipping InspectAfterSyscall test because continue is not "
                    "supported for unotify";
  }
  const std::string path = GetTestSourcePath("sandbox2/testcases/personality");
  std::vector<std::string> args = {path};
  auto notify = std::make_unique<PersonalityNewNotify>(
      Notify::TraceAction::kInspectAfterReturn);
  PersonalityNewNotify* notify_ptr = notify.get();
  Sandbox2 s2(std::make_unique<Executor>(path, args),
              NotifyTestcasePolicy(path), std::move(notify));
  ASSERT_THAT(SetUpSandbox(&s2), IsOk());
  auto result = s2.Run();
  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(0));
  EXPECT_TRUE(notify_ptr->syscall_return_called());
}

class DefaultEventSyscallReturnNotify : public Notify {
 public:
  TraceAction EventSyscallTrace(const Syscall& syscall) override {
    if (syscall.nr() != __NR_personality) {
      return TraceAction::kAllow;
    }
    syscall_trace_called_ = true;
    return TraceAction::kInspectAfterReturn;
  }

  bool syscall_trace_called() const { return syscall_trace_called_; }

 private:
  bool syscall_trace_called_ = false;
};

TEST_P(NotifyTest, DefaultEventSyscallReturnDoesNothing) {
  if (GetParam()) {
    GTEST_SKIP() << "Skipping DefaultEventSyscallReturnDoesNothing test "
                    "because kInspectAfterReturn is not supported for unotify";
  }
  const std::string path = GetTestSourcePath("sandbox2/testcases/personality");
  std::vector<std::string> args = {path};
  auto notify = std::make_unique<DefaultEventSyscallReturnNotify>();
  DefaultEventSyscallReturnNotify* notify_ptr = notify.get();
  Sandbox2 s2(std::make_unique<Executor>(path, args),
              NotifyTestcasePolicy(path), std::move(notify));
  ASSERT_THAT(SetUpSandbox(&s2), IsOk());

  Result result = s2.Run();

  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(0));
  EXPECT_TRUE(notify_ptr->syscall_trace_called());
}

bool IsVforkSyscall(int nr) {
#ifdef __NR_vfork
  if (nr == __NR_vfork) {
    return true;
  }
#endif
  return nr == __NR_clone;
}

class VforkNotify : public Notify {
 public:
  explicit VforkNotify(TraceAction trace_action)
      : trace_action_(trace_action) {}
  TraceAction EventSyscallTrace(const Syscall& syscall) override {
    if (!IsVforkSyscall(syscall.nr())) {
      return TraceAction::kAllow;
    }
    return trace_action_;
  }

  void EventSyscallReturn(const Syscall& syscall,
                          int64_t return_value) override {
    if (!IsVforkSyscall(syscall.nr())) {
      return;
    }
    ++syscall_return_count_;
    return_value_ = return_value;
  }

  int syscall_return_count() const { return syscall_return_count_; }
  int64_t return_value() const { return return_value_; }

 private:
  TraceAction trace_action_;
  int syscall_return_count_ = 0;
  int64_t return_value_ = -1;
};

TEST_P(NotifyTest, AllowVfork) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/vfork");
  std::vector<std::string> args = {path};
  Sandbox2 s2(std::make_unique<Executor>(path, args), VforkTestcasePolicy(path),
              std::make_unique<VforkNotify>(Notify::TraceAction::kAllow));
  ASSERT_THAT(SetUpSandbox(&s2), IsOk());
  auto result = s2.Run();

  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(0));
}

TEST_P(NotifyTest, DisallowVfork) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/vfork");
  std::vector<std::string> args = {path};
  Sandbox2 s2(std::make_unique<Executor>(path, args), VforkTestcasePolicy(path),
              std::make_unique<VforkNotify>(Notify::TraceAction::kDeny));
  ASSERT_THAT(SetUpSandbox(&s2), IsOk());
  auto result = s2.Run();

  ASSERT_THAT(result.final_status(), Eq(Result::VIOLATION));
  EXPECT_THAT(result.reason_code(), Eq(Result::VIOLATION_SYSCALL));
  ASSERT_TRUE(result.GetSyscall() != nullptr);
  EXPECT_TRUE(IsVforkSyscall(result.GetSyscall()->nr()));
}

TEST_P(NotifyTest, VforkTraceActionErrno) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/vfork");
  std::vector<std::string> args = {path};
  Sandbox2 s2(std::make_unique<Executor>(path, args), VforkTestcasePolicy(path),
              std::make_unique<VforkNotify>(
                  Notify::TraceAction::RespondWithErrno(ENOSYS)));
  ASSERT_THAT(SetUpSandbox(&s2), IsOk());
  auto result = s2.Run();

  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(ENOSYS));
}

TEST_P(NotifyTest, InspectAfterVfork) {
  if (GetParam()) {
    GTEST_SKIP() << "Skipping InspectAfterVfork test because "
                    "kInspectAfterReturn is not supported for unotify";
  }
  const std::string path = GetTestSourcePath("sandbox2/testcases/vfork");
  std::vector<std::string> args = {path};
  auto notify =
      std::make_unique<VforkNotify>(Notify::TraceAction::kInspectAfterReturn);
  VforkNotify* notify_ptr = notify.get();
  Sandbox2 s2(std::make_unique<Executor>(path, args), VforkTestcasePolicy(path),
              std::move(notify));
  ASSERT_THAT(SetUpSandbox(&s2), IsOk());
  auto result = s2.Run();

  ASSERT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(0));
  EXPECT_THAT(notify_ptr->syscall_return_count(), Eq(1));
  EXPECT_THAT(notify_ptr->return_value(), Gt(0));
}

class AbortOnStartNotify : public Notify {
 public:
  bool EventStarted(pid_t pid, Comms* comms) override { return false; }
};

TEST(NotifyTest, AbortOnStartNotifyWorks) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateDefaultPermissiveTestPolicy(path).TryBuild());
  Sandbox2 s2(std::make_unique<Executor>(path, args), std::move(policy),
              std::make_unique<AbortOnStartNotify>());
  auto result = s2.Run();
  EXPECT_THAT(result.final_status(), Eq(Result::SETUP_ERROR));
  EXPECT_THAT(result.reason_code(), Eq(Result::FAILED_NOTIFY));
}

TEST(NotifyTest, AbortOnStartNotifyWorksWithoutNamespaces) {
  const std::string path = GetTestSourcePath("sandbox2/testcases/minimal");
  std::vector<std::string> args = {path};
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            PolicyBuilder()
                                .DefaultAction(AllowAllSyscalls())
                                .DisableNamespaces(NamespacesToken())
                                .TryBuild());
  Sandbox2 s2(std::make_unique<Executor>(path, args), std::move(policy),
              std::make_unique<AbortOnStartNotify>());
  auto result = s2.Run();
  EXPECT_THAT(result.final_status(), Eq(Result::SETUP_ERROR));
  EXPECT_THAT(result.reason_code(), Eq(Result::FAILED_NOTIFY));
}

INSTANTIATE_TEST_SUITE_P(Notify, NotifyTest, ::testing::Values(false, true),
                         [](const ::testing::TestParamInfo<bool>& info) {
                           return info.param ? "UnotifyMonitor"
                                             : "PtraceMonitor";
                         });

}  // namespace
}  // namespace sandbox2
