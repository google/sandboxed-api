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

#include "sandboxed_api/sandbox2/policybuilder.h"

#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <numeric>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/string_view.h"
#include "sandboxed_api/sandbox2/allowlists/all_syscalls.h"
#include "sandboxed_api/sandbox2/allowlists/enable_landlock.h"
#include "sandboxed_api/sandbox2/allowlists/mount_propagation.h"
#include "sandboxed_api/sandbox2/allowlists/namespaces.h"
#include "sandboxed_api/sandbox2/allowlists/unrestricted_networking.h"
#include "sandboxed_api/sandbox2/allowlists/write_executable.h"
#include "sandboxed_api/sandbox2/bpf_evaluator.h"
#include "sandboxed_api/sandbox2/forkserver.pb.h"
#include "sandboxed_api/sandbox2/landlock.h"
#include "sandboxed_api/sandbox2/mount_tree.pb.h"
#include "sandboxed_api/sandbox2/mounts.h"
#include "sandboxed_api/sandbox2/namespace.h"
#include "sandboxed_api/sandbox2/policy.h"
#include "sandboxed_api/sandbox2/syscall.h"
#include "sandboxed_api/sandbox2/util/bpf_helper.h"
#include "sandboxed_api/util/fileops.h"
#include "sandboxed_api/util/path.h"

namespace sandbox2 {

class PolicyBuilderPeer {
 public:
  explicit PolicyBuilderPeer(PolicyBuilder* builder) : builder_{builder} {}

  int policy_size() const { return builder_->user_policy_.size(); }

  void SetLandlockAbiVersion(int abi_version) {
    builder_->landlock_abi_version_for_testing_ = abi_version;
  }

 private:
  PolicyBuilder* builder_;
};

namespace {

namespace fileops = ::sapi::file_util::fileops;

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::Lt;
using ::testing::Not;
using ::testing::StartsWith;
using ::testing::StrEq;

TEST(PolicyBuilderTest, Testpolicy_size) {
  ssize_t last_size = 0;
  PolicyBuilder builder;
  PolicyBuilderPeer builder_peer{&builder};

  auto assert_increased = [&last_size, &builder_peer]() {
    ASSERT_THAT(last_size, Lt(builder_peer.policy_size()));
    last_size = builder_peer.policy_size();
  };

  auto assert_same = [&last_size, &builder_peer]() {
    ASSERT_THAT(last_size, Eq(builder_peer.policy_size()));
  };

  // clang-format off
  assert_same();

  builder.AllowSyscall(__NR_chroot); assert_increased();
  builder.AllowSyscall(__NR_chroot); assert_same();
  builder.AllowSyscall(__NR_umask); assert_increased();
  builder.AllowSyscall(__NR_umask); assert_same();
  builder.AllowSyscall(__NR_chroot); assert_same();
  builder.AllowSyscall(__NR_chroot); assert_same();

  builder.AllowSystemMalloc(); assert_increased();
  builder.AllowSyscall(__NR_munmap); assert_same();
  builder.BlockSyscallWithErrno(__NR_munmap, 1); assert_same();
  builder.BlockSyscallWithErrno(__NR_openat, 1);
  assert_increased();

  builder.AllowTCGETS(); assert_increased();
  builder.AllowTCGETS(); assert_same();
  builder.AllowTCGETS(); assert_same();

  builder.AddPolicyOnSyscall(__NR_fchmod, { ALLOW }); assert_increased();
  builder.AddPolicyOnSyscall(__NR_fchmod, { ALLOW }); assert_increased();

  builder.AddPolicyOnSyscalls({ __NR_fchmod, __NR_chdir }, { ALLOW });
  assert_increased();
  builder.AddPolicyOnSyscalls({ __NR_fchmod, __NR_chdir }, { ALLOW });
  assert_increased();

  // This might change in the future if we implement an optimization.
  builder.AddPolicyOnSyscall(__NR_umask, { ALLOW }); assert_increased();
  builder.AddPolicyOnSyscall(__NR_umask, { ALLOW }); assert_increased();

  // None of the namespace functions should alter the seccomp policy.
  builder.AddFile("/usr/bin/find"); assert_same();
  builder.AddDirectory("/bin"); assert_same();
  builder.AddTmpfs("/tmp", /*size=*/4ULL << 20 /* 4 MiB */); assert_same();
  builder.UseForkServerSharedNetNs(); assert_same();
  builder.Allow(UnrestrictedNetworking()); assert_same();
  builder.Allow(MountPropagation()); assert_same();
  builder.Allow(MountPropagation(), "/bin"); assert_same();
  builder.Allow(WriteExecutable()); assert_same();
  // clang-format on
}

TEST(PolicyBuilderTest, NonExistingIgnored) {
  PolicyBuilder pb;
  pb.AddFileIfExists("/non_existing_file");
  EXPECT_THAT(pb.mounts().ResolvePath("/non_existing_file"),
              StatusIs(absl::StatusCode::kNotFound));
  pb.AddDirectoryIfExists("/non_existing_dir");
  EXPECT_THAT(pb.mounts().ResolvePath("/non_existing_dir"),
              StatusIs(absl::StatusCode::kNotFound));
  pb.AddDirectoryIfExists("/tmp");
  EXPECT_THAT(pb.mounts().ResolvePath("/tmp"), IsOk());
  pb.AddFileIfExists("/usr/bin/find");
  EXPECT_THAT(pb.mounts().ResolvePath("/usr/bin/find"), IsOk());
  EXPECT_THAT(pb.TryBuild(), IsOk());
}

TEST(PolicyBuilderTest, WrongTypeIgnored) {
  PolicyBuilder pb;
  pb.AddFileIfExists("/usr");  // This is a directory, not a file.
  ASSERT_THAT(pb.mounts().ResolvePath("/usr"),
              StatusIs(absl::StatusCode::kNotFound));
  pb.AddDirectoryIfExists("/etc/passwd");  // This is a file, not a directory.
  ASSERT_THAT(pb.mounts().ResolvePath("/etc/passwd"),
              StatusIs(absl::StatusCode::kNotFound));
  EXPECT_THAT(pb.TryBuild(), IsOk());
}

TEST(PolicyBuilderTest, ApisWithPathValidation) {
  // Fails because /usr is a directory, not a file.
  EXPECT_THAT(PolicyBuilder().AddFile("/usr").TryBuild(),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(PolicyBuilder().AddFileAt("/usr", "/input").TryBuild(),
              StatusIs(absl::StatusCode::kInvalidArgument));
  // Fails because /usr/bin/find is a file, not a directory.
  EXPECT_THAT(PolicyBuilder().AddDirectory("/usr/bin/find").TryBuild(),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(
      PolicyBuilder().AddDirectoryAt("/usr/bin/find", "/input").TryBuild(),
      StatusIs(absl::StatusCode::kInvalidArgument));
  const std::initializer_list<absl::string_view> kInvalidPathTestCases = {
      "",
      // Fails because we reject paths starting with '..'
      "..", "..a", "../a",
      // Fails because is not absolute
      "a", "a/b", "a/b/c",
      // Fails because '..' in path
      "/a/b/c/../d",
      // Fails because '.' in path
      "/a/b/c/./d",
      // Fails because '//' in path
      "/a/b/c//d",
      // Fails because path ends with '/'
      "/a/b/c/d/",
  };
  for (absl::string_view path : kInvalidPathTestCases) {
    absl::StatusCode status = absl::StatusCode::kInvalidArgument;
    EXPECT_THAT(PolicyBuilder().AddFile(path).TryBuild(), StatusIs(status));
    EXPECT_THAT(PolicyBuilder().AddFileAt(path, "/input").TryBuild(),
                StatusIs(status));
    EXPECT_THAT(PolicyBuilder().AddDirectory(path).TryBuild(),
                StatusIs(status));
    EXPECT_THAT(PolicyBuilder().AddDirectoryAt(path, "/input").TryBuild(),
                StatusIs(status));
  }

  // Succeeds because it attempts to mount a file
  EXPECT_THAT(PolicyBuilder().AddFile("/usr/bin/find").TryBuild(), IsOk());
  EXPECT_THAT(PolicyBuilder().AddFileAt("/usr/bin/find", "/input").TryBuild(),
              IsOk());

  // Fails because it attempts to mount to '/' inside
  EXPECT_THAT(PolicyBuilder().AddFile("/").TryBuild(),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(PolicyBuilder().AddDirectory("/").TryBuild(),
              StatusIs(absl::StatusCode::kInternal));

  // Succeeds because it attempts to mount to '/' inside
  EXPECT_THAT(PolicyBuilder().AddDirectoryAt("/usr", "/input").TryBuild(),
              IsOk());
}

TEST(PolicyBuilderTest, AddIfExists) {
  EXPECT_THAT(PolicyBuilder().AddFile("/nonexistent_file").TryBuild(),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(PolicyBuilder().AddFileIfExists("/nonexistent_file").TryBuild(),
              IsOk());
  EXPECT_THAT(PolicyBuilder().AddDirectory("/nonexistent_dir").TryBuild(),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(
      PolicyBuilder().AddDirectoryIfExists("/nonexistent_dir").TryBuild(),
      IsOk());
}

TEST(PolicyBuilderTest, TestAnchorPathAbsolute) {
  const std::initializer_list<
      std::tuple<absl::string_view, absl::string_view, std::string>>
      kTestCases = {
          // relative_path is empty:
          {"", "/base", ""},  // Error: relative path is empty
          {"", "", ""},       // Error: relative path is empty

          // relative_path is absolute:
          {"/a/b/c/d", "/base", "/a/b/c/d"},
          {"/a/../../../../../etc/passwd", "/base",
           "/a/../../../../../etc/passwd"},
          {"/a/b/c/d", "base", "/a/b/c/d"},
          {"/a/b/c/d", "", "/a/b/c/d"},

          // base is absolute:
          {"a/b/c/d", "/base", "/base/a/b/c/d"},
          {"a/b/c/d/", "/base", "/base/a/b/c/d"},
          {"a/b/c//d", "/base", "/base/a/b/c/d"},
          {"a/b/../d/", "/base", "/base/a/d"},
          {"a/./b/c/", "/base", "/base/a/b/c"},
          {"./a/b/c/", "/base", "/base/a/b/c"},
          {"..foobar", "/base", "/base/..foobar"},
          {"a/b/c/d", "/base/../foo/bar",
           "/foo/bar/a/b/c/d"},         // Not an error because base is trusted.
          {"a/../../d/", "/base", ""},  // Error: can't guarantee anchor
          {"../a/b/c/", "/base", ""},   // Error: can't guarantee anchor
          {"..", "/base", ""},          // Error: can't guarantee anchor

          // base path is empty:
          {"a/b/c", "", fileops::GetCWD() + "/a/b/c"},
          {"a/../../../../c", "", ""},  // Error: can't guarantee anchor

          // base is relative:
          {"a/b/c/d", "base", fileops::GetCWD() + "/base/a/b/c/d"},
          {"a/b/c/d/", "base", fileops::GetCWD() + "/base/a/b/c/d"},
          {"a/b/c//d", "base", fileops::GetCWD() + "/base/a/b/c/d"},
          {"a/b/../d/", "base", fileops::GetCWD() + "/base/a/d"},
          {"a/./b/c/", "base", fileops::GetCWD() + "/base/a/b/c"},
          {"./a/b/c/", "base", fileops::GetCWD() + "/base/a/b/c"},
          {"..foobar", "base", fileops::GetCWD() + "/base/..foobar"},
          {"a/../../d/", "base", ""},  // Error: can't guarantee anchor
          {"../a/b/c/", "base", ""},   // Error: can't guarantee anchor
          {"..", "base", ""},          // Error: can't guarantee anchor
          {"a/b/c", ".base/foo/", fileops::GetCWD() + "/.base/foo/a/b/c"},
          {"a/b/c", "./base/foo", fileops::GetCWD() + "/base/foo/a/b/c"},
          {"a/b/c", "base/foo/../bar", fileops::GetCWD() + "/base/bar/a/b/c"},
          {"a/b/c", "base/foo//bar/",
           fileops::GetCWD() + "/base/foo/bar/a/b/c"},
          {"a/b/c", "..base/foo", fileops::GetCWD() + "/..base/foo/a/b/c"},
          {"a/b/c", "../base/foo",
           sapi::file::CleanPath(fileops::GetCWD() + "/../base/foo/a/b/c")},
          {"a/b/c", "..",
           sapi::file::CleanPath(fileops::GetCWD() + "/../a/b/c")},
      };
  for (auto const& [path, base, result] : kTestCases) {
    EXPECT_THAT(PolicyBuilder::AnchorPathAbsolute(path, base), StrEq(result));
  }
}

TEST(PolicyBuilderTest, TestCanOnlyBuildOnce) {
  PolicyBuilder b;
  ASSERT_THAT(b.TryBuild(), IsOk());
  EXPECT_THAT(b.TryBuild(), StatusIs(absl::StatusCode::kFailedPrecondition,
                                     "Can only build policy once."));
}

TEST(PolicyBuilderTest, TestIsCopyable) {
  PolicyBuilder builder;
  builder.AllowSyscall(__NR_getpid);

  PolicyBuilder copy = builder;
  ASSERT_EQ(PolicyBuilderPeer(&copy).policy_size(),
            PolicyBuilderPeer(&builder).policy_size());

  // Both can be built.
  EXPECT_THAT(builder.TryBuild(), IsOk());
  EXPECT_THAT(copy.TryBuild(), IsOk());
}

TEST(PolicyBuilderTest, CannotBypassBpf) {
  PolicyBuilder builder;
  builder.AddPolicyOnSyscall(__NR_bpf, {ALLOW})
      .BlockSyscallWithErrno(__NR_bpf, ENOENT);
  EXPECT_THAT(builder.TryBuild(), Not(IsOk()));
}

TEST(PolicyBuilderTest, AllowSafeBpf) {
  PolicyBuilder builder;
  builder.AllowSafeBpf();
  EXPECT_THAT(builder.TryBuild(), IsOk());
}

TEST(PolicyBuilderTest, CannotBypassAfterAllowSafeBpf) {
  PolicyBuilder builder;
  builder.AllowSafeBpf().AddPolicyOnSyscall(__NR_bpf, {ALLOW});
  EXPECT_THAT(builder.TryBuild(), Not(IsOk()));
}

TEST(PolicyBuilderTest, CannotBypassPtrace) {
  PolicyBuilder builder;
  builder.AddPolicyOnSyscall(__NR_ptrace, {ALLOW})
      .BlockSyscallWithErrno(__NR_ptrace, ENOENT);
  EXPECT_THAT(builder.TryBuild(), Not(IsOk()));
}

TEST(PolicyBuilderTest, AddPolicyOnSyscallsNoEmptyList) {
  PolicyBuilder builder;
  builder.AddPolicyOnSyscalls({}, {ALLOW});
  EXPECT_THAT(builder.TryBuild(), StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST(PolicyBuilderTest, AddPolicyOnSyscallsLongJumpSingleInstruction) {
  std::vector<uint32_t> nums(600);
  std::iota(nums.begin(), nums.end(), 1000);

  PolicyBuilder builder;
  builder.AddPolicyOnSyscalls(nums, {ERRNO(EPERM)})
      .DefaultAction(AllowAllSyscalls());
  auto policy_result = builder.TryBuild();
  ASSERT_THAT(policy_result, IsOk());
  std::vector<sock_filter> prog =
      (*policy_result)
          ->GetPolicy(/*user_notif=*/false,
                      /*enable_sandboxing_pre_execve=*/false);

  for (uint32_t nr : nums) {
    struct seccomp_data data = {};
    data.arch = Syscall::GetHostAuditArch();
    data.nr = static_cast<int>(nr);
    EXPECT_THAT(bpf::Evaluate(prog, data),
                IsOkAndHolds(Eq(SECCOMP_RET_ERRNO | EPERM)))
        << "for syscall " << nr;
  }

  for (uint32_t nr : {999U, 1600U}) {
    struct seccomp_data data = {};
    data.arch = Syscall::GetHostAuditArch();
    data.nr = static_cast<int>(nr);
    EXPECT_THAT(bpf::Evaluate(prog, data), IsOkAndHolds(Eq(SECCOMP_RET_ALLOW)))
        << "for non-matching syscall " << nr;
  }
}

TEST(PolicyBuilderTest, AddPolicyOnSyscallJumpOutOfBounds) {
  PolicyBuilder builder;
  builder.AddPolicyOnSyscall(__NR_write,
                             {BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 1, 2, 0)});
  EXPECT_THAT(builder.TryBuild(), StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST(PolicyBuilderTest, TestAllowLlvmCoverage) {
  ASSERT_THAT(setenv("COVERAGE", "1", 0), Eq(0));
  ASSERT_THAT(setenv("COVERAGE_DIR", "/tmp", 0), Eq(0));
  PolicyBuilder builder;
  builder.AllowLlvmCoverage();
  EXPECT_THAT(builder.TryBuild(), IsOk());
  ASSERT_THAT(unsetenv("COVERAGE"), Eq(0));
  ASSERT_THAT(unsetenv("COVERAGE_DIR"), Eq(0));
}

TEST(PolicyBuilderTest, TestAllowLlvmCoverageWithoutCoverageDir) {
  ASSERT_THAT(setenv("COVERAGE", "1", 0), Eq(0));
  PolicyBuilder builder;
  builder.AllowLlvmCoverage();
  EXPECT_THAT(builder.TryBuild(), IsOk());
  ASSERT_THAT(unsetenv("COVERAGE"), Eq(0));
}

TEST(PolicyBuilderTest, EnableLandlockWithNetworkProxySucceeds) {
  PolicyBuilder builder;
  builder.EnableLandlock(sandbox2::EnableLandlock())
      .AddNetworkProxyHandlerPolicy(/*filter_unix_sockets=*/true);
  auto policy_result = builder.TryBuild();
  ASSERT_THAT(policy_result, IsOk());
  auto policy = std::move(*policy_result);
  ASSERT_TRUE(policy->GetNamespace().has_value());
  EXPECT_TRUE(policy->GetNamespace()->use_landlock());
}

TEST(PolicyBuilderTest, EnableLandlockWithUnrestrictedNetworkingSucceeds) {
  PolicyBuilder builder;
  builder.EnableLandlock(sandbox2::EnableLandlock())
      .Allow(sandbox2::UnrestrictedNetworking());
  auto policy_result = builder.TryBuild();
  ASSERT_THAT(policy_result, IsOk());
  auto policy = std::move(*policy_result);
  ASSERT_TRUE(policy->GetNamespace().has_value());
  EXPECT_TRUE(policy->GetNamespace()->use_landlock());
}

TEST(PolicyBuilderTest,
     EnableLandlockWithoutProxyOrUnrestrictedNetworkingRejectsOnAbiV8) {
  PolicyBuilder builder;
  PolicyBuilderPeer(&builder).SetLandlockAbiVersion(8);
  builder.EnableLandlock(sandbox2::EnableLandlock());
  EXPECT_THAT(builder.TryBuild(),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("Cannot use Landlock mode without either "
                                 "UnrestrictedNetworking or a NetworkProxy")));
}

TEST(PolicyBuilderTest,
     EnableLandlockWithoutProxyOrUnrestrictedNetworkingSucceedsOnAbiV9AndV10) {
  for (int abi_version : {9, 10}) {
    PolicyBuilder builder;
    PolicyBuilderPeer(&builder).SetLandlockAbiVersion(abi_version);
    builder.EnableLandlock(sandbox2::EnableLandlock());
    auto policy_result = builder.TryBuild();
    ASSERT_THAT(policy_result, IsOk());
    auto policy = std::move(*policy_result);
    ASSERT_TRUE(policy->GetNamespace().has_value());
    EXPECT_TRUE(policy->GetNamespace()->use_landlock());
    if (abi_version >= 10) {
      EXPECT_EQ(policy->GetNamespace()->netns_config(),
                NETNS_MODE_SHARED_PER_FORKSERVER);
      EXPECT_EQ(policy->GetNamespace()->clone_flags() & CLONE_NEWNET, 0);
    } else {
      EXPECT_EQ(policy->GetNamespace()->netns_config(),
                NETNS_MODE_PER_SANDBOXEE);
      EXPECT_NE(policy->GetNamespace()->clone_flags() & CLONE_NEWNET, 0);
    }
  }
}

TEST(PolicyBuilderTest, EnableLandlockWithUnixSocketAndNetworkProxySucceeds) {
  PolicyBuilder builder;
  builder.EnableLandlock(sandbox2::EnableLandlock())
      .AddNetworkProxyHandlerPolicy(/*filter_unix_sockets=*/true)
      .AllowUnixSocket("/tmp/test.sock");
  EXPECT_THAT(builder.TryBuild(), IsOk());
}

TEST(PolicyBuilderTest,
     EnableLandlockWithNetworkProxyWithoutUnixSocketFilteringFailsOnAbiV8) {
  PolicyBuilder builder;
  PolicyBuilderPeer(&builder).SetLandlockAbiVersion(8);
  builder.EnableLandlock(sandbox2::EnableLandlock())
      .AddNetworkProxyHandlerPolicy(/*filter_unix_sockets=*/false);
  EXPECT_THAT(builder.TryBuild(),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("UNIX socket filtering enabled")));
}

TEST(PolicyBuilderTest,
     EnableLandlockAllowUnixSocketWithoutUnixFilterFailsOnAbiV8) {
  PolicyBuilder builder;
  PolicyBuilderPeer(&builder).SetLandlockAbiVersion(8);
  builder.EnableLandlock(sandbox2::EnableLandlock())
      .AddNetworkProxyHandlerPolicy(/*filter_unix_sockets=*/false)
      .AllowUnixSocket("/tmp/test.sock");
  EXPECT_THAT(builder.TryBuild(),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("UNIX socket filtering enabled")));
}

TEST(PolicyBuilderTest,
     EnableLandlockWithManualNetworkProxyPolicyFailsOnAbiV8) {
  PolicyBuilder builder;
  PolicyBuilderPeer(&builder).SetLandlockAbiVersion(8);
  builder.EnableLandlock(sandbox2::EnableLandlock())
      .AllowSyscall(__NR_connect)
      .AddNetworkProxyPolicy(/*filter_unix_sockets=*/true);
  EXPECT_THAT(builder.TryBuild(),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("AddNetworkProxyHandlerPolicy")));
}

TEST(PolicyBuilderTest, AddNetworkProxyHandlerPolicyAfterCustomConnectFails) {
  PolicyBuilder builder;
  builder.AddPolicyOnSyscall(__NR_connect, {ALLOW})
      .AddNetworkProxyHandlerPolicy(/*filter_unix_sockets=*/true);
  EXPECT_THAT(builder.TryBuild(),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("AddNetworkProxyHandlerPolicy cannot be used "
                                 "after __NR_connect")));
}

TEST(PolicyBuilderTest,
     AddNetworkProxyPolicyWithUnixFilterAfterAllowSocketFails) {
  PolicyBuilder builder;
  builder.AllowSyscall(__NR_socket)
      .AddNetworkProxyPolicy(/*filter_unix_sockets=*/true);
  EXPECT_THAT(builder.TryBuild(),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("after __NR_socket")));
}

TEST(PolicyBuilderTest,
     AddNetworkProxyHandlerPolicyWithUnixFilterAfterCustomSocketFails) {
  PolicyBuilder builder;
  builder.AddPolicyOnSyscall(__NR_socket, {ALLOW})
      .AddNetworkProxyHandlerPolicy(/*filter_unix_sockets=*/true);
  EXPECT_THAT(builder.TryBuild(),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("after __NR_socket")));
}

TEST(PolicyBuilderTest,
     AddNetworkProxyPolicyWithoutUnixFilterAfterAllowSocketSucceeds) {
  PolicyBuilder builder;
  builder.AllowSyscall(__NR_socket)
      .AddNetworkProxyPolicy(/*filter_unix_sockets=*/false);
  EXPECT_THAT(builder.TryBuild(), IsOk());
}

TEST(PolicyBuilderTest, AddNetworkProxyPolicyWithUnixFilterSocketpairOrdering) {
  {
    PolicyBuilder builder;
    builder.AllowSyscall(__NR_socketpair)
        .AddNetworkProxyPolicy(/*filter_unix_sockets=*/true);
    EXPECT_THAT(builder.TryBuild(),
                StatusIs(absl::StatusCode::kFailedPrecondition,
                         HasSubstr("after __NR_socket or __NR_socketpair")));
  }
  {
    PolicyBuilder builder;
    builder.AddPolicyOnSyscall(__NR_socketpair, {ALLOW})
        .AddNetworkProxyHandlerPolicy(/*filter_unix_sockets=*/true);
    EXPECT_THAT(builder.TryBuild(),
                StatusIs(absl::StatusCode::kFailedPrecondition,
                         HasSubstr("after __NR_socket or __NR_socketpair")));
  }
  {
    PolicyBuilder builder;
    builder.AllowSyscall(__NR_socketpair)
        .AddNetworkProxyPolicy(/*filter_unix_sockets=*/false);
    EXPECT_THAT(builder.TryBuild(), IsOk());
  }
  {
    PolicyBuilder builder;
    PolicyBuilderPeer(&builder).SetLandlockAbiVersion(8);
    builder.EnableLandlock(sandbox2::EnableLandlock())
        .AddNetworkProxyHandlerPolicy(/*filter_unix_sockets=*/true)
        .AllowSyscall(__NR_socketpair);
    EXPECT_THAT(builder.TryBuild(), IsOk());
  }
}

TEST(PolicyBuilderTest,
     EnableLandlockNetworkProxyWithoutUnixFilterSucceedsOnAbiV9AndV10) {
  for (int abi_version : {9, 10}) {
    PolicyBuilder builder;
    PolicyBuilderPeer(&builder).SetLandlockAbiVersion(abi_version);
    builder.EnableLandlock(sandbox2::EnableLandlock())
        .AddNetworkProxyHandlerPolicy(/*filter_unix_sockets=*/false);
    EXPECT_THAT(builder.TryBuild(), IsOk());
  }
}

TEST(PolicyBuilderTest, EnableLandlockDefaultMatchesHostKernelAbi) {
  PolicyBuilder builder;
  builder.EnableLandlock(sandbox2::EnableLandlock());
  if (GetLandlockAbiVersion() >= 9) {
    EXPECT_THAT(builder.TryBuild(), IsOk());
  } else {
    EXPECT_THAT(
        builder.TryBuild(),
        StatusIs(absl::StatusCode::kFailedPrecondition,
                 HasSubstr("Cannot use Landlock mode without either "
                           "UnrestrictedNetworking or a NetworkProxy")));
  }
}

TEST(PolicyBuilderTest, ConflictingTmpFsMount) {
  PolicyBuilder builder;
  builder.AddDirectory("/tmp").AddTmpfs("/tmp",
                                        /*size=*/4ULL << 20 /* 4 MiB */);
  EXPECT_THAT(builder.TryBuild(), Not(IsOk()));
}

TEST(PolicyBuilderTest, DisablingNamespacesRejectedWhenNamespacesRequired) {
  PolicyBuilder builder;
  builder.AddDirectory("/bin").DisableNamespaces(NamespacesToken());
  EXPECT_THAT(builder.TryBuild(), Not(IsOk()));
}

TEST(PolicyBuilderTest, AddingDirectoryAfterDisablingNamespacesRejected) {
  PolicyBuilder builder;
  builder.DisableNamespaces(NamespacesToken()).AddDirectory("/bin");
  EXPECT_THAT(builder.TryBuild(), Not(IsOk()));
}

TEST(PolicyBuilderTest, OverlongUserPolicy) {
  PolicyBuilder builder;
  std::vector<sock_filter> filter(60000,
                                  BPF_STMT(BPF_ALU | BPF_ADD | BPF_K, 0));
  builder.AddPolicyOnSyscall(__NR_write, filter);
  EXPECT_THAT(builder.TryBuild(), Not(IsOk()));
}

TEST(PolicyBuilderTest, AllowMountPropagation) {
  PolicyBuilder builder;
  EXPECT_FALSE(builder.mounts().GetMountSpecs().allow_mount_propagation());
  builder.Allow(MountPropagation());
  EXPECT_TRUE(builder.mounts().GetMountSpecs().allow_mount_propagation());
  auto policy_result = builder.TryBuild();
  ASSERT_THAT(policy_result, IsOk());
  auto policy = std::move(*policy_result);
  ASSERT_TRUE(policy->GetNamespace().has_value());
  EXPECT_TRUE(policy->GetNamespace()
                  ->mounts()
                  .GetMountSpecs()
                  .allow_mount_propagation());
}

TEST(PolicyBuilderTest, AllowMountPropagationForDirectory) {
  PolicyBuilder builder;
  builder.AddDirectory("/bin")
      .AddDirectoryAt("/usr", "/inside/usr")
      .Allow(MountPropagation(), "/inside/usr");
  auto policy_result = builder.TryBuild();
  ASSERT_THAT(policy_result, IsOk());
  auto policy = std::move(*policy_result);
  ASSERT_TRUE(policy->GetNamespace().has_value());
  const Mounts& mounts = policy->GetNamespace()->mounts();
  EXPECT_FALSE(mounts.GetMountSpecs().allow_mount_propagation());
  const MountTree& mount_tree = mounts.GetMountTree();
  ASSERT_TRUE(mount_tree.entries().contains("bin"));
  EXPECT_FALSE(mount_tree.entries()
                   .at("bin")
                   .node()
                   .dir_node()
                   .allow_mount_propagation());
  ASSERT_TRUE(mount_tree.entries().contains("inside"));
  ASSERT_TRUE(mount_tree.entries().at("inside").entries().contains("usr"));
  EXPECT_TRUE(mount_tree.entries()
                  .at("inside")
                  .entries()
                  .at("usr")
                  .node()
                  .dir_node()
                  .allow_mount_propagation());
}

TEST(PolicyBuilderTest, AllowMountPropagationNonExistentPathFails) {
  PolicyBuilder builder;
  builder.Allow(MountPropagation(), "/nonexistent");
  EXPECT_THAT(builder.TryBuild(),
              StatusIs(absl::StatusCode::kNotFound,
                       HasSubstr("Path does not exist in mounts")));
}

TEST(PolicyBuilderTest, AllowMountPropagationNonDirectoryFails) {
  EXPECT_THAT(PolicyBuilder()
                  .AddFile("/usr/bin/find")
                  .Allow(MountPropagation(), "/usr/bin/find")
                  .TryBuild(),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("Path is not a directory")));
  EXPECT_THAT(PolicyBuilder()
                  .AddFile("/usr/bin/find")
                  .Allow(MountPropagation(), "/usr")
                  .TryBuild(),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("Path is not a directory")));
  EXPECT_THAT(PolicyBuilder()
                  .AddTmpfs("/tmp", /*size=*/4ULL << 20 /* 4 MiB */)
                  .Allow(MountPropagation(), "/tmp")
                  .TryBuild(),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("Path is not a directory")));
}

TEST(PolicyBuilderTest, AllowWriteExecutable) {
  PolicyBuilder builder;
  EXPECT_FALSE(builder.mounts().GetMountSpecs().allow_write_executable());
  builder.Allow(WriteExecutable());
  EXPECT_TRUE(builder.mounts().GetMountSpecs().allow_write_executable());
  auto policy_result = builder.TryBuild();
  ASSERT_THAT(policy_result, IsOk());
  auto policy = std::move(*policy_result);
  ASSERT_TRUE(policy->GetNamespace().has_value());
  EXPECT_TRUE(policy->GetNamespace()
                  ->mounts()
                  .GetMountSpecs()
                  .allow_write_executable());
}

TEST(PolicyBuilder, HostnameFailsWithUnrestrictedNetworking) {
  PolicyBuilder builder;
  builder.SetHostname("test_hostname")
      .Allow(sandbox2::UnrestrictedNetworking());
  EXPECT_THAT(builder.TryBuild(),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("Cannot set hostname without network "
                                 "namespaces")));
}

TEST(PolicyBuilder, AddingProcSelfFails) {
  EXPECT_THAT(PolicyBuilder().AddDirectory("/proc/self").TryBuild(),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("Cannot add /proc/self")));
  EXPECT_THAT(PolicyBuilder().AddFile("/proc/self/status").TryBuild(),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("Cannot add /proc/self")));
}

TEST(PolicyBuilderTest, AllowTcMallocMounts) {
  PolicyBuilder pb;
  pb.AllowTcMalloc();
  EXPECT_THAT(pb.mounts().ResolvePath("/proc"), IsOk());
  EXPECT_THAT(pb.mounts().ResolvePath("/sys/devices/system/cpu"), IsOk());
  if (fileops::Exists("/sys/devices/system/node", /*fully_resolve=*/false)) {
    EXPECT_THAT(pb.mounts().ResolvePath("/sys/devices/system/node"), IsOk());
  }
  EXPECT_THAT(pb.TryBuild(), IsOk());
}

}  // namespace
}  // namespace sandbox2
