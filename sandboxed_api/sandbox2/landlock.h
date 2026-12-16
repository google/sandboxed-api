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

#ifndef SECURITY_SANDBOXED_API_SANDBOX2_LANDLOCK_H_
#define SECURITY_SANDBOXED_API_SANDBOX2_LANDLOCK_H_

#include "sandboxed_api/sandbox2/mounts.h"

namespace sandbox2 {

// Enforces Landlock access rules based on the requested Sandbox2 mounts.
//
// Starting in Landlock ABI v9, pathname AF_UNIX domain sockets are restricted
// to paths mounted into the sandbox via LANDLOCK_ACCESS_FS_RESOLVE_UNIX.
// Starting in Landlock ABI v10, TCP and UDP bind/connect/sendto are blocked
// when `restrict_networking` is true.
//
// When `execve_fd` is non-negative and refers to a regular file, this function
// also grants read and execute access to that file descriptor's inode. This
// lets execveat() succeed even when the binary is not in `mounts` or when its
// path resolves to a different inode in the current mount namespace.
//
// Note: Landlock support is experimental and subject to change.
// Certain file-related syscall families (e.g., access(2), stat(2), chdir(2),
// flock(2), chmod(2), chown(2), setxattr(2), utime(2), fcntl(2)) are not
// currently restricted by kernel Landlock access controls. These unhandled
// syscalls primarily allow metadata probing (e.g., file existence) or CWD
// navigation and cannot be used to read, write, or execute unauthorized file
// contents, and thus do not materially expand the sandbox attack surface.
// Future Landlock ABI versions will support restricting these syscalls, and
// Sandbox2 will be updated as new kernel features become available.
void EnforceLandlock(const Mounts& mounts, bool restrict_networking = true,
                     int execve_fd = -1);

// Returns the kernel Landlock ABI version, or -1 if Landlock is not supported.
int GetLandlockAbiVersion();

// Returns whether Landlock is supported on the current kernel.
bool IsLandlockSupported();

}  // namespace sandbox2

#endif  // SECURITY_SANDBOXED_API_SANDBOX2_LANDLOCK_H_
