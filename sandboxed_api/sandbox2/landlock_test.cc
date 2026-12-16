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

#include "sandboxed_api/sandbox2/landlock.h"

#include <arpa/inet.h>
#include <asm-generic/unistd.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/cleanup/cleanup.h"
#include "absl/log/check.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "sandboxed_api/sandbox2/allowlists/enable_landlock.h"
#include "sandboxed_api/sandbox2/allowlists/unrestricted_networking.h"
#include "sandboxed_api/sandbox2/allowlists/write_executable.h"
#include "sandboxed_api/sandbox2/comms.h"
#include "sandboxed_api/sandbox2/executor.h"
#include "sandboxed_api/sandbox2/fork_client.h"
#include "sandboxed_api/sandbox2/global_forkclient.h"
#include "sandboxed_api/sandbox2/policy.h"
#include "sandboxed_api/sandbox2/policybuilder.h"
#include "sandboxed_api/sandbox2/result.h"
#include "sandboxed_api/sandbox2/sandbox2.h"
#include "sandboxed_api/sandbox2/util.h"
#include "sandboxed_api/testing.h"
#include "sandboxed_api/util/file_helpers.h"
#include "sandboxed_api/util/fileops.h"
#include "sandboxed_api/util/path.h"
#include "sandboxed_api/util/temp_file.h"

namespace sandbox2 {

class PolicyBuilderPeer {
 public:
  explicit PolicyBuilderPeer(PolicyBuilder* builder) : builder_(builder) {}

  void SetLandlockAbiVersion(int abi_version) {
    builder_->landlock_abi_version_for_testing_ = abi_version;
  }

 private:
  PolicyBuilder* builder_;
};

namespace {

using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;
using ::sapi::CreateDefaultPermissiveTestPolicy;
using ::sapi::GetTestSourcePath;
using ::sapi::GetTestTempPath;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::IsEmpty;
using ::testing::NotNull;
using ::testing::SizeIs;

std::string GetTestcaseBinPath(absl::string_view bin_name) {
  return GetTestSourcePath(absl::StrCat("sandbox2/testcases/", bin_name));
}

PolicyBuilder CreateLandlockPermissiveTestPolicy(absl::string_view bin_path,
                                                 bool add_binary = true) {
  PolicyBuilder builder =
      CreateDefaultPermissiveTestPolicy(bin_path).EnableLandlock(
          sandbox2::EnableLandlock());
  if (add_binary) {
    builder.AddFile(bin_path);
  }
  if (GetLandlockAbiVersion() < 9) {
    builder.AddNetworkProxyHandlerPolicy(/*filter_unix_sockets=*/true);
  }
  return builder;
}

PolicyBuilder CreateLandlockTestPolicy(absl::string_view bin_path) {
  return CreateLandlockPermissiveTestPolicy(bin_path);
}

std::vector<std::string> RunSandboxeeWithArgsAndPolicy(
    const std::string& bin_path, std::initializer_list<std::string> args,
    std::unique_ptr<Policy> policy = nullptr) {
  if (!policy) {
    policy = CreateLandlockPermissiveTestPolicy(bin_path).BuildOrDie();
  }
  Sandbox2 sandbox(std::make_unique<Executor>(bin_path, args),
                   std::move(policy));

  CHECK(sandbox.RunAsync());
  Comms* comms = sandbox.comms();
  uint64_t num;

  std::vector<std::string> entries;
  if (comms->RecvUint64(&num)) {
    entries.reserve(num);
    for (int i = 0; i < num; ++i) {
      std::string entry;
      CHECK(comms->RecvString(&entry));
      entries.push_back(std::move(entry));
    }
  }
  Result result = sandbox.AwaitResult();
  EXPECT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(0));
  return entries;
}

class LandlockTest : public ::testing::Test {
 protected:
  void SetUp() override {
    if (!IsLandlockSupported()) {
      GTEST_SKIP() << "Landlock not supported on this kernel";
    }
    GlobalForkClient::Shutdown();
  }
};

TEST_F(LandlockTest, LandlockWithNetworkNamespace) {
  const std::string path = GetTestcaseBinPath("namespace");

  // On ABI < 10, CLONE_NEWNET is used so only loopback 'lo' interface exists.
  // On ABI >= 10, the ForkServer's shared network namespace is used and
  // AF_NETLINK is blocked by the seccomp preamble so getifaddrs() fails with
  // EACCES.
  SAPI_ASSERT_OK_AND_ASSIGN(
      auto policy_isolated,
      CreateLandlockPermissiveTestPolicy(path).TryBuild());
  if (GetLandlockAbiVersion() >= 10) {
    Sandbox2 sandbox(
        std::make_unique<Executor>(path, std::vector<std::string>{path, "5"}),
        std::move(policy_isolated));
    ASSERT_TRUE(sandbox.RunAsync());
    Result result = sandbox.AwaitResult();
    EXPECT_THAT(result.final_status(), Eq(Result::OK));
    EXPECT_THAT(result.reason_code(), Eq(255));
  } else {
    std::vector<std::string> result_isolated = RunSandboxeeWithArgsAndPolicy(
        path, {path, "5"}, std::move(policy_isolated));
    EXPECT_THAT(result_isolated, ElementsAre("lo"));
  }

  // With UnrestrictedNetworking(), host interfaces are accessible.
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy_host,
                            CreateLandlockPermissiveTestPolicy(path)
                                .Allow(UnrestrictedNetworking())
                                .TryBuild());
  std::vector<std::string> result_host =
      RunSandboxeeWithArgsAndPolicy(path, {path, "5"}, std::move(policy_host));
  EXPECT_THAT(result_host, Contains("lo"));
  EXPECT_THAT(result_host, SizeIs(testing::Gt(1)));
}

TEST_F(LandlockTest, LandlockProcessIsolation) {
  const std::string path = GetTestcaseBinPath("namespace");

  SAPI_ASSERT_OK_AND_ASSIGN(auto policy1,
                            CreateLandlockPermissiveTestPolicy(path)
                                .AddFile(path)
                                .AddDirectory("/proc", true)
                                .TryBuild());

  SAPI_ASSERT_OK_AND_ASSIGN(auto policy2,
                            CreateLandlockPermissiveTestPolicy(path)
                                .AddFile(path)
                                .AddDirectory("/proc", true)
                                .TryBuild());

  Sandbox2 sandbox1(
      std::make_unique<Executor>(path, std::vector<std::string>{path, "11"}),
      std::move(policy1));
  Sandbox2 sandbox2(
      std::make_unique<Executor>(path, std::vector<std::string>{path, "11"}),
      std::move(policy2));

  CHECK(sandbox1.RunAsync());
  CHECK(sandbox2.RunAsync());

  auto get_result = [](Sandbox2* sandbox) {
    Comms* comms = sandbox->comms();
    uint64_t num;
    std::vector<std::string> entries;
    if (comms->RecvUint64(&num)) {
      entries.reserve(num);
      for (int i = 0; i < num; ++i) {
        std::string entry;
        CHECK(comms->RecvString(&entry));
        entries.push_back(std::move(entry));
      }
    }
    return entries;
  };

  std::vector<std::string> res1 = get_result(&sandbox1);
  std::vector<std::string> res2 = get_result(&sandbox2);

  // Unblock the sandboxees so they can exit.
  uint32_t ack = 1;
  sandbox1.comms()->SendUint32(ack);
  sandbox2.comms()->SendUint32(ack);

  EXPECT_THAT(sandbox1.AwaitResult().final_status(), Eq(Result::OK));
  EXPECT_THAT(sandbox2.AwaitResult().final_status(), Eq(Result::OK));

  EXPECT_THAT(res1, ElementsAre("2"));
  EXPECT_THAT(res2, ElementsAre("3"));
  EXPECT_NE(res1, res2);
}

TEST_F(LandlockTest, CustomForkserverWorks) {
  const std::string path = GetTestcaseBinPath("custom_fork");

  // Test 1: Opening an allowlisted file (the binary itself) succeeds.
  auto fork_executor_ok =
      std::make_unique<Executor>(path, std::vector<std::string>{path, path});
  std::unique_ptr<ForkClient> fork_client_ok =
      fork_executor_ok->StartForkServer();
  ASSERT_THAT(fork_client_ok.get(), NotNull());

  SAPI_ASSERT_OK_AND_ASSIGN(
      auto policy_ok,
      CreateLandlockPermissiveTestPolicy(path).AddFile(path).TryBuild());
  Sandbox2 sandbox_ok(std::make_unique<Executor>(fork_client_ok.get()),
                      std::move(policy_ok));
  ASSERT_TRUE(sandbox_ok.RunAsync());
  Result result_ok = sandbox_ok.AwaitResult();
  EXPECT_THAT(result_ok.final_status(), Eq(Result::OK));
  EXPECT_THAT(result_ok.reason_code(), Eq(0));

  // Test 2: Opening an unlisted file (/etc/passwd) is blocked by Landlock.
  auto fork_executor_blocked = std::make_unique<Executor>(
      path, std::vector<std::string>{path, "/etc/passwd"});
  std::unique_ptr<ForkClient> fork_client_blocked =
      fork_executor_blocked->StartForkServer();
  ASSERT_THAT(fork_client_blocked.get(), NotNull());

  SAPI_ASSERT_OK_AND_ASSIGN(
      auto policy_blocked,
      CreateLandlockPermissiveTestPolicy(path).AddFile(path).TryBuild());
  Sandbox2 sandbox_blocked(
      std::make_unique<Executor>(fork_client_blocked.get()),
      std::move(policy_blocked));
  ASSERT_TRUE(sandbox_blocked.RunAsync());
  Result result_blocked = sandbox_blocked.AwaitResult();
  EXPECT_THAT(result_blocked.final_status(), Eq(Result::OK));
  EXPECT_THAT(result_blocked.reason_code(), Eq(1));
}

TEST_F(LandlockTest, CustomForkserverPthreadsWork) {
  const std::string path = GetTestcaseBinPath("pthreads");
  auto fork_executor =
      std::make_unique<Executor>(path, std::vector<std::string>{path});
  std::unique_ptr<ForkClient> fork_client = fork_executor->StartForkServer();
  ASSERT_THAT(fork_client.get(), NotNull());

  SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                            CreateLandlockTestPolicy(path).TryBuild());
  Sandbox2 sandbox(std::make_unique<Executor>(fork_client.get()),
                   std::move(policy));
  ASSERT_TRUE(sandbox.RunAsync());
  const pid_t worker_pid = sandbox.pid();
  ASSERT_GT(worker_pid, 0);
  Result result = sandbox.AwaitResult();
  EXPECT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(0));

  // Verify the worker is reaped without leaving a zombie while the custom
  // fork server stays alive (covers cross-PID-namespace reparenting via
  // PR_SET_CHILD_SUBREAPER + SA_NOCLDWAIT after regular fork()).
  const std::string proc_cmdline =
      absl::StrCat("/proc/", worker_pid, "/cmdline");
  bool reaped = false;
  for (int attempt = 0; attempt < 100; ++attempt) {
    if (access(proc_cmdline.c_str(), F_OK) == -1) {
      reaped = true;
      break;
    }
    absl::SleepFor(absl::Milliseconds(10));
  }
  EXPECT_TRUE(reaped) << "Worker PID " << worker_pid
                      << " was not reaped while custom fork server is alive";
}

TEST_F(LandlockTest, LandlockSignalScoping_BlocksSignalingForkserver) {
  const std::string path = GetTestcaseBinPath("namespace");

  // 1. In Landlock mode, attempting to signal PID 1 (forkserver outside domain)
  // fails with EPERM due to LANDLOCK_SCOPE_SIGNAL!
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy_landlock_1,
                            CreateLandlockTestPolicy(path).TryBuild());
  std::vector<std::string> res_landlock_1 = RunSandboxeeWithArgsAndPolicy(
      path, {path, "12", "1"}, std::move(policy_landlock_1));
  EXPECT_THAT(res_landlock_1, ElementsAre("kill_failed:EPERM"));

  // 2. In Namespace mode, PID 1 inside the private PID namespace is our own
  // container init process, so signaling PID 1 succeeds!
  SAPI_ASSERT_OK_AND_ASSIGN(
      auto policy_ns_1,
      CreateDefaultPermissiveTestPolicy(path).AddFile(path).TryBuild());
  std::vector<std::string> res_ns_1 = RunSandboxeeWithArgsAndPolicy(
      path, {path, "12", "1"}, std::move(policy_ns_1));
  EXPECT_THAT(res_ns_1, ElementsAre("kill_success"));

  // 3. Interleaving Landlock mode again confirming signal scoping is
  // re-applied.
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy_landlock_2,
                            CreateLandlockTestPolicy(path).TryBuild());
  std::vector<std::string> res_landlock_2 = RunSandboxeeWithArgsAndPolicy(
      path, {path, "12", "1"}, std::move(policy_landlock_2));
  EXPECT_THAT(res_landlock_2, ElementsAre("kill_failed:EPERM"));

  // 4. Interleaving Namespace mode again.
  SAPI_ASSERT_OK_AND_ASSIGN(
      auto policy_ns_2,
      CreateDefaultPermissiveTestPolicy(path).AddFile(path).TryBuild());
  std::vector<std::string> res_ns_2 = RunSandboxeeWithArgsAndPolicy(
      path, {path, "12", "1"}, std::move(policy_ns_2));
  EXPECT_THAT(res_ns_2, ElementsAre("kill_success"));
}

TEST_F(LandlockTest, InterleavedNamespaceAndLandlockRequests) {
  const std::string path = GetTestcaseBinPath("namespace");

  auto get_result = [](Sandbox2* sandbox) {
    Comms* comms = sandbox->comms();
    uint64_t num;
    std::vector<std::string> entries;
    if (comms->RecvUint64(&num)) {
      entries.reserve(num);
      for (int i = 0; i < num; ++i) {
        std::string entry;
        CHECK(comms->RecvString(&entry));
        entries.push_back(std::move(entry));
      }
    }
    return entries;
  };

  // 1. Run a request with Landlock enabled.
  SAPI_ASSERT_OK_AND_ASSIGN(
      auto policy_landlock_1,
      CreateLandlockTestPolicy(path).AddDirectory("/proc", true).TryBuild());
  Sandbox2 sandbox_landlock_1(
      std::make_unique<Executor>(path, std::vector<std::string>{path, "11"}),
      std::move(policy_landlock_1));
  ASSERT_TRUE(sandbox_landlock_1.RunAsync());
  std::vector<std::string> res_landlock_1 = get_result(&sandbox_landlock_1);
  sandbox_landlock_1.comms()->SendUint32(1);
  EXPECT_THAT(sandbox_landlock_1.AwaitResult().final_status(), Eq(Result::OK));

  // Verify we are strictly in Landlock mode (shared PID namespace: no PID 1).
  ASSERT_THAT(res_landlock_1, SizeIs(1));
  EXPECT_NE(res_landlock_1[0], "1");

  // 2. Run a request in traditional Namespace mode.
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy_ns_1,
                            CreateDefaultPermissiveTestPolicy(path)
                                .AddFile(path)
                                .AddDirectory("/proc", true)
                                .TryBuild());
  Sandbox2 sandbox_ns_1(
      std::make_unique<Executor>(path, std::vector<std::string>{path, "11"}),
      std::move(policy_ns_1));
  ASSERT_TRUE(sandbox_ns_1.RunAsync());
  std::vector<std::string> res_ns_1 = get_result(&sandbox_ns_1);
  sandbox_ns_1.comms()->SendUint32(1);
  EXPECT_THAT(sandbox_ns_1.AwaitResult().final_status(), Eq(Result::OK));

  // Verify we are strictly in Namespace mode (private PID namespace: sees PID
  // 1).
  EXPECT_THAT(res_ns_1, SizeIs(testing::Gt(1)));
  EXPECT_THAT(res_ns_1, Contains("1"));

  // 3. Keep interleaving: Landlock mode again.
  SAPI_ASSERT_OK_AND_ASSIGN(
      auto policy_landlock_2,
      CreateLandlockTestPolicy(path).AddDirectory("/proc", true).TryBuild());
  Sandbox2 sandbox_landlock_2(
      std::make_unique<Executor>(path, std::vector<std::string>{path, "11"}),
      std::move(policy_landlock_2));
  ASSERT_TRUE(sandbox_landlock_2.RunAsync());
  std::vector<std::string> res_landlock_2 = get_result(&sandbox_landlock_2);
  sandbox_landlock_2.comms()->SendUint32(1);
  EXPECT_THAT(sandbox_landlock_2.AwaitResult().final_status(), Eq(Result::OK));
  ASSERT_THAT(res_landlock_2, SizeIs(1));
  EXPECT_NE(res_landlock_2[0], "1");

  // 4. Namespace mode again.
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy_ns_2,
                            CreateDefaultPermissiveTestPolicy(path)
                                .AddFile(path)
                                .AddDirectory("/proc", true)
                                .TryBuild());
  Sandbox2 sandbox_ns_2(
      std::make_unique<Executor>(path, std::vector<std::string>{path, "11"}),
      std::move(policy_ns_2));
  ASSERT_TRUE(sandbox_ns_2.RunAsync());
  std::vector<std::string> res_ns_2 = get_result(&sandbox_ns_2);
  sandbox_ns_2.comms()->SendUint32(1);
  EXPECT_THAT(sandbox_ns_2.AwaitResult().final_status(), Eq(Result::OK));
  EXPECT_THAT(res_ns_2, SizeIs(testing::Gt(1)));
  EXPECT_THAT(res_ns_2, Contains("1"));
}

TEST_F(LandlockTest, InterleavedFilesystemIsolation_NamespaceAndLandlock) {
  const std::string path = GetTestcaseBinPath("namespace");

  // 1. Run in Landlock mode: /etc/passwd is blocked by Landlock rules.
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy_landlock_1,
                            CreateLandlockTestPolicy(path).TryBuild());
  std::vector<std::string> res_landlock_1 = RunSandboxeeWithArgsAndPolicy(
      path, {path, "9", path, "/etc/passwd"}, std::move(policy_landlock_1));
  EXPECT_THAT(res_landlock_1, ElementsAre(path));

  // 2. Run in traditional Namespace mode: /etc/passwd is omitted from mounts.
  SAPI_ASSERT_OK_AND_ASSIGN(
      auto policy_ns_1,
      CreateDefaultPermissiveTestPolicy(path).AddFile(path).TryBuild());
  std::vector<std::string> res_ns_1 = RunSandboxeeWithArgsAndPolicy(
      path, {path, "9", path, "/etc/passwd"}, std::move(policy_ns_1));
  EXPECT_THAT(res_ns_1, ElementsAre(path));

  // 3. Run in Landlock mode again explicitly confirming unmapped isolation.
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy_landlock_2,
                            CreateLandlockTestPolicy(path).TryBuild());
  std::vector<std::string> res_landlock_2 = RunSandboxeeWithArgsAndPolicy(
      path, {path, "9", path, "/etc/passwd"}, std::move(policy_landlock_2));
  EXPECT_THAT(res_landlock_2, ElementsAre(path));

  // 4. Run in traditional Namespace mode again.
  SAPI_ASSERT_OK_AND_ASSIGN(
      auto policy_ns_2,
      CreateDefaultPermissiveTestPolicy(path).AddFile(path).TryBuild());
  std::vector<std::string> res_ns_2 = RunSandboxeeWithArgsAndPolicy(
      path, {path, "9", path, "/etc/passwd"}, std::move(policy_ns_2));
  EXPECT_THAT(res_ns_2, ElementsAre(path));
}

TEST_F(LandlockTest, CustomForkserverInterleaved_FilesystemIsolation) {
  const std::string path = GetTestcaseBinPath("custom_fork");
  auto fork_executor = std::make_unique<Executor>(
      path, std::vector<std::string>{path, path, "/etc/passwd"});
  std::unique_ptr<ForkClient> fork_client = fork_executor->StartForkServer();
  ASSERT_THAT(fork_client.get(), NotNull());

  // 1. Request in Landlock mode where unmapped /etc/passwd triggers reason 1.
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy_landlock_1,
                            CreateLandlockTestPolicy(path).TryBuild());
  Sandbox2 sandbox_landlock_1(std::make_unique<Executor>(fork_client.get()),
                              std::move(policy_landlock_1));
  ASSERT_TRUE(sandbox_landlock_1.RunAsync());
  Result result_landlock_1 = sandbox_landlock_1.AwaitResult();
  EXPECT_THAT(result_landlock_1.final_status(), Eq(Result::OK));
  EXPECT_THAT(result_landlock_1.reason_code(), Eq(1));

  // 2. Request in traditional Namespace mode on EXACT SAME custom forkserver.
  SAPI_ASSERT_OK_AND_ASSIGN(
      auto policy_ns_1,
      CreateDefaultPermissiveTestPolicy(path).AddFile(path).TryBuild());
  Sandbox2 sandbox_ns_1(std::make_unique<Executor>(fork_client.get()),
                        std::move(policy_ns_1));
  ASSERT_TRUE(sandbox_ns_1.RunAsync());
  Result result_ns_1 = sandbox_ns_1.AwaitResult();
  EXPECT_THAT(result_ns_1.final_status(), Eq(Result::OK));
  EXPECT_THAT(result_ns_1.reason_code(), Eq(1));

  // 3. Request in Landlock mode again on the EXACT SAME custom forkserver.
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy_landlock_2,
                            CreateLandlockTestPolicy(path).TryBuild());
  Sandbox2 sandbox_landlock_2(std::make_unique<Executor>(fork_client.get()),
                              std::move(policy_landlock_2));
  ASSERT_TRUE(sandbox_landlock_2.RunAsync());
  Result result_landlock_2 = sandbox_landlock_2.AwaitResult();
  EXPECT_THAT(result_landlock_2.final_status(), Eq(Result::OK));
  EXPECT_THAT(result_landlock_2.reason_code(), Eq(1));

  // 4. Request in traditional Namespace mode again.
  SAPI_ASSERT_OK_AND_ASSIGN(
      auto policy_ns_2,
      CreateDefaultPermissiveTestPolicy(path).AddFile(path).TryBuild());
  Sandbox2 sandbox_ns_2(std::make_unique<Executor>(fork_client.get()),
                        std::move(policy_ns_2));
  ASSERT_TRUE(sandbox_ns_2.RunAsync());
  Result result_ns_2 = sandbox_ns_2.AwaitResult();
  EXPECT_THAT(result_ns_2.final_status(), Eq(Result::OK));
  EXPECT_THAT(result_ns_2.reason_code(), Eq(1));
}

TEST_F(LandlockTest, GlobalForkserverShutdownAndRestartWorks) {
  const std::string path = GetTestcaseBinPath("namespace");

  // Step 1: Host a sandboxee in Landlock mode (spawns the global forkserver).
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy_1,
                            CreateLandlockTestPolicy(path).TryBuild());
  Sandbox2 sandbox_1(
      std::make_unique<Executor>(path, std::vector<std::string>{path, "1"}),
      std::move(policy_1));
  ASSERT_TRUE(sandbox_1.RunAsync());
  Result result_1 = sandbox_1.AwaitResult();
  EXPECT_THAT(result_1.final_status(), Eq(Result::OK));
  EXPECT_THAT(result_1.reason_code(), Eq(0));

  // Step 2: Shutdown the global forkserver.
  GlobalForkClient::Shutdown();

  // Step 3: Start a new sandboxee (requires respawning the global forkserver).
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy_2,
                            CreateLandlockTestPolicy(path).TryBuild());
  Sandbox2 sandbox_2(
      std::make_unique<Executor>(path, std::vector<std::string>{path, "1"}),
      std::move(policy_2));
  ASSERT_TRUE(sandbox_2.RunAsync());
  Result result_2 = sandbox_2.AwaitResult();
  EXPECT_THAT(result_2.final_status(), Eq(Result::OK));
  EXPECT_THAT(result_2.reason_code(), Eq(0));
}

TEST_F(LandlockTest, LandlockTruncateAndReferAccess) {
  const std::string path = GetTestcaseBinPath("namespace");

  SAPI_ASSERT_OK_AND_ASSIGN(
      std::string temp_dir,
      sapi::CreateTempDir(GetTestTempPath("landlock_test_")));

  std::string dir1 = sapi::file::JoinPath(temp_dir, "dir1");
  std::string dir2 = sapi::file::JoinPath(temp_dir, "dir2");
  ASSERT_TRUE(sapi::file_util::fileops::CreateDirectoryRecursively(dir1, 0755));
  ASSERT_TRUE(sapi::file_util::fileops::CreateDirectoryRecursively(dir2, 0755));

  std::string file1 = sapi::file::JoinPath(dir1, "file1.txt");
  std::string file2 = sapi::file::JoinPath(dir2, "file2.txt");

  int fd = open(file1.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
  ASSERT_GE(fd, 0);
  write(fd, "hello world", 11);
  close(fd);

  SAPI_ASSERT_OK_AND_ASSIGN(auto policy_trunc,
                            CreateLandlockTestPolicy(path)
                                .AddDirectory(temp_dir, /*is_ro=*/false)
                                .TryBuild());

  // Test truncate on writable directory path
  std::vector<std::string> res_trunc = RunSandboxeeWithArgsAndPolicy(
      path, {path, "13", file1}, std::move(policy_trunc));
  EXPECT_THAT(res_trunc, ElementsAre("truncate_success"));

  SAPI_ASSERT_OK_AND_ASSIGN(auto policy_refer,
                            CreateLandlockTestPolicy(path)
                                .AddDirectory(temp_dir, /*is_ro=*/false)
                                .TryBuild());

  // Test refer (rename/link) within writable directory
  std::vector<std::string> res_refer = RunSandboxeeWithArgsAndPolicy(
      path, {path, "14", file1, file2}, std::move(policy_refer));
  EXPECT_THAT(res_refer, ElementsAre("refer_success"));

  sapi::file_util::fileops::DeleteRecursively(temp_dir);
}

TEST_F(LandlockTest, AllowWriteExecutable) {
  const std::string path = GetTestcaseBinPath("namespace");

  SAPI_ASSERT_OK_AND_ASSIGN(
      std::string temp_dir,
      sapi::CreateTempDir(GetTestTempPath("landlock_we_")));
  std::string exec_file = sapi::file::JoinPath(temp_dir, "exec_bin");
  ASSERT_TRUE(sapi::file_util::fileops::CopyFile(path, exec_file, 0755));

  // Read-only mounts allow execution by default.
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy_ro_dir,
                            CreateLandlockTestPolicy(path)
                                .AddDirectory(temp_dir, /*is_ro=*/true)
                                .TryBuild());
  EXPECT_THAT(RunSandboxeeWithArgsAndPolicy(path, {path, "18", exec_file},
                                            std::move(policy_ro_dir)),
              ElementsAre("exec_success"));

  // By default, writable directory and file rules omit
  // LANDLOCK_ACCESS_FS_EXECUTE.
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy_rw_dir,
                            CreateLandlockTestPolicy(path)
                                .AddDirectory(temp_dir, /*is_ro=*/false)
                                .TryBuild());
  EXPECT_THAT(RunSandboxeeWithArgsAndPolicy(path, {path, "18", exec_file},
                                            std::move(policy_rw_dir)),
              ElementsAre("exec_failed:EACCES"));

  SAPI_ASSERT_OK_AND_ASSIGN(auto policy_rw_file,
                            CreateLandlockTestPolicy(path)
                                .AddFile(exec_file, /*is_ro=*/false)
                                .TryBuild());
  EXPECT_THAT(RunSandboxeeWithArgsAndPolicy(path, {path, "18", exec_file},
                                            std::move(policy_rw_file)),
              ElementsAre("exec_failed:EACCES"));

  // With Allow(WriteExecutable()), writable directory and file rules grant
  // LANDLOCK_ACCESS_FS_EXECUTE.
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy_we_dir,
                            CreateLandlockTestPolicy(path)
                                .AddDirectory(temp_dir, /*is_ro=*/false)
                                .Allow(WriteExecutable())
                                .TryBuild());
  EXPECT_THAT(RunSandboxeeWithArgsAndPolicy(path, {path, "18", exec_file},
                                            std::move(policy_we_dir)),
              ElementsAre("exec_success"));

  SAPI_ASSERT_OK_AND_ASSIGN(auto policy_we_file,
                            CreateLandlockTestPolicy(path)
                                .AddFile(exec_file, /*is_ro=*/false)
                                .Allow(WriteExecutable())
                                .TryBuild());
  EXPECT_THAT(RunSandboxeeWithArgsAndPolicy(path, {path, "18", exec_file},
                                            std::move(policy_we_file)),
              ElementsAre("exec_success"));

  sapi::file_util::fileops::DeleteRecursively(temp_dir);
}

TEST_F(LandlockTest, LandlockPathnameUnixSocketRestriction) {
  if (GetLandlockAbiVersion() < 9) {
    GTEST_SKIP()
        << "Landlock ABI v9+ required for pathname UNIX socket restriction";
  }

  const std::string path = GetTestcaseBinPath("namespace");
  // Use a short prefix in /tmp rather than GetTestTempPath() because
  // sockaddr_un::sun_path is limited to 108 bytes.
  SAPI_ASSERT_OK_AND_ASSIGN(std::string temp_dir,
                            sapi::CreateTempDir("/tmp/sb2_ll_unix_"));
  std::string allowed_dir = sapi::file::JoinPath(temp_dir, "allowed");
  std::string blocked_dir = sapi::file::JoinPath(temp_dir, "blocked");
  ASSERT_TRUE(
      sapi::file_util::fileops::CreateDirectoryRecursively(allowed_dir, 0755));
  ASSERT_TRUE(
      sapi::file_util::fileops::CreateDirectoryRecursively(blocked_dir, 0755));

  auto bind_unix_socket = [](const std::string& sock_path, int type) {
    int s = socket(AF_UNIX, type, 0);
    CHECK_GE(s, 0);
    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    CHECK_LT(sock_path.size(), sizeof(addr.sun_path));
    strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);
    socklen_t addr_len =
        offsetof(struct sockaddr_un, sun_path) + strlen(addr.sun_path) + 1;
    CHECK_EQ(bind(s, reinterpret_cast<struct sockaddr*>(&addr), addr_len), 0);
    if (type == SOCK_STREAM) {
      CHECK_EQ(listen(s, 1), 0);
    }
    return sapi::file_util::fileops::FDCloser(s);
  };

  std::string allowed_stream_sock =
      sapi::file::JoinPath(allowed_dir, "stream.sock");
  std::string blocked_stream_sock =
      sapi::file::JoinPath(blocked_dir, "stream.sock");
  std::string allowed_dgram_sock =
      sapi::file::JoinPath(allowed_dir, "dgram.sock");
  std::string blocked_dgram_sock =
      sapi::file::JoinPath(blocked_dir, "dgram.sock");

  auto srv_allowed_stream = bind_unix_socket(allowed_stream_sock, SOCK_STREAM);
  auto srv_blocked_stream = bind_unix_socket(blocked_stream_sock, SOCK_STREAM);
  auto srv_allowed_dgram = bind_unix_socket(allowed_dgram_sock, SOCK_DGRAM);
  auto srv_blocked_dgram = bind_unix_socket(blocked_dgram_sock, SOCK_DGRAM);

  auto make_policy = [&]() {
    return CreateDefaultPermissiveTestPolicy(path)
        .AddFile(path)
        .EnableLandlock(sandbox2::EnableLandlock())
        .AddDirectory(allowed_dir)
        .BuildOrDie();
  };

  // Stream connect to allowed socket succeeds; blocked socket fails with
  // EACCES.
  EXPECT_THAT(RunSandboxeeWithArgsAndPolicy(
                  path, {path, "16", allowed_stream_sock}, make_policy()),
              ElementsAre("unix_connect_success"));
  EXPECT_THAT(RunSandboxeeWithArgsAndPolicy(
                  path, {path, "16", blocked_stream_sock}, make_policy()),
              ElementsAre("unix_connect_failed:EACCES"));

  // Per-file AddFile() on a single socket path also allows connecting to that
  // socket while blocking other sockets in the same directory.
  auto make_file_policy = [&]() {
    return CreateDefaultPermissiveTestPolicy(path)
        .AddFile(path)
        .EnableLandlock(sandbox2::EnableLandlock())
        .AddFile(allowed_stream_sock)
        .BuildOrDie();
  };
  EXPECT_THAT(RunSandboxeeWithArgsAndPolicy(
                  path, {path, "16", allowed_stream_sock}, make_file_policy()),
              ElementsAre("unix_connect_success"));
  EXPECT_THAT(RunSandboxeeWithArgsAndPolicy(
                  path, {path, "17", allowed_dgram_sock}, make_file_policy()),
              ElementsAre("unix_sendto_failed:EACCES"));

  // Datagram sendto to allowed socket succeeds; blocked socket fails with
  // EACCES.
  EXPECT_THAT(RunSandboxeeWithArgsAndPolicy(
                  path, {path, "17", allowed_dgram_sock}, make_policy()),
              ElementsAre("unix_sendto_success"));
  EXPECT_THAT(RunSandboxeeWithArgsAndPolicy(
                  path, {path, "17", blocked_dgram_sock}, make_policy()),
              ElementsAre("unix_sendto_failed:EACCES"));

  sapi::file_util::fileops::DeleteRecursively(temp_dir);
}

TEST_F(LandlockTest, LandlockSocketPreambleRestriction) {
  const std::string path = GetTestcaseBinPath("namespace");
  const std::string host_netns =
      sapi::file_util::fileops::ReadLink("/proc/self/ns/net");

  // When ABI v10+ uses the ForkServer's shared network namespace, the seccomp
  // preamble allows AF_UNIX, AF_INET, and AF_INET6 socket creation and blocks
  // other socket families (AF_NETLINK, AF_PACKET, AF_VSOCK) with EACCES.
  PolicyBuilder builder_restricted =
      CreateDefaultPermissiveTestPolicy(path).AddFile(path).EnableLandlock(
          sandbox2::EnableLandlock());
  PolicyBuilderPeer(&builder_restricted).SetLandlockAbiVersion(10);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy_restricted,
                            builder_restricted.TryBuild());
  EXPECT_THAT(RunSandboxeeWithArgsAndPolicy(path, {path, "19"},
                                            std::move(policy_restricted)),
              ElementsAre("unix_stream:ok", "unix_dgram:ok", "inet_tcp:ok",
                          "inet_udp:ok", "inet6_tcp:ok", "inet6_udp:ok",
                          "netlink_route:EACCES", "netlink_usersock:EACCES",
                          "packet:EACCES", "vsock:EACCES"));

  // Two ABI v10+ sandboxees share the ForkServer's empty network namespace,
  // isolated from the host network namespace.
  auto make_shared_netns_policy = [&]() {
    PolicyBuilder builder = CreateDefaultPermissiveTestPolicy(path)
                                .AddFile(path)
                                .AddDirectory("/proc")
                                .EnableLandlock(sandbox2::EnableLandlock());
    PolicyBuilderPeer(&builder).SetLandlockAbiVersion(10);
    return builder.BuildOrDie();
  };
  std::vector<std::string> res_shared_1 = RunSandboxeeWithArgsAndPolicy(
      path, {path, "8"}, make_shared_netns_policy());
  std::vector<std::string> res_shared_2 = RunSandboxeeWithArgsAndPolicy(
      path, {path, "8"}, make_shared_netns_policy());
  ASSERT_THAT(res_shared_1, SizeIs(1));
  ASSERT_THAT(res_shared_2, SizeIs(1));
  EXPECT_EQ(res_shared_1[0], res_shared_2[0]);
  EXPECT_NE(std::string(res_shared_1[0].c_str()), host_netns);

  // With UnrestrictedNetworking(), the sandboxee remains in the host network
  // namespace and the seccomp preamble does not block AF_NETLINK.
  PolicyBuilder builder_unrestricted =
      CreateDefaultPermissiveTestPolicy(path)
          .AddFile(path)
          .EnableLandlock(sandbox2::EnableLandlock())
          .Allow(UnrestrictedNetworking());
  PolicyBuilderPeer(&builder_unrestricted).SetLandlockAbiVersion(10);
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy_unrestricted,
                            builder_unrestricted.TryBuild());
  std::vector<std::string> res_unrestricted = RunSandboxeeWithArgsAndPolicy(
      path, {path, "19"}, std::move(policy_unrestricted));
  EXPECT_THAT(res_unrestricted, Contains("netlink_route:ok"));
  EXPECT_THAT(res_unrestricted, Contains("netlink_usersock:ok"));
}

TEST_F(LandlockTest, LandlockV10NetworkRestriction) {
  if (GetLandlockAbiVersion() < 10) {
    GTEST_SKIP() << "Landlock ABI v10+ required for TCP/UDP network rules";
  }

  const std::string path = GetTestcaseBinPath("namespace");

  // Bind ephemeral TCP and UDP sockets on host loopback to test connect/sendto.
  struct sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(0);

  sapi::file_util::fileops::FDCloser tcp_srv(socket(AF_INET, SOCK_STREAM, 0));
  ASSERT_GE(tcp_srv.get(), 0);
  ASSERT_EQ(bind(tcp_srv.get(), reinterpret_cast<struct sockaddr*>(&addr),
                 sizeof(addr)),
            0);
  ASSERT_EQ(listen(tcp_srv.get(), 4), 0);
  struct sockaddr_in tcp_bound = {};
  socklen_t tcp_len = sizeof(tcp_bound);
  ASSERT_EQ(
      getsockname(tcp_srv.get(), reinterpret_cast<struct sockaddr*>(&tcp_bound),
                  &tcp_len),
      0);
  std::string tcp_port_str = absl::StrCat(ntohs(tcp_bound.sin_port));

  sapi::file_util::fileops::FDCloser udp_srv(socket(AF_INET, SOCK_DGRAM, 0));
  ASSERT_GE(udp_srv.get(), 0);
  ASSERT_EQ(bind(udp_srv.get(), reinterpret_cast<struct sockaddr*>(&addr),
                 sizeof(addr)),
            0);
  struct sockaddr_in udp_bound = {};
  socklen_t udp_len = sizeof(udp_bound);
  ASSERT_EQ(
      getsockname(udp_srv.get(), reinterpret_cast<struct sockaddr*>(&udp_bound),
                  &udp_len),
      0);
  std::string udp_port_str = absl::StrCat(ntohs(udp_bound.sin_port));

  // Without UnrestrictedNetworking(), Landlock ABI v10 blocks TCP and UDP
  // bind/connect/sendto with EACCES.
  SAPI_ASSERT_OK_AND_ASSIGN(
      auto policy_restricted,
      CreateLandlockPermissiveTestPolicy(path).TryBuild());
  EXPECT_THAT(
      RunSandboxeeWithArgsAndPolicy(path,
                                    {path, "20", tcp_port_str, udp_port_str},
                                    std::move(policy_restricted)),
      ElementsAre("tcp_bind:EACCES", "tcp_connect:EACCES", "udp_bind:EACCES",
                  "udp_connect:EACCES", "udp_sendto:EACCES"));

  // With UnrestrictedNetworking(), Landlock does not restrict TCP or UDP.
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy_unrestricted,
                            CreateLandlockPermissiveTestPolicy(path)
                                .Allow(UnrestrictedNetworking())
                                .TryBuild());
  EXPECT_THAT(RunSandboxeeWithArgsAndPolicy(
                  path, {path, "20", tcp_port_str, udp_port_str},
                  std::move(policy_unrestricted)),
              ElementsAre("tcp_bind:ok", "tcp_connect:ok", "udp_bind:ok",
                          "udp_connect:ok", "udp_sendto:ok"));

  // Verify that on ABI v10+, sandboxees share the ForkServer's empty network
  // namespace (isolated from the host network namespace), unless
  // Allow(UnrestrictedNetworking()) is set.
  const std::string host_netns =
      sapi::file_util::fileops::ReadLink("/proc/self/ns/net");
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy_netns_1,
                            CreateLandlockPermissiveTestPolicy(path)
                                .AddDirectory("/proc")
                                .TryBuild());
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy_netns_2,
                            CreateLandlockPermissiveTestPolicy(path)
                                .AddDirectory("/proc")
                                .TryBuild());
  std::vector<std::string> res_netns_1 = RunSandboxeeWithArgsAndPolicy(
      path, {path, "8"}, std::move(policy_netns_1));
  std::vector<std::string> res_netns_2 = RunSandboxeeWithArgsAndPolicy(
      path, {path, "8"}, std::move(policy_netns_2));
  ASSERT_THAT(res_netns_1, SizeIs(1));
  ASSERT_THAT(res_netns_2, SizeIs(1));
  EXPECT_EQ(res_netns_1[0], res_netns_2[0]);
  EXPECT_NE(std::string(res_netns_1[0].c_str()), host_netns);

  SAPI_ASSERT_OK_AND_ASSIGN(auto policy_netns_host,
                            CreateLandlockPermissiveTestPolicy(path)
                                .Allow(UnrestrictedNetworking())
                                .AddDirectory("/proc")
                                .TryBuild());
  std::vector<std::string> res_netns_host = RunSandboxeeWithArgsAndPolicy(
      path, {path, "8"}, std::move(policy_netns_host));
  ASSERT_THAT(res_netns_host, SizeIs(1));
  EXPECT_EQ(std::string(res_netns_host[0].c_str()), host_netns);
}

TEST_F(LandlockTest, ExecWithoutAddFile) {
  const std::string path = GetTestcaseBinPath("namespace");
  SAPI_ASSERT_OK_AND_ASSIGN(
      std::string temp_dir,
      sapi::CreateTempDir(GetTestTempPath("landlock_exec_")));
  absl::Cleanup cleanup = [&temp_dir] {
    sapi::file_util::fileops::DeleteRecursively(temp_dir);
  };
  const std::string blocked_file = sapi::file::JoinPath(temp_dir, "blocked");
  ASSERT_THAT(
      sapi::file::SetContents(blocked_file, "secret", sapi::file::Defaults()),
      IsOk());

  SAPI_ASSERT_OK_AND_ASSIGN(auto policy, CreateLandlockPermissiveTestPolicy(
                                             path, /*add_binary=*/false)
                                             .TryBuild());

  // Execution succeeds via the execve_fd rule, while unmounted files stay
  // blocked by Landlock.
  EXPECT_THAT(RunSandboxeeWithArgsAndPolicy(path, {path, "9", blocked_file},
                                            std::move(policy)),
              IsEmpty());
}

TEST_F(LandlockTest, ExecReplacedBinaryFd) {
  const std::string path = GetTestcaseBinPath("namespace");
  SAPI_ASSERT_OK_AND_ASSIGN(
      std::string temp_dir,
      sapi::CreateTempDir(GetTestTempPath("landlock_exec_fd_")));
  absl::Cleanup cleanup = [&temp_dir] {
    sapi::file_util::fileops::DeleteRecursively(temp_dir);
  };
  const std::string exec_file = sapi::file::JoinPath(temp_dir, "exec_bin");
  ASSERT_TRUE(sapi::file_util::fileops::CopyFile(path, exec_file, 0755));

  sapi::file_util::fileops::FDCloser exec_fd(
      open(exec_file.c_str(), O_PATH | O_CLOEXEC));
  ASSERT_GE(exec_fd.get(), 0);

  // Replace exec_file with a new inode so AddFile(exec_file) binds to a
  // different inode than exec_fd.
  ASSERT_EQ(unlink(exec_file.c_str()), 0);
  ASSERT_THAT(
      sapi::file::SetContents(exec_file, "replacement", sapi::file::Defaults()),
      IsOk());

  SAPI_ASSERT_OK_AND_ASSIGN(auto policy, CreateLandlockPermissiveTestPolicy(
                                             path, /*add_binary=*/false)
                                             .AddFile(exec_file)
                                             .TryBuild());

  Sandbox2 sandbox(std::make_unique<Executor>(
                       exec_fd.Release(), std::vector<std::string>{exec_file}),
                   std::move(policy));
  Result result = sandbox.Run();
  EXPECT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(0));
}

TEST_F(LandlockTest, ExecFromMemFd) {
  const std::string path = GetTestcaseBinPath("namespace");
  SAPI_ASSERT_OK_AND_ASSIGN(sapi::file_util::fileops::FDCloser memfd,
                            util::CreateMemFd("exec"));
  std::string data;
  ASSERT_THAT(sapi::file::GetContents(path, &data, sapi::file::Defaults()),
              IsOk());
  ASSERT_TRUE(sapi::file_util::fileops::WriteToFD(memfd.get(), data.data(),
                                                  data.size()));
  ASSERT_EQ(fchmod(memfd.get(), 0555), 0);

  SAPI_ASSERT_OK_AND_ASSIGN(auto policy, CreateLandlockPermissiveTestPolicy(
                                             path, /*add_binary=*/false)
                                             .TryBuild());

  Sandbox2 sandbox(std::make_unique<Executor>(memfd.Release(),
                                              std::vector<std::string>{path}),
                   std::move(policy));
  Result result = sandbox.Run();
  EXPECT_THAT(result.final_status(), Eq(Result::OK));
  EXPECT_THAT(result.reason_code(), Eq(0));
}

TEST(SimpleLandlockTest, NonIdentityMountsRejected) {
  const std::string path = GetTestcaseBinPath("namespace");
  PolicyBuilder policy_builder = CreateLandlockPermissiveTestPolicy(path);
  EXPECT_THAT(
      policy_builder.AddFileAt("/proc/stat", "/proc_copy/stat").TryBuild(),
      StatusIs(absl::StatusCode::kFailedPrecondition));
  EXPECT_THAT(policy_builder.AddDirectoryAt("/proc", "/proc_copy").TryBuild(),
              StatusIs(absl::StatusCode::kFailedPrecondition));
}

TEST(SimpleLandlockTest, AddTmpfsFails) {
  const std::string path = GetTestcaseBinPath("namespace");
  PolicyBuilder policy_builder = CreateLandlockPermissiveTestPolicy(path);
  EXPECT_THAT(policy_builder.AddTmpfs("/tmp/foo", 1024).TryBuild(),
              StatusIs(absl::StatusCode::kFailedPrecondition));
}

TEST(SimpleLandlockTest, GetLandlockAbiVersionConsistency) {
  EXPECT_EQ(IsLandlockSupported(), GetLandlockAbiVersion() >= 6);
}

}  // namespace
}  // namespace sandbox2
