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

// Implementation file for the sandbox2::Namespace class.

#include "sandboxed_api/sandbox2/namespace.h"

#include <fcntl.h>
#include <net/if.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "absl/strings/str_cat.h"
#include "sandboxed_api/sandbox2/forkserver.pb.h"
#include "sandboxed_api/sandbox2/landlock.h"
#include "sandboxed_api/sandbox2/latency_stop_watch.h"
#include "sandboxed_api/sandbox2/mounts.h"
#include "sandboxed_api/sandbox2/setup_latency_breakdown.h"
#include "sandboxed_api/util/fileops.h"
#include "sandboxed_api/util/path.h"
#include "sandboxed_api/util/raw_logging.h"

namespace sandbox2 {
namespace {
namespace file = ::sapi::file;
namespace file_util = ::sapi::file_util;

using ::sapi::file_util::fileops::FDCloser;

// Existing root-owned mountpoint overmounted transiently with tmpfs inside the
// ForkServer's private initial mount namespace before pivot_root().
static constexpr char kInitialPivotPath[] = "/proc";
// Private mountpoint pre-created inside the ForkServer's initial tmpfs for
// staging each sandboxee's rootfs without touching host /tmp.
static constexpr char kNewRootPath[] = "/newroot";

int MountFallbackToReadOnly(const char* source, const char* target,
                            const char* filesystem, uintptr_t flags,
                            const void* data) {
  int rv = mount(source, target, filesystem, flags, data);
  if (rv != 0 && (flags & MS_RDONLY) == 0) {
    SAPI_RAW_PLOG(WARNING, "Mounting %s on %s (fs type %s) read-write failed",
                  source, target, filesystem);
    rv = mount(source, target, filesystem, flags | MS_RDONLY, data);
    if (rv == 0) {
      SAPI_RAW_LOG(INFO, "Mounted %s on %s (fs type %s) as read-only", source,
                   target, filesystem);
    }
  }
  return rv;
}

void PrepareChroot(const Mounts& mounts, int newroot_fd) {
  // Stage mounts inside the private tmpfs root referenced by newroot_fd while
  // chrooted to /realroot so absolute source paths and symlinks resolve against
  // the host root, while relative target paths stay inside newroot_fd.
  SAPI_RAW_PCHECK(fchdir(newroot_fd) != -1, "fchdir to newroot failed");

  // Walk the tree and perform all the mount operations.
  mounts.CreateMounts(".");

  uintptr_t root_flags = MS_BIND | MS_REMOUNT | MS_NOSUID | MS_NODEV;
  if (mounts.IsRootReadOnly()) {
    root_flags |= MS_RDONLY;
  } else if (!mounts.GetMountSpecs().allow_write_executable()) {
    root_flags |= MS_NOEXEC;
  }
  SAPI_RAW_PCHECK(mount(".", ".", "", root_flags, nullptr) == 0,
                  "remounting chroot failed");
}

void TryDenySetgroups(int proc_self_fd) {
  FDCloser fd(TEMP_FAILURE_RETRY(
      openat(proc_self_fd, "setgroups", O_WRONLY | O_CLOEXEC)));
  // We ignore errors since they are most likely due to an old kernel.
  if (fd.get() == -1) {
    return;
  }

  static constexpr char kDeny[] = "deny";
  (void)TEMP_FAILURE_RETRY(write(fd.get(), kDeny, sizeof(kDeny) - 1));
}

void WriteIDMap(int proc_self_fd, const char* map_file, int32_t uid) {
  FDCloser fd(
      TEMP_FAILURE_RETRY(openat(proc_self_fd, map_file, O_WRONLY | O_CLOEXEC)));
  SAPI_RAW_PCHECK(fd.get() != -1, "Couldn't open %s", map_file);

  std::string map_str = absl::StrCat("1000 ", uid, " 1");
  SAPI_RAW_PCHECK(
      TEMP_FAILURE_RETRY(write(fd.get(), map_str.data(), map_str.size())) ==
          static_cast<ssize_t>(map_str.size()),
      "Could not write %d to %s", uid, map_file);
}

void SetupIDMaps(int proc_self_fd, uid_t uid, gid_t gid) {
  TryDenySetgroups(proc_self_fd);
  WriteIDMap(proc_self_fd, "uid_map", uid);
  WriteIDMap(proc_self_fd, "gid_map", gid);
}

void SetupIDMaps(uid_t uid, gid_t gid) {
  FDCloser proc_self_fd(
      TEMP_FAILURE_RETRY(open("/proc/self/", O_PATH | O_CLOEXEC)));
  SAPI_RAW_PCHECK(proc_self_fd.get() != -1, "opening /proc/self");
  return SetupIDMaps(proc_self_fd.get(), uid, gid);
}

void ActivateLoopbackInterface() {
  ifreq ifreq;

  ifreq.ifr_flags = 0;
  strncpy(ifreq.ifr_name, "lo", IFNAMSIZ);

  // Create a socket to perform the IF FLAGS ioctls on. Prefer AF_INET6, but
  // fall back to AF_INET in case IPv6 is disabled.
  int fd = socket(AF_INET6, SOCK_DGRAM, 0);
  if (fd == -1 && errno == EAFNOSUPPORT) {
    fd = socket(AF_INET, SOCK_DGRAM, 0);
  }
  if (fd == -1 && errno == EAFNOSUPPORT) {
    // The network namespace has no network stack at all (e.g. gVisor with host
    // networking cannot back a new network namespace). There is no loopback
    // interface to bring up, and the sandboxee cannot use the network anyway.
    SAPI_RAW_LOG(WARNING,
                 "New network namespace has no network stack; skipping "
                 "loopback interface activation");
    return;
  }
  SAPI_RAW_PCHECK(fd != -1, "creating socket for activating loopback failed");

  FDCloser fd_closer{fd};

  // First get the existing flags.
  SAPI_RAW_PCHECK(ioctl(fd, SIOCGIFFLAGS, &ifreq) != -1,
                  "Getting existing flags");

  // From 812 kernels, we don't have CAP_NET_ADMIN anymore. But the interface is
  // already up, so we can skip the next ioctl.
  if (ifreq.ifr_flags & IFF_UP) {
    return;
  }

  // Set the UP flag and write the flags back.
  ifreq.ifr_flags |= IFF_UP;
  SAPI_RAW_PCHECK(ioctl(fd, SIOCSIFFLAGS, &ifreq) != -1, "Setting IFF_UP flag");
}

// Logs the filesystem contents if verbose logging is enabled.
void LogFilesystem(const std::string& dir) {
  std::vector<std::string> entries;
  std::string error;
  if (!file_util::fileops::ListDirectoryEntries(dir, &entries, &error)) {
    SAPI_RAW_PLOG(ERROR, "could not list directory entries for %s", dir);
    return;
  }

  for (const auto& entry : entries) {
    struct stat64 st;
    std::string full_path = file::JoinPath(dir, entry);
    if (lstat64(full_path.c_str(), &st) != 0) {
      SAPI_RAW_PLOG(ERROR, "could not stat %s", full_path);
      continue;
    }

    char ftype;
    switch (st.st_mode & S_IFMT) {
      case S_IFREG:
        ftype = '-';
        break;
      case S_IFDIR:
        ftype = 'd';
        break;
      case S_IFLNK:
        ftype = 'l';
        break;
      default:
        ftype = '?';
        break;
    }

    std::string type_and_mode;
    type_and_mode += ftype;
    type_and_mode += st.st_mode & S_IRUSR ? 'r' : '-';
    type_and_mode += st.st_mode & S_IWUSR ? 'w' : '-';
    type_and_mode += st.st_mode & S_IXUSR ? 'x' : '-';
    type_and_mode += st.st_mode & S_IRGRP ? 'r' : '-';
    type_and_mode += st.st_mode & S_IWGRP ? 'w' : '-';
    type_and_mode += st.st_mode & S_IXGRP ? 'x' : '-';
    type_and_mode += st.st_mode & S_IROTH ? 'r' : '-';
    type_and_mode += st.st_mode & S_IWOTH ? 'w' : '-';
    type_and_mode += st.st_mode & S_IXOTH ? 'x' : '-';

    std::string link;
    if (S_ISLNK(st.st_mode)) {
      link = absl::StrCat(" -> ", file_util::fileops::ReadLink(full_path));
    }
    SAPI_RAW_VLOG(2, "%s %s%s", type_and_mode.c_str(), full_path.c_str(),
                  link.c_str());

    if (S_ISDIR(st.st_mode)) {
      LogFilesystem(full_path);
    }
  }
}

}  // namespace

Namespace::Namespace(Mounts mounts, std::string hostname,
                     NetNsMode netns_config, bool use_landlock,
                     bool use_shared_ipcns)
    : mounts_(std::move(mounts)),
      hostname_(std::move(hostname)),
      netns_config_(netns_config),
      use_landlock_(use_landlock),
      use_shared_ipcns_(use_shared_ipcns) {
  // Remove the CLONE_NEWNET flag to allow networking, or for the shared netns.
  // In the latter case, the flag will be added later on.
  if (netns_config_ == NETNS_MODE_NONE ||
      netns_config_ == NETNS_MODE_SHARED_PER_FORKSERVER) {
    clone_flags_ &= ~CLONE_NEWNET;
  }
  // Remove the CLONE_NEWIPC flag for the shared ipcns; it is joined later on.
  if (use_shared_ipcns_) {
    clone_flags_ &= ~CLONE_NEWIPC;
  }
  // In Landlock mode, we don't use PID or mount namespaces.
  if (use_landlock_) {
    clone_flags_ &= ~(CLONE_NEWPID | CLONE_NEWNS);
  }
}

void Namespace::UnshareNestedUserNamespace(int proc_self_fd) {
  uid_t uid = getuid();
  gid_t gid = getgid();
  SAPI_RAW_PCHECK(unshare(CLONE_NEWUSER) == 0, "unsharing user namespace");
  SetupIDMaps(proc_self_fd, uid, gid);
}

void Namespace::EnforceLandlockIsolation(
    int32_t clone_flags, const Mounts& mounts, int proc_self_fd,
    SetupLatencyBreakdown& latency_breakdown, bool restrict_networking,
    int execve_fd) {
  LatencyStopWatch latency_stop_watch;
  if (clone_flags & CLONE_NEWNET) {
    ActivateLoopbackInterface();
    latency_breakdown.SetLatency(
        SetupLatencyBreakdown::kNsInitNetnsInitialization,
        latency_stop_watch.LapTime());
  }
  if (clone_flags & CLONE_NEWUSER) {
    UnshareNestedUserNamespace(proc_self_fd);
    latency_breakdown.SetLatency(
        SetupLatencyBreakdown::kNsInitNestedUserNamespace,
        latency_stop_watch.LapTime());
  }
  EnforceLandlock(mounts, restrict_networking, execve_fd);
  latency_breakdown.SetLatency(SetupLatencyBreakdown::kLandlockEnforcement,
                               latency_stop_watch.LapTime());
  SAPI_RAW_PCHECK(chdir("/") == 0, "changing cwd");
  if (SAPI_RAW_VLOG_IS_ON(2)) {
    SAPI_RAW_VLOG(2, "Dumping the sandboxee's filesystem:");
    LogFilesystem("/");
  }
}

void Namespace::InitializeNamespaces(uid_t uid, gid_t gid,
                                     const ForkRequest& request,
                                     SetupLatencyBreakdown& latency_breakdown,
                                     bool use_hidepid) {
  int32_t clone_flags = request.clone_flags();
  std::string hostname = request.hostname();
  if (!(clone_flags & CLONE_NEWNS)) {
    // CLONE_NEWNS is always set if we're running in namespaces.
    return;
  }

  LatencyStopWatch latency_stop_watch;

  Mounts mounts(request.mount_specs());

  // Mount the per-sandboxee tmpfs onto the private /newroot mountpoint in the
  // initial tmpfs (unreachable from /realroot and any sandboxee), and pin it
  // with an O_PATH FD before chrooting to /realroot.
  SAPI_RAW_PCHECK(
      mount("none", kNewRootPath, "tmpfs", MS_NOSUID | MS_NODEV, nullptr) == 0,
      "mounting rootfs failed");
  FDCloser newroot_fd(TEMP_FAILURE_RETRY(
      open(kNewRootPath, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)));
  SAPI_RAW_PCHECK(newroot_fd.get() != -1, "opening newroot");

  // We want to bind-mount chrooted to real root, so that symlinks work.
  // Reference to main root is kept to escape later from the chroot
  FDCloser root_fd(
      TEMP_FAILURE_RETRY(open("/", O_PATH | O_DIRECTORY | O_CLOEXEC)));
  SAPI_RAW_PCHECK(root_fd.get() != -1, "creating fd for main root");

  SAPI_RAW_PCHECK(chroot("/realroot") != -1, "chrooting to real root");
  SAPI_RAW_PCHECK(chdir("/") != -1, "chdir / after chrooting real root");

  latency_breakdown.SetLatency(SetupLatencyBreakdown::kNsInitChrootToRealRoot,
                               latency_stop_watch.LapTime());

  if (clone_flags & CLONE_NEWPID) {
    const char* mount_options = use_hidepid ? "hidepid=ptraceable" : nullptr;
    SAPI_RAW_PCHECK(
        mount("", "/proc", "proc", MS_NODEV | MS_NOEXEC | MS_NOSUID,
              mount_options) != -1,
        "Could not mount a new /proc"
    );
    latency_breakdown.SetLatency(SetupLatencyBreakdown::kNsInitProcMount,
                                 latency_stop_watch.LapTime());
  }

  if (clone_flags & CLONE_NEWNET) {
    // Some things can only be done if inside a new network namespace, like
    // mounting /sys, setting a hostname or bringing up lo if necessary.

    SAPI_RAW_PCHECK(
        MountFallbackToReadOnly("", "/sys", "sysfs",
                                MS_NODEV | MS_NOEXEC | MS_NOSUID,
                                nullptr) != -1,
        "Could not mount a new /sys"
    );

    if (request.netns_mode() != NETNS_MODE_SHARED_PER_FORKSERVER) {
      SAPI_RAW_PCHECK(sethostname(hostname.c_str(), hostname.size()) != -1,
                      "Could not set network namespace hostname '%s'",
                      hostname);
      ActivateLoopbackInterface();
    }
    latency_breakdown.SetLatency(
        SetupLatencyBreakdown::kNsInitNetnsInitialization,
        latency_stop_watch.LapTime());
  }

  PrepareChroot(mounts, newroot_fd.get());
  latency_breakdown.SetLatency(SetupLatencyBreakdown::kNsInitPrepareChroot,
                               latency_stop_watch.LapTime());

  // Keep a reference to /proc/self as it might not be mounted later
  FDCloser proc_self_fd(
      TEMP_FAILURE_RETRY(open("/proc/self/", O_PATH | O_CLOEXEC)));
  SAPI_RAW_PCHECK(proc_self_fd.get() != -1, "opening /proc/self");

  // Return to the main root
  SAPI_RAW_PCHECK(fchdir(root_fd.get()) != -1, "chdir to main root");
  SAPI_RAW_PCHECK(chroot(".") != -1, "chrooting to main root");
  SAPI_RAW_PCHECK(chdir("/") != -1, "chdir / after chrooting main root");

  // Get a reference to /realroot to umount it later
  FDCloser realroot_fd(
      TEMP_FAILURE_RETRY(open("/realroot", O_PATH | O_DIRECTORY | O_CLOEXEC)));
  SAPI_RAW_PCHECK(realroot_fd.get() != -1, "opening /realroot");

  // Move the chroot from the pinned newroot_fd to /
  SAPI_RAW_PCHECK(fchdir(newroot_fd.get()) != -1, "fchdir to chroot");
  SAPI_RAW_PCHECK(mount(".", "/", "", MS_MOVE, nullptr) == 0,
                  "moving rootfs failed");
  SAPI_RAW_PCHECK(chroot(".") != -1, "chrooting moved chroot");
  SAPI_RAW_PCHECK(chdir("/") != -1, "chdir / after chroot");
  latency_breakdown.SetLatency(SetupLatencyBreakdown::kNsInitChrootBack,
                               latency_stop_watch.LapTime());

  // Umount the realroot so that no reference is left
  SAPI_RAW_PCHECK(fchdir(realroot_fd.get()) != -1, "fchdir to /realroot");
  SAPI_RAW_PCHECK(umount2(".", MNT_DETACH) != -1, "detaching old root");
  latency_breakdown.SetLatency(SetupLatencyBreakdown::kNsInitUnmountRealRoot,
                               latency_stop_watch.LapTime());

  if (clone_flags & CLONE_NEWUSER) {
    UnshareNestedUserNamespace(proc_self_fd.get());
    latency_breakdown.SetLatency(
        SetupLatencyBreakdown::kNsInitNestedUserNamespace,
        latency_stop_watch.LapTime());
  }

  SAPI_RAW_PCHECK(chdir("/") == 0,
                  "changing cwd after mntns initialization failed");

  if (SAPI_RAW_VLOG_IS_ON(2)) {
    SAPI_RAW_VLOG(2, "Dumping the sandboxee's filesystem:");
    LogFilesystem("/");
  }
}

// This function should not allocate any memory!.
void Namespace::InitializeSharedPidNamespaces() {
  SAPI_RAW_PCHECK(
      mount("proc", "/proc", "proc", MS_NODEV | MS_NOEXEC | MS_NOSUID,
            "hidepid=ptraceable") == 0,
      "mounting landlock proc with hidepid=ptraceable failed");
}

// TODO(cffsmith): Potentially rework or rename this file / class to make it
// clear that this does more than just namespaces in landlock mode.
void Namespace::InitializeInitialNamespaces(uid_t uid, gid_t gid) {
  sandbox2::SetupIDMaps(uid, gid);
  // Overmount an existing root-owned directory (/proc) inside this private
  // mount namespace so we never create or resolve predictable paths in host
  // /tmp. pivot_root() immediately detaches the tmpfs from /realroot/proc.
  SAPI_RAW_PCHECK(mount("none", kInitialPivotPath, "tmpfs",
                        MS_NOSUID | MS_NODEV, nullptr) == 0,
                  "mounting rootfs failed");
  std::string realroot_path = file::JoinPath(kInitialPivotPath, "realroot");
  SAPI_RAW_PCHECK(mkdir(realroot_path.c_str(), 0700) == 0,
                  "could not create directory for real root");
  std::string newroot_path = file::JoinPath(kInitialPivotPath, kNewRootPath);
  SAPI_RAW_PCHECK(mkdir(newroot_path.c_str(), 0700) == 0,
                  "could not create directory for new root");
  SAPI_RAW_PCHECK(
      syscall(__NR_pivot_root, kInitialPivotPath, realroot_path.c_str()) != -1,
      "pivot root");
  SAPI_RAW_PCHECK(symlink("/realroot/proc", "/proc") != -1, "symlinking /proc");
  SAPI_RAW_PCHECK(mount("/", "/", "",
                        MS_BIND | MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV,
                        nullptr) == 0,
                  "remounting rootfs read-only failed");
}

void Namespace::SetupIDMaps(int proc_self_fd, uid_t uid, gid_t gid) {
  return sandbox2::SetupIDMaps(proc_self_fd, uid, gid);
}

}  // namespace sandbox2
