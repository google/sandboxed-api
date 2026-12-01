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

#include "sandboxed_api/lwbox/runtime/sandbox_config.h"

#include <sys/resource.h>

#include <cstddef>
#include <limits>
#include <memory>
#include <string>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/flags/commandlineflag.h"
#include "absl/flags/flag.h"
#include "absl/flags/reflection.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/time/time.h"
#include "sandboxed_api/embed_toc.h"
#include "sandboxed_api/sandbox.h"
#include "sandboxed_api/sandbox2/policy.h"
#include "sandboxed_api/sandbox2/policybuilder.h"
#include "sandboxed_api/sandbox_config.h"

namespace sapi::lwbox {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;

class FakeSandbox : public ::sapi::SandboxBase {
 public:
  explicit FakeSandbox(absl::Status init_status)
      : ::sapi::SandboxBase("fake_sandbox"), init_status_(init_status) {}

  absl::Status Init() override {
    active_ = init_status_.ok();
    return init_status_;
  }
  bool is_active() const override { return active_; }
  void Terminate(bool /*attempt_graceful_exit*/) override { active_ = false; }
  // `rpcchannel.h` isn't visible to this package; `sandbox.h` declares
  // `RPCChannel`.
  // NOLINTNEXTLINE(misc-include-cleaner)
  ::sapi::RPCChannel* rpc_channel() const override { return nullptr; }
  absl::Status AwaitExitStatus() override { return absl::OkStatus(); }
  absl::Status SetWallTimeLimit(absl::Duration /*limit*/) const override {
    return absl::UnimplementedError("fake");
  }
  absl::StatusOr<int> GetPid() const override { return 42; }

 private:
  absl::Status init_status_;
  bool active_ = false;
};

TEST(MergedSandboxTest, InitializesAndForwardsToSandbox) {
  MergedSandbox sandbox(std::make_unique<FakeSandbox>(absl::OkStatus()));
  EXPECT_EQ(sandbox.name(), "fake_sandbox");
  EXPECT_TRUE(sandbox.is_active());
  EXPECT_THAT(sandbox.GetPid(), IsOkAndHolds(42));
  EXPECT_THAT(sandbox.SetWallTimeLimit(absl::Seconds(1)),
              StatusIs(absl::StatusCode::kUnimplemented));
  sandbox.Terminate();
  EXPECT_FALSE(sandbox.is_active());
}

TEST(MergedSandboxDeathTest, DiesIfSandboxFailsToInitialize) {
  EXPECT_DEATH(
      {
        MergedSandbox sandbox(std::make_unique<FakeSandbox>(
            absl::InternalError("no sandbox for you")));
      },
      "no sandbox for you");
}

TEST(SandboxConfigTest, DefaultPolicyBuilderBuildsValidPolicy) {
  sandbox2::PolicyBuilder builder = DefaultPolicyBuilder();
  absl::StatusOr<std::unique_ptr<sandbox2::Policy>> policy = builder.TryBuild();
  EXPECT_THAT(policy, IsOk());
}

// Number of calls of each of the two hooks that this test registers.
int policy_hook_calls[2] = {};

[[maybe_unused]] const bool kPolicyHooksRegistered =
    RegisterPolicyBuilderHook(
        [](sandbox2::PolicyBuilder*) { ++policy_hook_calls[0]; }) &&
    RegisterPolicyBuilderHook(
        [](sandbox2::PolicyBuilder*) { ++policy_hook_calls[1]; });

TEST(SandboxConfigTest, DefaultPolicyBuilderCallsEveryRegisteredHook) {
  const int calls_before[2] = {policy_hook_calls[0], policy_hook_calls[1]};
  EXPECT_THAT(DefaultPolicyBuilder().TryBuild(), IsOk());
  EXPECT_EQ(policy_hook_calls[0], calls_before[0] + 1);
  EXPECT_EQ(policy_hook_calls[1], calls_before[1] + 1);
}

TEST(SandboxConfigDeathTest, RegisterPolicyBuilderHookAfterPolicyBuildDies) {
  EXPECT_THAT(DefaultPolicyBuilder().TryBuild(), IsOk());
  EXPECT_DEATH(RegisterPolicyBuilderHook([](sandbox2::PolicyBuilder*) {}),
               "called after DefaultPolicyBuilder");
}

// Builds the merged sandbox config with the current flags.
::sapi::SandboxConfig CreateMergedSandboxConfigForTest() {
  static constexpr ::sapi::EmbedToc kDummyToc = {
      .name = "merged_sandbox_bin",
      .data = "elf",
  };
  return CreateMergedSandboxConfig(DefaultPolicyBuilder().BuildOrDie(),
                                   &kDummyToc);
}

TEST(SandboxConfigTest, CreateMergedSandboxConfigPopulatesExpectedDefaults) {
  ::sapi::SandboxConfig config = CreateMergedSandboxConfigForTest();

  EXPECT_EQ(config.name, "SapiMergedSandbox");
  EXPECT_TRUE(config.environment_variables.has_value());
  EXPECT_TRUE(config.command_line_flags.has_value());
  EXPECT_NE(config.sandbox2.policy, nullptr);
  EXPECT_TRUE(config.sandbox2.fork_client_context.has_value());
  ASSERT_TRUE(config.sandbox2.shared_memory_config.has_value());
  EXPECT_EQ(config.sandbox2.shared_memory_config->size, 128ULL << 20);
  EXPECT_TRUE(config.sandbox2.shared_memory_config->enable_huge_pages);
  EXPECT_TRUE(config.sandbox2.enable_shared_memory_comms);
  EXPECT_TRUE(config.sandbox2.enable_multithreading);
  ASSERT_TRUE(config.sandbox2.limits.has_value());
  EXPECT_EQ(config.sandbox2.limits->rlimit_as().rlim_cur, RLIM64_INFINITY);
  EXPECT_EQ(config.sandbox2.limits->rlimit_cpu().rlim_cur, RLIM64_INFINITY);
  EXPECT_EQ(config.sandbox2.limits->rlimit_fsize().rlim_cur, RLIM64_INFINITY);
  EXPECT_EQ(config.sandbox2.limits->rlimit_nofile().rlim_cur, RLIM64_INFINITY);
  EXPECT_EQ(config.sandbox2.limits->rlimit_core().rlim_cur, 0);
  EXPECT_EQ(config.sandbox2.limits->rlimit_core().rlim_max, 0);
  EXPECT_EQ(config.sandbox2.limits->wall_time_limit(), absl::ZeroDuration());
}

TEST(SandboxConfigTest, CreateMergedSandboxConfigUsesSharedMemorySizeFlag) {
  absl::FlagSaver flag_saver;
  absl::SetFlag(&FLAGS_lwbox_shared_memory_mb, 16);
  ::sapi::SandboxConfig config = CreateMergedSandboxConfigForTest();
  ASSERT_TRUE(config.sandbox2.shared_memory_config.has_value());
  EXPECT_EQ(config.sandbox2.shared_memory_config->size, 16ULL << 20);
  EXPECT_TRUE(config.sandbox2.shared_memory_config->enable_huge_pages);

  // Sizes of 4 GiB and more don't overflow.
  absl::SetFlag(&FLAGS_lwbox_shared_memory_mb, 65535);
  config = CreateMergedSandboxConfigForTest();
  ASSERT_TRUE(config.sandbox2.shared_memory_config.has_value());
  EXPECT_EQ(config.sandbox2.shared_memory_config->size, 65535ULL << 20);
}

TEST(SandboxConfigTest, SharedMemorySizeFlagRejectsOutOfRangeValues) {
  absl::FlagSaver flag_saver;
  absl::CommandLineFlag* flag =
      absl::FindCommandLineFlag("lwbox_shared_memory_mb");
  ASSERT_NE(flag, nullptr);
  std::string error;
  EXPECT_FALSE(flag->ParseFrom("65536", &error));
  EXPECT_FALSE(flag->ParseFrom("-1", &error));
  EXPECT_TRUE(flag->ParseFrom("65535", &error)) << error;
}

TEST(SandboxConfigTest, CreateMergedSandboxConfigWithoutSharedMemory) {
  absl::FlagSaver flag_saver;
  absl::SetFlag(&FLAGS_lwbox_shared_memory_mb, 0);
  ::sapi::SandboxConfig config = CreateMergedSandboxConfigForTest();
  EXPECT_FALSE(config.sandbox2.shared_memory_config.has_value());
  // Shared memory comms do not depend on the shared memory region.
  EXPECT_TRUE(config.sandbox2.enable_shared_memory_comms);
}

TEST(SandboxConfigTest, CheckedMultiplyAndCheck) {
  MergedSandbox::Check(absl::OkStatus());
  EXPECT_DEATH(MergedSandbox::Check(absl::InternalError("boom")),
               "SAPI merged sandbox failed");

  EXPECT_EQ(MergedSandbox::CheckedMultiply(6, 7), 42u);
  EXPECT_EQ(
      MergedSandbox::CheckedMultiply(0, std::numeric_limits<size_t>::max()),
      0u);
  EXPECT_DEATH(
      MergedSandbox::CheckedMultiply(std::numeric_limits<size_t>::max(), 2),
      "");
}

}  // namespace
}  // namespace sapi::lwbox
