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

#include "sandboxed_api/sandbox2/namespace.h"  // IWYU pragma: keep

#include <asm-generic/unistd.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <initializer_list>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/log/check.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "sandboxed_api/sandbox2/allowlists/all_syscalls.h"
#include "sandboxed_api/sandbox2/allowlists/map_exec.h"
#include "sandboxed_api/sandbox2/allowlists/mount_propagation.h"
#include "sandboxed_api/sandbox2/allowlists/namespaces.h"
#include "sandboxed_api/sandbox2/allowlists/shared_ipc_namespace.h"
#include "sandboxed_api/sandbox2/allowlists/unrestricted_networking.h"
#include "sandboxed_api/sandbox2/allowlists/write_executable.h"
#include "sandboxed_api/sandbox2/comms.h"
#include "sandboxed_api/sandbox2/executor.h"
#include "sandboxed_api/sandbox2/policy.h"
#include "sandboxed_api/sandbox2/policybuilder.h"
#include "sandboxed_api/sandbox2/result.h"
#include "sandboxed_api/sandbox2/sandbox2.h"
#include "sandboxed_api/testing.h"
#include "sandboxed_api/util/fileops.h"
#include "sandboxed_api/util/temp_file.h"

namespace sandbox2 {
namespace {

namespace file_util = ::sapi::file_util;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::sapi::CreateDefaultPermissiveTestPolicy;
using ::sapi::CreateNamedTempFile;
using ::sapi::CreateTempDir;
using ::sapi::GetTestSourcePath;
using ::sapi::GetTestTempPath;
using ::testing::AllOf;
using ::testing::AnyOfArray;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Gt;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Matcher;
using ::testing::Ne;
using ::testing::SizeIs;
using ::testing::StartsWith;
using ::testing::StrEq;

std::string GetTestcaseBinPath(absl::string_view bin_name) {
  return GetTestSourcePath(absl::StrCat("sandbox2/testcases/", bin_name));
}

std::vector<std::string> RunSandboxeeWithArgsAndPolicy(
    const std::string& bin_path, std::initializer_list<std::string> args,
    std::unique_ptr<Policy> policy = nullptr) {
  if (!policy) {
    policy = CreateDefaultPermissiveTestPolicy(bin_path).BuildOrDie();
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

TEST(NamespaceTest, FileNamespaceWorks) {
  // Mount /binary_path RO and check that it exists and is readable.
  // /etc/passwd should not exist.

  const std::string path = GetTestcaseBinPath("namespace");
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy, CreateDefaultPermissiveTestPolicy(path)
                                             .AddFileAt(path, "/binary_path")
                                             .TryBuild());
  std::vector<std::string> result = RunSandboxeeWithArgsAndPolicy(
      path, {path, "0", "/binary_path", "/etc/passwd"}, std::move(policy));
  EXPECT_THAT(result, ElementsAre("/binary_path"));
}

TEST(NamespaceTest, ReadOnlyIsRespected) {
  // Mount temporary file as RO and check that it actually is RO.
  auto [name, fd] = CreateNamedTempFile(GetTestTempPath("temp_file")).value();
  file_util::fileops::FDCloser temp_closer(fd);

  const std::string path = GetTestcaseBinPath("namespace");
  {
    SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                              CreateDefaultPermissiveTestPolicy(path)
                                  .AddFileAt(name, "/temp_file")
                                  .TryBuild());
    // Check that it is readable
    std::vector<std::string> result = RunSandboxeeWithArgsAndPolicy(
        path, {path, "0", "/temp_file"}, std::move(policy));
    EXPECT_THAT(result, ElementsAre("/temp_file"));
  }
  {
    SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                              CreateDefaultPermissiveTestPolicy(path)
                                  .AddFileAt(name, "/temp_file")
                                  .TryBuild());
    // Now check that it is not writeable
    std::vector<std::string> result = RunSandboxeeWithArgsAndPolicy(
        path, {path, "1", "/temp_file"}, std::move(policy));
    EXPECT_THAT(result, IsEmpty());
  }
}

TEST(NamespaceTest, ReadOnlyDirectoryAppliesToSubmounts) {
  // Directories are bind mounted recursively, so mounts below /dev (e.g. the
  // world-writable /dev/shm) become visible below /ro_dev. They must be
  // read-only as well.
  const std::string path = GetTestcaseBinPath("namespace");
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy, CreateDefaultPermissiveTestPolicy(path)
                                             .AddDirectory("/proc")
                                             .AddDirectoryAt("/dev", "/ro_dev")
                                             .TryBuild());
  std::vector<std::string> result = RunSandboxeeWithArgsAndPolicy(
      path, {path, "10", "/proc/self/mountinfo"}, std::move(policy));
  ASSERT_THAT(result, SizeIs(1));

  int num_submounts = 0;
  for (absl::string_view line :
       absl::StrSplit(result[0], '\n', absl::SkipEmpty())) {
    std::vector<absl::string_view> fields =
        absl::StrSplit(line, ' ', absl::SkipEmpty());
    ASSERT_THAT(fields, SizeIs(Gt(5)));
    const absl::string_view mount_point = fields[4];
    if (mount_point != "/ro_dev" &&
        !absl::StartsWith(mount_point, "/ro_dev/")) {
      continue;
    }
    if (mount_point != "/ro_dev") {
      ++num_submounts;
    }
    std::vector<absl::string_view> options = absl::StrSplit(fields[5], ',');
    EXPECT_THAT(options, Contains("ro")) << line;
  }
  if (num_submounts == 0) {
    GTEST_SKIP() << "/dev has no submounts on this host";
  }
}

TEST(NamespaceTest, UserNamespaceWorks) {
  const std::string path = GetTestcaseBinPath("namespace");

  // Check that getpid() returns 2 (which is the case inside pid NS).
  {
    std::vector<std::string> result =
        RunSandboxeeWithArgsAndPolicy(path, {path, "2"});
    EXPECT_THAT(result, ElementsAre("2"));
  }

  // Validate that getpid() does not return 2 when outside of a pid NS.
  {
    std::vector<std::string> result = RunSandboxeeWithArgsAndPolicy(
        path, {path, "2"},
        PolicyBuilder()
            .DisableNamespaces(NamespacesToken())
            .DefaultAction(AllowAllSyscalls())  // Do not restrict syscalls
            .Allow(MapExec())
            .BuildOrDie());
    EXPECT_THAT(result, ElementsAre(Ne("2")));
  }
}

TEST(NamespaceTest, UserNamespaceIDMapWritten) {
  // Check that the idmap is initialized before the sandbox application is
  // started.
  const std::string path = GetTestcaseBinPath("namespace");
  {
    std::vector<std::string> result =
        RunSandboxeeWithArgsAndPolicy(path, {path, "3", "1000", "1000"});
    EXPECT_THAT(result, ElementsAre("1000", "1000"));
  }

  // Check that the uid/gid is the same when not using namespaces.
  {
    std::vector<std::string> result = RunSandboxeeWithArgsAndPolicy(
        path, {path, "3"},
        PolicyBuilder()
            .DisableNamespaces(NamespacesToken())
            .DefaultAction(AllowAllSyscalls())  // Do not restrict syscalls
            .Allow(MapExec())
            .BuildOrDie());
    EXPECT_THAT(result,
                ElementsAre(absl::StrCat(getuid()), absl::StrCat(getgid())));
  }
}

TEST(NamespaceTest, RootReadOnly) {
  // Mount rw tmpfs at /tmp and check it is RW.
  // Check also that / is RO.
  const std::string path = GetTestcaseBinPath("namespace");
  SAPI_ASSERT_OK_AND_ASSIGN(
      auto policy, CreateDefaultPermissiveTestPolicy(path)
                       .AddTmpfs("/tmp", /*size=*/4ULL << 20 /* 4 MiB */)
                       .TryBuild());
  std::vector<std::string> result = RunSandboxeeWithArgsAndPolicy(
      path, {path, "4", "/tmp/testfile", "/testfile"}, std::move(policy));
  EXPECT_THAT(result, ElementsAre("/tmp/testfile"));
}

TEST(NamespaceTest, RootWritable) {
  // Mount root rw and check it
  const std::string path = GetTestcaseBinPath("namespace");
  SAPI_ASSERT_OK_AND_ASSIGN(
      auto policy,
      CreateDefaultPermissiveTestPolicy(path).SetRootWritable().TryBuild());
  std::vector<std::string> result = RunSandboxeeWithArgsAndPolicy(
      path, {path, "4", "/testfile"}, std::move(policy));
  EXPECT_THAT(result, ElementsAre("/testfile"));
}

TEST(NamespaceTest, HostnameNone) {
  const std::string path = GetTestcaseBinPath("namespace");
  std::vector<std::string> result = RunSandboxeeWithArgsAndPolicy(
      path, {path, "7"},
      PolicyBuilder()
          .DisableNamespaces(NamespacesToken())
          .DefaultAction(AllowAllSyscalls())  // Do not restrict syscalls
          .Allow(MapExec())
          .BuildOrDie());
  EXPECT_THAT(result, ElementsAre(Ne("sandbox2")));
}

TEST(NamespaceTest, HostnameDefault) {
  const std::string path = GetTestcaseBinPath("namespace");
  std::vector<std::string> result =
      RunSandboxeeWithArgsAndPolicy(path, {path, "7"});
  EXPECT_THAT(result, ElementsAre("sandbox2"));
}

TEST(NamespaceTest, HostnameConfigured) {
  const std::string path = GetTestcaseBinPath("namespace");
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy, CreateDefaultPermissiveTestPolicy(path)
                                             .SetHostname("configured")
                                             .TryBuild());
  std::vector<std::string> result =
      RunSandboxeeWithArgsAndPolicy(path, {path, "7"}, std::move(policy));
  EXPECT_THAT(result, ElementsAre("configured"));
}

TEST(NamespaceTest, TestInterfacesNoNetwork) {
  const std::string path = GetTestcaseBinPath("namespace");
  std::vector<std::string> result =
      RunSandboxeeWithArgsAndPolicy(path, {path, "5"});
  // Only loopback network interface 'lo'.
  EXPECT_THAT(result, ElementsAre("lo"));
}

TEST(NamespaceTest, TestInterfacesWithNetwork) {
  const std::string path = GetTestcaseBinPath("namespace");
  SAPI_ASSERT_OK_AND_ASSIGN(auto policy, CreateDefaultPermissiveTestPolicy(path)
                                             .Allow(UnrestrictedNetworking())
                                             .TryBuild());

  std::vector<std::string> result =
      RunSandboxeeWithArgsAndPolicy(path, {path, "5"}, std::move(policy));
  // Loopback network interface 'lo' and more.
  EXPECT_THAT(result, Contains("lo"));
  EXPECT_THAT(result, SizeIs(Gt(1)));
}

TEST(NamespaceTest, TestNetNsModeForkServerShared) {
  constexpr uint32_t kReadlink[] = {
#ifdef __NR_readlink
      __NR_readlink,
#endif
      __NR_readlinkat};

  std::unique_ptr<sandbox2::Policy> policy;
  const std::string path = GetTestcaseBinPath("namespace");
  std::initializer_list<std::string> args = {path, "8"};

  // Sandbox2 run without a ForkServer shared net_ns
  SAPI_ASSERT_OK_AND_ASSIGN(policy, CreateDefaultPermissiveTestPolicy(path)
                                        .AllowSyscalls(kReadlink)
                                        .AddDirectory("/proc")
                                        .TryBuild());
  std::vector<std::string> result_individual_netns_run =
      RunSandboxeeWithArgsAndPolicy(path, args, std::move(policy));
  EXPECT_THAT(result_individual_netns_run, SizeIs(1));

  // Two Sandbox2 runs with a ForkServer shared net_ns
  SAPI_ASSERT_OK_AND_ASSIGN(policy, CreateDefaultPermissiveTestPolicy(path)
                                        .AllowSyscalls(kReadlink)
                                        .AddDirectory("/proc")
                                        .UseForkServerSharedNetNs()
                                        .TryBuild());
  std::vector<std::string> result_one =
      RunSandboxeeWithArgsAndPolicy(path, args, std::move(policy));
  EXPECT_THAT(result_one.size(), Eq(1));

  SAPI_ASSERT_OK_AND_ASSIGN(policy, CreateDefaultPermissiveTestPolicy(path)
                                        .AllowSyscalls(kReadlink)
                                        .AddDirectory("/proc")
                                        .UseForkServerSharedNetNs()
                                        .TryBuild());
  std::vector<std::string> result_two =
      RunSandboxeeWithArgsAndPolicy(path, args, std::move(policy));
  EXPECT_THAT(result_two.size(), Eq(1));

  EXPECT_THAT(result_one, Eq(result_two));
  EXPECT_THAT(result_one, Ne(result_individual_netns_run));
  EXPECT_THAT(result_two, Ne(result_individual_netns_run));
}

TEST(NamespaceTest, TestSharedIpcNs) {
  constexpr uint32_t kReadlink[] = {
#ifdef __NR_readlink
      __NR_readlink,
#endif
      __NR_readlinkat};

  std::unique_ptr<sandbox2::Policy> policy;
  const std::string path = GetTestcaseBinPath("namespace");
  // Mode 15 reports /proc/self/ns/ipc, which is identical iff the sandboxees
  // share an IPC namespace.
  std::initializer_list<std::string> args = {path, "15"};

  auto get_result = [](Sandbox2& sandbox) {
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
    return entries;
  };

  // Without sharing, each sandboxee unshares its own IPC namespace.
  SAPI_ASSERT_OK_AND_ASSIGN(policy, CreateDefaultPermissiveTestPolicy(path)
                                        .AllowSyscalls(kReadlink)
                                        .AddDirectory("/proc")
                                        .TryBuild());
  Sandbox2 sbox_unshared_one(std::make_unique<Executor>(path, args),
                             std::move(policy));
  ASSERT_TRUE(sbox_unshared_one.RunAsync());
  std::vector<std::string> unshared_one = get_result(sbox_unshared_one);
  EXPECT_THAT(unshared_one, SizeIs(1));

  SAPI_ASSERT_OK_AND_ASSIGN(policy, CreateDefaultPermissiveTestPolicy(path)
                                        .AllowSyscalls(kReadlink)
                                        .AddDirectory("/proc")
                                        .TryBuild());
  Sandbox2 sbox_unshared_two(std::make_unique<Executor>(path, args),
                             std::move(policy));
  ASSERT_TRUE(sbox_unshared_two.RunAsync());
  std::vector<std::string> unshared_two = get_result(sbox_unshared_two);
  EXPECT_THAT(unshared_two, SizeIs(1));
  EXPECT_THAT(unshared_one, Ne(unshared_two));

  // With sharing, both join the forkserver's namespace.
  SAPI_ASSERT_OK_AND_ASSIGN(policy,
                            CreateDefaultPermissiveTestPolicy(path)
                                .AllowSyscalls(kReadlink)
                                .AddDirectory("/proc")
                                .UseSharedIpcNs(sandbox2::SharedIpcNamespace())
                                .TryBuild());
  Sandbox2 sbox_shared_one(std::make_unique<Executor>(path, args),
                           std::move(policy));
  ASSERT_TRUE(sbox_shared_one.RunAsync());
  std::vector<std::string> shared_one = get_result(sbox_shared_one);
  EXPECT_THAT(shared_one, SizeIs(1));

  SAPI_ASSERT_OK_AND_ASSIGN(policy,
                            CreateDefaultPermissiveTestPolicy(path)
                                .AllowSyscalls(kReadlink)
                                .AddDirectory("/proc")
                                .UseSharedIpcNs(sandbox2::SharedIpcNamespace())
                                .TryBuild());
  Sandbox2 sbox_shared_two(std::make_unique<Executor>(path, args),
                           std::move(policy));
  ASSERT_TRUE(sbox_shared_two.RunAsync());
  std::vector<std::string> shared_two = get_result(sbox_shared_two);
  EXPECT_THAT(shared_two, SizeIs(1));

  sbox_unshared_one.comms()->SendUint32(1);
  sbox_unshared_two.comms()->SendUint32(1);
  sbox_shared_one.comms()->SendUint32(1);
  sbox_shared_two.comms()->SendUint32(1);
  EXPECT_THAT(sbox_unshared_one.AwaitResult().final_status(), Eq(Result::OK));
  EXPECT_THAT(sbox_unshared_two.AwaitResult().final_status(), Eq(Result::OK));
  EXPECT_THAT(sbox_shared_one.AwaitResult().final_status(), Eq(Result::OK));
  EXPECT_THAT(sbox_shared_two.AwaitResult().final_status(), Eq(Result::OK));

  EXPECT_THAT(shared_one, Eq(shared_two));
  // Still isolated from the sandboxees that unshared their own.
  EXPECT_THAT(shared_one, Ne(unshared_one));
  EXPECT_THAT(shared_one, Ne(unshared_two));
}

TEST(NamespaceTest, TestIncompatibleNetNsModes) {
  const std::string path = GetTestcaseBinPath("namespace");
  auto policy = CreateDefaultPermissiveTestPolicy(path)
                    .Allow(UnrestrictedNetworking())
                    .UseForkServerSharedNetNs()
                    .TryBuild();
  EXPECT_THAT(policy.status(), StatusIs(absl::StatusCode::kFailedPrecondition));
}

TEST(NamespaceTest, TestFiles) {
  const std::string path = GetTestcaseBinPath("namespace");
  std::vector<std::string> result =
      RunSandboxeeWithArgsAndPolicy(path, {path, "6", "/"});

  std::vector<Matcher<std::string>> lib_paths = {
      StartsWith("/lib/"),  // Often a symlink -> /usr/lib
      StartsWith("/usr/lib/"),
      StartsWith("/lib64/"),  // Often a symlink -> /usr/lib64
      StartsWith("/usr/lib64/")};
  auto correct_lib_path_matcher =
      AllOf(HasSubstr(".so"), AnyOfArray(lib_paths));
  std::vector<Matcher<std::string>> matchers = {
      correct_lib_path_matcher,
      // Conditionally mapped if Tomoyo is active
      StrEq(absl::StrCat("/dev/fd/", Comms::kSandbox2TargetExecFD)),
      // System ldconfig cache
      StrEq("/etc/ld.so.cache"),
      // GRTE ldconfig cache
      StrEq("/usr/grte/v4/etc/ld.so.cache"),
      StrEq("/usr/grte/v5/etc/ld.so.cache"),
      // procfs and sysfs
      StartsWith("/proc"), StartsWith("/sys")};
  // Coverage DIR
  char* coverage_dir = getenv("COVERAGE_DIR");
  if (coverage_dir != nullptr) {
    matchers.push_back(StartsWith(coverage_dir));
  }
  for (const auto& file : result) {
    EXPECT_THAT(file, AnyOfArray(matchers));
  }
}

absl::StatusOr<bool> IsMountShared(absl::string_view mountinfo,
                                   absl::string_view mount_point) {
  for (absl::string_view line :
       absl::StrSplit(mountinfo, '\n', absl::SkipEmpty())) {
    std::vector<absl::string_view> fields =
        absl::StrSplit(line, ' ', absl::SkipEmpty());
    if (fields.size() < 7 || fields[4] != mount_point) {
      continue;
    }
    for (size_t i = 6; i < fields.size() && fields[i] != "-"; ++i) {
      if (absl::StartsWith(fields[i], "shared:")) {
        return true;
      }
    }
    return false;
  }
  return absl::NotFoundError(
      absl::StrCat("Mount point ", mount_point, " not found in mountinfo"));
}

TEST(NamespaceTest, MountPropagation) {
  const std::string path = GetTestcaseBinPath("namespace");
  SAPI_ASSERT_OK_AND_ASSIGN(std::string temp_dir_a,
                            CreateTempDir(GetTestTempPath("mnt_a_")));
  SAPI_ASSERT_OK_AND_ASSIGN(std::string temp_dir_b,
                            CreateTempDir(GetTestTempPath("mnt_b_")));

  // By default, mounts are private (not shared).
  {
    SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                              CreateDefaultPermissiveTestPolicy(path)
                                  .AddDirectory("/proc")
                                  .AddDirectoryAt(temp_dir_a, "/mnt_a")
                                  .AddDirectoryAt(temp_dir_b, "/mnt_b")
                                  .TryBuild());
    std::vector<std::string> result = RunSandboxeeWithArgsAndPolicy(
        path, {path, "10", "/proc/self/mountinfo"}, std::move(policy));
    ASSERT_THAT(result, SizeIs(1));
    EXPECT_THAT(IsMountShared(result[0], "/mnt_a"), IsOkAndHolds(false));
    EXPECT_THAT(IsMountShared(result[0], "/mnt_b"), IsOkAndHolds(false));
  }

  // Global Allow(MountPropagation()) marks all directory mounts as shared.
  {
    SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                              CreateDefaultPermissiveTestPolicy(path)
                                  .AddDirectory("/proc")
                                  .AddDirectoryAt(temp_dir_a, "/mnt_a")
                                  .AddDirectoryAt(temp_dir_b, "/mnt_b")
                                  .Allow(MountPropagation())
                                  .TryBuild());
    std::vector<std::string> result = RunSandboxeeWithArgsAndPolicy(
        path, {path, "10", "/proc/self/mountinfo"}, std::move(policy));
    ASSERT_THAT(result, SizeIs(1));
    EXPECT_THAT(IsMountShared(result[0], "/mnt_a"), IsOkAndHolds(true));
    EXPECT_THAT(IsMountShared(result[0], "/mnt_b"), IsOkAndHolds(true));
  }

  // Per-mount Allow(MountPropagation(), inside) marks only that mount as
  // shared.
  {
    SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                              CreateDefaultPermissiveTestPolicy(path)
                                  .AddDirectory("/proc")
                                  .AddDirectoryAt(temp_dir_a, "/mnt_a")
                                  .AddDirectoryAt(temp_dir_b, "/mnt_b")
                                  .Allow(MountPropagation(), "/mnt_a")
                                  .TryBuild());
    std::vector<std::string> result = RunSandboxeeWithArgsAndPolicy(
        path, {path, "10", "/proc/self/mountinfo"}, std::move(policy));
    ASSERT_THAT(result, SizeIs(1));
    EXPECT_THAT(IsMountShared(result[0], "/mnt_a"), IsOkAndHolds(true));
    EXPECT_THAT(IsMountShared(result[0], "/mnt_b"), IsOkAndHolds(false));
  }
}

TEST(NamespaceTest, WriteExecutable) {
  const std::string path = GetTestcaseBinPath("namespace");
  SAPI_ASSERT_OK_AND_ASSIGN(std::string temp_dir,
                            CreateTempDir(GetTestTempPath("mnt_we_")));
  const std::string temp_bin = absl::StrCat(temp_dir, "/namespace");
  ASSERT_TRUE(file_util::fileops::CopyFile(path, temp_bin, 0755));

  // Read-only mounts allow execution by default.
  {
    SAPI_ASSERT_OK_AND_ASSIGN(
        auto policy, CreateDefaultPermissiveTestPolicy(path)
                         .AddDirectoryAt(temp_dir, "/mnt_ro", /*is_ro=*/true)
                         .TryBuild());
    EXPECT_THAT(RunSandboxeeWithArgsAndPolicy(
                    path, {path, "18", "/mnt_ro/namespace"}, std::move(policy)),
                ElementsAre("exec_success"));
  }

  // By default, writable mounts have MS_NOEXEC.
  {
    SAPI_ASSERT_OK_AND_ASSIGN(
        auto policy, CreateDefaultPermissiveTestPolicy(path)
                         .AddDirectoryAt(temp_dir, "/mnt_rw", /*is_ro=*/false)
                         .TryBuild());
    EXPECT_THAT(RunSandboxeeWithArgsAndPolicy(
                    path, {path, "18", "/mnt_rw/namespace"}, std::move(policy)),
                ElementsAre("exec_failed:EACCES"));
  }

  // With Allow(WriteExecutable()), writable mounts omit MS_NOEXEC and allow
  // executing files on them.
  {
    SAPI_ASSERT_OK_AND_ASSIGN(
        auto policy, CreateDefaultPermissiveTestPolicy(path)
                         .AddDirectoryAt(temp_dir, "/mnt_rw", /*is_ro=*/false)
                         .Allow(WriteExecutable())
                         .TryBuild());
    EXPECT_THAT(RunSandboxeeWithArgsAndPolicy(
                    path, {path, "18", "/mnt_rw/namespace"}, std::move(policy)),
                ElementsAre("exec_success"));
  }

  // SetRootWritable() without Allow(WriteExecutable()) mounts / with MS_NOEXEC.
  {
    SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                              CreateDefaultPermissiveTestPolicy(path)
                                  .AddFileAt(path, "/binary_path")
                                  .SetRootWritable()
                                  .TryBuild());
    EXPECT_THAT(RunSandboxeeWithArgsAndPolicy(
                    path, {path, "18", "/binary_path", "/root_exec"},
                    std::move(policy)),
                ElementsAre("exec_failed:EACCES"));
  }

  // With Allow(WriteExecutable()), SetRootWritable() omits MS_NOEXEC on / and
  // allows executing files written to /.
  {
    SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                              CreateDefaultPermissiveTestPolicy(path)
                                  .AddFileAt(path, "/binary_path")
                                  .SetRootWritable()
                                  .Allow(WriteExecutable())
                                  .TryBuild());
    EXPECT_THAT(RunSandboxeeWithArgsAndPolicy(
                    path, {path, "18", "/binary_path", "/root_exec"},
                    std::move(policy)),
                ElementsAre("exec_success"));
  }

  file_util::fileops::DeleteRecursively(temp_dir);
}

TEST(NamespaceTest, RootMountFlags) {
  const std::string path = GetTestcaseBinPath("namespace");

  // Default read-only root has ST_RDONLY, ST_NOSUID, and ST_NODEV.
  {
    SAPI_ASSERT_OK_AND_ASSIGN(
        auto policy, CreateDefaultPermissiveTestPolicy(path).TryBuild());
    EXPECT_THAT(RunSandboxeeWithArgsAndPolicy(path, {path, "21", "/"},
                                              std::move(policy)),
                ElementsAre("ro", "nosuid", "nodev"));
  }

  // SetRootWritable() without Allow(WriteExecutable()) preserves ST_NOSUID and
  // ST_NODEV and adds ST_NOEXEC.
  {
    SAPI_ASSERT_OK_AND_ASSIGN(
        auto policy,
        CreateDefaultPermissiveTestPolicy(path).SetRootWritable().TryBuild());
    EXPECT_THAT(RunSandboxeeWithArgsAndPolicy(path, {path, "21", "/"},
                                              std::move(policy)),
                ElementsAre("nosuid", "nodev", "noexec"));
  }

  // SetRootWritable() with Allow(WriteExecutable()) preserves ST_NOSUID and
  // ST_NODEV while omitting ST_NOEXEC.
  {
    SAPI_ASSERT_OK_AND_ASSIGN(auto policy,
                              CreateDefaultPermissiveTestPolicy(path)
                                  .SetRootWritable()
                                  .Allow(WriteExecutable())
                                  .TryBuild());
    EXPECT_THAT(RunSandboxeeWithArgsAndPolicy(path, {path, "21", "/"},
                                              std::move(policy)),
                ElementsAre("nosuid", "nodev"));
  }
}

}  // namespace
}  // namespace sandbox2
