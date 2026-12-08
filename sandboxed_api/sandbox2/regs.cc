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

// Implementation of the sandbox2::Regs class.

#include "sandboxed_api/sandbox2/regs.h"

#include <elf.h>  // IWYU pragma: keep // used for NT_PRSTATUS inside an ifdef
#include <sys/ptrace.h>
#include <sys/uio.h>  // IWYU pragma: keep // used for iovec

#include <cerrno>
#include <cstddef>
#include <cstdint>

#include "absl/base/optimization.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "sandboxed_api/config.h"
#include "sandboxed_api/sandbox2/syscall.h"

namespace sandbox2 {
namespace {

#ifndef NT_ARM_SYSTEM_CALL
#define NT_ARM_SYSTEM_CALL 0x404
#endif

#if defined(SAPI_ARM)
#ifndef PTRACE_SET_SYSCALL
#define PTRACE_SET_SYSCALL 23
#endif
#endif

#ifndef PTRACE_GET_SYSCALL_INFO
#define PTRACE_GET_SYSCALL_INFO 0x420e
#endif

constexpr uint8_t kPtraceSyscallInfoNone = 0;
constexpr uint8_t kPtraceSyscallInfoEntry = 1;
constexpr uint8_t kPtraceSyscallInfoExit = 2;
constexpr uint8_t kPtraceSyscallInfoSeccomp = 3;

// Mirrors Linux UAPI struct ptrace_syscall_info without depending on
// <linux/ptrace.h>, which conflicts with <sys/ptrace.h> on some toolchains.
struct PtraceSyscallInfo {
  uint8_t op;  // PTRACE_SYSCALL_INFO_*
  uint8_t pad[3];
  uint32_t arch;
  uint64_t instruction_pointer;
  uint64_t stack_pointer;
  union {
    struct {
      uint64_t nr;
      uint64_t args[6];
    } entry;
    struct {
      int64_t rval;
      uint8_t is_error;
    } exit;
    struct {
      uint64_t nr;
      uint64_t args[6];
      uint32_t ret_data;
    } seccomp;
  };
};

static_assert(offsetof(PtraceSyscallInfo, op) == 0);
static_assert(offsetof(PtraceSyscallInfo, arch) == 4);
static_assert(offsetof(PtraceSyscallInfo, instruction_pointer) == 8);
static_assert(offsetof(PtraceSyscallInfo, stack_pointer) == 16);
static_assert(offsetof(PtraceSyscallInfo, entry) == 24);
static_assert(offsetof(PtraceSyscallInfo, exit.rval) == 24);
static_assert(offsetof(PtraceSyscallInfo, exit.is_error) == 32);
static_assert(offsetof(PtraceSyscallInfo, seccomp.nr) == 24);
static_assert(offsetof(PtraceSyscallInfo, seccomp.args) == 32);
static_assert(offsetof(PtraceSyscallInfo, seccomp.ret_data) == 80);

// Minimum byte counts returned by the kernel (offsetofend of the last
// populated field, which is smaller than sizeof(PtraceSyscallInfo) due to
// trailing alignment padding).
constexpr size_t kMinNoneSyscallInfoSize = offsetof(PtraceSyscallInfo, entry);
constexpr size_t kMinEntrySyscallInfoSize =
    offsetof(PtraceSyscallInfo, entry.args) +
    sizeof(decltype(PtraceSyscallInfo::entry)::args);
constexpr size_t kMinExitSyscallInfoSize =
    offsetof(PtraceSyscallInfo, exit.is_error) +
    sizeof(decltype(PtraceSyscallInfo::exit)::is_error);
constexpr size_t kMinSeccompSyscallInfoSize =
    offsetof(PtraceSyscallInfo, seccomp.ret_data) +
    sizeof(decltype(PtraceSyscallInfo::seccomp)::ret_data);

absl::StatusOr<PtraceSyscallInfo> GetPtraceSyscallInfo(pid_t pid) {
  PtraceSyscallInfo info = {};
  int64_t ret =
      ptrace(static_cast<decltype(PTRACE_GETREGSET)>(PTRACE_GET_SYSCALL_INFO),
             pid, sizeof(info), &info);
  if (ret < 0) {
    return absl::ErrnoToStatus(
        errno,
        absl::StrCat("ptrace(PTRACE_GET_SYSCALL_INFO, pid=", pid, ") failed"));
  }
  const size_t size = static_cast<size_t>(ret);
  if (size < kMinNoneSyscallInfoSize) {
    return absl::InternalError(
        absl::StrCat("ptrace(PTRACE_GET_SYSCALL_INFO, pid=", pid,
                     ") returned short size: ", size));
  }
  if ((info.op == kPtraceSyscallInfoEntry && size < kMinEntrySyscallInfoSize) ||
      (info.op == kPtraceSyscallInfoExit && size < kMinExitSyscallInfoSize) ||
      (info.op == kPtraceSyscallInfoSeccomp &&
       size < kMinSeccompSyscallInfoSize)) {
    return absl::InternalError(absl::StrCat(
        "ptrace(PTRACE_GET_SYSCALL_INFO, pid=", pid,
        ") returned short size=", size, " for op=", static_cast<int>(info.op)));
  }
  return info;
}

}  // namespace

absl::StatusOr<Syscall> Regs::FetchSeccompSyscallInfo(pid_t pid) {
  ABSL_ASSIGN_OR_RETURN(PtraceSyscallInfo info, GetPtraceSyscallInfo(pid));
  if (info.op == kPtraceSyscallInfoNone) {
    return absl::FailedPreconditionError(absl::StrCat(
        "ptrace(PTRACE_GET_SYSCALL_INFO, pid=", pid,
        ") is not at a seccomp stop (op=PTRACE_SYSCALL_INFO_NONE)"));
  }
  if (info.op != kPtraceSyscallInfoSeccomp) {
    return absl::InternalError(
        absl::StrCat("ptrace(PTRACE_GET_SYSCALL_INFO, pid=", pid,
                     ") returned unexpected op=", static_cast<int>(info.op)));
  }
  sapi::cpu::Architecture arch = Syscall::AuditArchToCPUArch(info.arch);
  Syscall::Args args = {
      info.seccomp.args[0], info.seccomp.args[1], info.seccomp.args[2],
      info.seccomp.args[3], info.seccomp.args[4], info.seccomp.args[5],
  };
  return Syscall(arch, info.seccomp.nr, args, pid, info.stack_pointer,
                 info.instruction_pointer);
}

absl::Status Regs::Fetch() {
#ifdef SAPI_X86_64
  if (ptrace(PTRACE_GETREGS, pid_, 0, &user_regs_) == -1L) {
    return absl::ErrnoToStatus(
        errno, absl::StrCat("ptrace(PTRACE_GETREGS, pid=", pid_, ") failed"));
  }
#endif
  if constexpr (sapi::host_cpu::IsPPC64LE() || sapi::host_cpu::IsArm64() ||
                sapi::host_cpu::IsArm() || sapi::host_cpu::IsRiscv64()) {
    iovec pt_iov = {&user_regs_, sizeof(user_regs_)};

    if (ptrace(PTRACE_GETREGSET, pid_, NT_PRSTATUS, &pt_iov) == -1L) {
      return absl::ErrnoToStatus(
          errno,
          absl::StrCat("ptrace(PTRACE_GETREGSET, pid=", pid_, ") failed"));
    }
    if (pt_iov.iov_len != sizeof(user_regs_)) {
      return absl::InternalError(absl::StrCat(
          "ptrace(PTRACE_GETREGSET, pid=", pid_,
          ") size returned: ", pt_iov.iov_len,
          " different than sizeof(user_regs_): ", sizeof(user_regs_)));
    }

#if defined(SAPI_RISCV64)
    // a0 is overwritten with the return value (-ENOSYS at syscall-entry and
    // seccomp stops) and orig_a0 is not in user_regs_struct, so read the first
    // argument from PTRACE_GET_SYSCALL_INFO. Elsewhere, a0 is still valid.
    orig_a0_ = user_regs_.a0;
    ABSL_ASSIGN_OR_RETURN(PtraceSyscallInfo info, GetPtraceSyscallInfo(pid_));
    if (info.op == kPtraceSyscallInfoSeccomp) {
      orig_a0_ = info.seccomp.args[0];
    } else if (info.op == kPtraceSyscallInfoEntry) {
      orig_a0_ = info.entry.args[0];
    }
#endif

    // On AArch64, we are not done yet. Read the syscall number.
    if constexpr (sapi::host_cpu::IsArm64()) {
      iovec sys_iov = {&syscall_number_, sizeof(syscall_number_)};

      if (ptrace(PTRACE_GETREGSET, pid_, NT_ARM_SYSTEM_CALL, &sys_iov) == -1L) {
        return absl::ErrnoToStatus(
            errno, absl::StrCat("ptrace(PTRACE_GETREGSET, pid=", pid_,
                                ", NT_ARM_SYSTEM_CALL)"));
      }
      if (sys_iov.iov_len != sizeof(syscall_number_)) {
        return absl::InternalError(absl::StrCat(
            "ptrace(PTRACE_GETREGSET, pid=", pid_,
            ", NT_ARM_SYSTEM_CALL) size returned: ", sys_iov.iov_len,
            " different than sizeof(syscall_number_): ",
            sizeof(syscall_number_)));
      }
    }
  }
  return absl::OkStatus();
}

absl::Status Regs::Store() {
#ifdef SAPI_X86_64
  if (ptrace(PTRACE_SETREGS, pid_, 0, &user_regs_) == -1) {
    return absl::ErrnoToStatus(
        errno, absl::StrCat("ptrace(PTRACE_SETREGS, pid=", pid_, ")"));
  }
#endif
  if constexpr (sapi::host_cpu::IsPPC64LE() || sapi::host_cpu::IsArm64() ||
                sapi::host_cpu::IsArm() || sapi::host_cpu::IsRiscv64()) {
    iovec pt_iov = {&user_regs_, sizeof(user_regs_)};

    if (ptrace(PTRACE_SETREGSET, pid_, NT_PRSTATUS, &pt_iov) == -1L) {
      return absl::ErrnoToStatus(
          errno,
          absl::StrCat("ptrace(PTRACE_SETREGSET, pid=", pid_, ") failed"));
    }

    // Store syscall number on AArch64.
    if constexpr (sapi::host_cpu::IsArm64()) {
      iovec sys_iov = {&syscall_number_, sizeof(syscall_number_)};

      if (ptrace(PTRACE_SETREGSET, pid_, NT_ARM_SYSTEM_CALL, &sys_iov) == -1L) {
        return absl::ErrnoToStatus(
            errno, absl::StrCat("ptrace(PTRACE_SETREGSET, pid=", pid_,
                                ", NT_ARM_SYSTEM_CALL) failed"));
      }
    }
  }
  return absl::OkStatus();
}

absl::Status Regs::SkipSyscallReturnValue(uintptr_t value) {
#if defined(SAPI_X86_64)
  user_regs_.orig_rax = -1;
  user_regs_.rax = value;
#elif defined(SAPI_PPC64_LE)
  user_regs_.gpr[0] = -1;
  user_regs_.gpr[3] = value;
#elif defined(SAPI_ARM64)
  syscall_number_ = -1;
  user_regs_.regs[0] = value;
#elif defined(SAPI_ARM)
  // On 32-bit ARM, modifying regs[7] does not change the syscall number
  // dispatched by the kernel; cancel the pending syscall via
  // PTRACE_SET_SYSCALL.
  if (ptrace(static_cast<decltype(PTRACE_GETREGSET)>(PTRACE_SET_SYSCALL), pid_,
             nullptr,
             reinterpret_cast<void*>(static_cast<uintptr_t>(-1))) == -1L) {
    return absl::ErrnoToStatus(
        errno,
        absl::StrCat("ptrace(PTRACE_SET_SYSCALL, pid=", pid_, ") failed"));
  }
  user_regs_.regs[0] = value;
#elif defined(SAPI_RISCV64)
  user_regs_.a7 = -1;
  user_regs_.a0 = value;
#endif
  return Store();
}

Syscall Regs::ToSyscall(sapi::cpu::Architecture syscall_arch) const {
#if defined(SAPI_X86_64)
  if (ABSL_PREDICT_TRUE(syscall_arch == sapi::cpu::kX8664)) {
    // On x86_64, both seccomp_data.nr (syscall_get_nr) and do_syscall_64 treat
    // orig_rax as a signed 32-bit int, ignoring the upper 32 bits.
    const uint64_t syscall =
        static_cast<int64_t>(static_cast<int32_t>(user_regs_.orig_rax));
    Syscall::Args args = {user_regs_.rdi, user_regs_.rsi, user_regs_.rdx,
                          user_regs_.r10, user_regs_.r8,  user_regs_.r9};
    auto sp = user_regs_.rsp;
    auto ip = user_regs_.rip;
    return Syscall(syscall_arch, syscall, args, pid_, sp, ip);
  }
  if (syscall_arch == sapi::cpu::kX86) {
    const uint64_t syscall =
        static_cast<int64_t>(static_cast<int32_t>(user_regs_.orig_rax));
    Syscall::Args args = {
        user_regs_.rbx & 0xFFFFFFFF, user_regs_.rcx & 0xFFFFFFFF,
        user_regs_.rdx & 0xFFFFFFFF, user_regs_.rsi & 0xFFFFFFFF,
        user_regs_.rdi & 0xFFFFFFFF, user_regs_.rbp & 0xFFFFFFFF};
    auto sp = user_regs_.rsp & 0xFFFFFFFF;
    auto ip = user_regs_.rip & 0xFFFFFFFF;
    return Syscall(syscall_arch, syscall, args, pid_, sp, ip);
  }
#elif defined(SAPI_PPC64_LE)
  if (ABSL_PREDICT_TRUE(syscall_arch == sapi::cpu::kPPC64LE)) {
    auto syscall = user_regs_.gpr[0];
    Syscall::Args args = {user_regs_.orig_gpr3, user_regs_.gpr[4],
                          user_regs_.gpr[5],    user_regs_.gpr[6],
                          user_regs_.gpr[7],    user_regs_.gpr[8]};
    auto sp = user_regs_.gpr[1];
    auto ip = user_regs_.nip;
    return Syscall(syscall_arch, syscall, args, pid_, sp, ip);
  }
#elif defined(SAPI_ARM64)
  if (ABSL_PREDICT_TRUE(syscall_arch == sapi::cpu::kArm64)) {
    Syscall::Args args = {
        // First argument should be orig_x0, which is not available to ptrace on
        // AArch64 (see
        // https://undo.io/resources/arm64-vs-arm32-whats-different-linux-programmers/),
        // as it will have been overwritten. For our use case, though, using
        // regs[0] is fine, as we are always called on syscall entry and never
        // on exit.
        user_regs_.regs[0], user_regs_.regs[1], user_regs_.regs[2],
        user_regs_.regs[3], user_regs_.regs[4], user_regs_.regs[5],
    };
    auto sp = user_regs_.sp;
    auto ip = user_regs_.pc;
    // NT_ARM_SYSTEM_CALL will be cleared already on newer kernels on process
    // exit. Assume non-compat syscall and take the syscall number from x8 in
    // such situation.
    const int syscall_nr = syscall_number_ == -1
                               ? static_cast<int>(user_regs_.regs[8])
                               : syscall_number_;
    return Syscall(syscall_arch, syscall_nr, args, pid_, sp, ip);
  }
#elif defined(SAPI_ARM)
  if (ABSL_PREDICT_TRUE(syscall_arch == sapi::cpu::kArm)) {
    Syscall::Args args = {
        user_regs_.orig_x0, user_regs_.regs[1], user_regs_.regs[2],
        user_regs_.regs[3], user_regs_.regs[4], user_regs_.regs[5],
    };
    auto sp = user_regs_.regs[13];
    auto ip = user_regs_.pc;
    return Syscall(syscall_arch, user_regs_.regs[7], args, pid_, sp, ip);
  }
#elif defined(SAPI_RISCV64)
  if (ABSL_PREDICT_TRUE(syscall_arch == sapi::cpu::kRiscv64)) {
    Syscall::Args args = {
        orig_a0_,      user_regs_.a1, user_regs_.a2,
        user_regs_.a3, user_regs_.a4, user_regs_.a5,
    };
    auto sp = user_regs_.sp;
    auto ip = user_regs_.pc;
    return Syscall(syscall_arch, user_regs_.a7, args, pid_, sp, ip);
  }
#endif
  return Syscall(pid_);
}

int64_t Regs::GetReturnValue(sapi::cpu::Architecture syscall_arch) const {
#if defined(SAPI_X86_64)
  if (ABSL_PREDICT_TRUE(syscall_arch == sapi::cpu::kX8664)) {
    return static_cast<int64_t>(user_regs_.rax);
  }
  if (syscall_arch == sapi::cpu::kX86) {
    return static_cast<int32_t>(user_regs_.rax & 0xFFFFFFFF);
  }
#elif defined(SAPI_PPC64_LE)
  if (ABSL_PREDICT_TRUE(syscall_arch == sapi::cpu::kPPC64LE)) {
    return static_cast<int64_t>(user_regs_.gpr[3]);
  }
#elif defined(SAPI_ARM64)
  if (ABSL_PREDICT_TRUE(syscall_arch == sapi::cpu::kArm64)) {
    return static_cast<int64_t>(user_regs_.regs[0]);
  }
#elif defined(SAPI_ARM)
  if (ABSL_PREDICT_TRUE(syscall_arch == sapi::cpu::kArm)) {
    return static_cast<int32_t>(user_regs_.regs[0]);
  }
#elif defined(SAPI_RISCV64)
  if (ABSL_PREDICT_TRUE(syscall_arch == sapi::cpu::kRiscv64)) {
    return static_cast<int64_t>(user_regs_.a0);
  }
#endif
  return -1;
}

}  // namespace sandbox2
