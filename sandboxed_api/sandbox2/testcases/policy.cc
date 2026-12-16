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

// A binary that tries x86_64 compat syscalls, ptrace and clone untraced.

#include <linux/audit.h>
#include <linux/bpf_common.h>
#include <linux/filter.h>
#include <linux/prctl.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "sandboxed_api/config.h"

#ifdef SAPI_X86_64
void TestAMD64SyscallMismatch() {
  int64_t result;

  // exit() is allowed, but not if called via 32-bit syscall.
  asm("movq $1, %%rax\n"   // __NR_exit: 1 in 32-bit (60 in 64-bit)
      "movq $42, %%rbx\n"  // int error_code: 42
      "int $0x80\n"
      "movq %%rax, %0\n"
      : "=r"(result)
      :
      : "rax", "rbx");
  exit(-result);
}

void TestAMD64SyscallMismatchFs() {
  int64_t result;
  char filename[] = "/etc/passwd";

  // access("/etc/passwd") is allowed, but not if called via 32-bit syscall.
  asm("movq $33, %%rax\n"  // __NR_access: 33 in 32-bit (21 in 64-bit)
      "movq %1, %%rbx\n"   // const char* filename: /etc/passwd
      "movq $0, %%rcx\n"   // int mode: F_OK (0), test for existence
      "int $0x80\n"
      "movq %%rax, %0\n"
      : "=r"(result)
      : "g"(filename)
      : "rax", "rbx", "rcx");
  exit(-result);
}
#endif

void TestPtraceDenied() {
  ptrace(PTRACE_SEIZE, getppid(), 0, 0);

  printf("Syscall violation should have been discovered by now\n");
  exit(EXIT_FAILURE);
}

void TestPtraceBlocked() {
  int result = ptrace(PTRACE_SEIZE, getppid(), 0, 0);

  if (result != -1 || errno != EPERM) {
    printf("System call should have been blocked\n");
    exit(EXIT_FAILURE);
  }
}

void TestBpfBlocked() {
  int result = syscall(__NR_bpf, 0, nullptr, 0);

  if (result != -1 || errno != EPERM) {
    printf("System call should have been blocked\n");
    exit(EXIT_FAILURE);
  }
}

void TestCloneUntraced() {
  syscall(__NR_clone, static_cast<uintptr_t>(CLONE_UNTRACED), nullptr, nullptr,
          nullptr, static_cast<uintptr_t>(0));

  printf("Syscall violation should have been discovered by now\n");
  exit(EXIT_FAILURE);
}

void TestBpf() {
  syscall(__NR_bpf, 0, nullptr, 0);

  printf("Syscall violation should have been discovered by now\n");
  exit(EXIT_FAILURE);
}

void TestSafeBpf() {
#define BPF_MAP_LOOKUP_ELEM 1
  // This call (if allowed) will return an error. We not interested in that
  // here, we just want to check whether this call is allowed.
  errno = 0;
  syscall(__NR_bpf, BPF_MAP_LOOKUP_ELEM, nullptr, 0);
  if (errno == EPERM) {
    printf("System call should not have been blocked\n");
    exit(EXIT_FAILURE);
  }
}

void TestIsatty() { isatty(0); }

void TestSyscall(int syscall_number, int arg, int expected_errno) {
  if (syscall(syscall_number, arg) != -1) {
    printf("Expected syscall %d to fail\n", syscall_number);
    exit(EXIT_FAILURE);
  }
  if (errno != expected_errno) {
    printf("Expected errno %d, got %d\n", expected_errno, errno);
    exit(EXIT_FAILURE);
  }
}

#ifdef SAPI_X86_64
void TestSpeculationAllowed() {
  int res = prctl(PR_GET_SPECULATION_CTRL, PR_SPEC_STORE_BYPASS, 0, 0, 0);
  if (res == -1) {
    printf("prctl(R_GET_SPECULATION_CTRL, PR_SPEC_STORE_BYPASS) failed: %d\n",
           errno);
  } else if (res == PR_SPEC_NOT_AFFECTED) {
    printf("CPU not affected for PR_SPEC_STORE_BYPASS");
  } else if ((res & ~(PR_SPEC_PRCTL)) != PR_SPEC_ENABLE) {
    printf(
        "PR_SPEC_STORE_BYPASS speculation disabled when it should not have "
        "been: %d\n",
        res);
    exit(EXIT_FAILURE);
  }
  res = prctl(PR_GET_SPECULATION_CTRL, PR_SPEC_INDIRECT_BRANCH, 0, 0, 0);
  if (res == -1) {
    printf(
        "prctl(R_GET_SPECULATION_CTRL, PR_SPEC_INDIRECT_BRANCH) failed: %d\n",
        errno);
  } else if (res == PR_SPEC_NOT_AFFECTED) {
    printf("CPU not affected for PR_SPEC_INDIRECT_BRANCH");
  } else if ((res & ~(PR_SPEC_PRCTL)) != PR_SPEC_ENABLE) {
    printf(
        "PR_SPEC_INDIRECT_BRANCH speculation disabled when it should not have "
        "been: %d\n",
        res);
    exit(EXIT_FAILURE);
  }
}

void TestSpeculationBlocked() {
  int res = prctl(PR_GET_SPECULATION_CTRL, PR_SPEC_STORE_BYPASS, 0, 0, 0);
  if (res == -1) {
    printf("prctl(R_GET_SPECULATION_CTRL, PR_SPEC_STORE_BYPASS) failed: %d\n",
           errno);
  } else if (res == PR_SPEC_NOT_AFFECTED) {
    printf("CPU not affected for PR_SPEC_STORE_BYPASS");
  } else if ((res & ~(PR_SPEC_PRCTL)) != PR_SPEC_FORCE_DISABLE) {
    printf(
        "PR_SPEC_STORE_BYPASS speculation enabled when it should not have "
        "been: %d\n",
        res);
    exit(EXIT_FAILURE);
  }
  res = prctl(PR_GET_SPECULATION_CTRL, PR_SPEC_INDIRECT_BRANCH, 0, 0, 0);
  if (res == -1) {
    printf(
        "prctl(R_GET_SPECULATION_CTRL, PR_SPEC_INDIRECT_BRANCH) failed: %d\n",
        errno);
  } else if (res == PR_SPEC_NOT_AFFECTED) {
    printf("CPU not affected for PR_SPEC_INDIRECT_BRANCH");
  } else if ((res & ~(PR_SPEC_PRCTL)) != PR_SPEC_FORCE_DISABLE) {
    printf(
        "PR_SPEC_INDIRECT_BRANCH speculation enabled when it should not have "
        "been: %d\n",
        res);
    exit(EXIT_FAILURE);
  }
}

void TestSpeculativeStoreBypassAllowed() {
  int res = prctl(PR_GET_SPECULATION_CTRL, PR_SPEC_STORE_BYPASS, 0, 0, 0);
  if (res == -1) {
    printf("prctl(PR_GET_SPECULATION_CTRL, PR_SPEC_STORE_BYPASS) failed: %d\n",
           errno);
  } else if (res == PR_SPEC_NOT_AFFECTED) {
    printf("CPU not affected for PR_SPEC_STORE_BYPASS");
  } else if ((res & ~(PR_SPEC_PRCTL)) != PR_SPEC_ENABLE) {
    printf(
        "PR_SPEC_STORE_BYPASS speculation disabled when it should not have "
        "been: %d\n",
        res);
    exit(EXIT_FAILURE);
  }
  res = prctl(PR_GET_SPECULATION_CTRL, PR_SPEC_INDIRECT_BRANCH, 0, 0, 0);
  if (res == -1) {
    printf(
        "prctl(PR_GET_SPECULATION_CTRL, PR_SPEC_INDIRECT_BRANCH) failed: %d\n",
        errno);
  } else if (res == PR_SPEC_NOT_AFFECTED) {
    printf("CPU not affected for PR_SPEC_INDIRECT_BRANCH");
  } else if ((res & ~(PR_SPEC_PRCTL)) != PR_SPEC_FORCE_DISABLE) {
    printf(
        "PR_SPEC_INDIRECT_BRANCH speculation enabled when it should not have "
        "been: %d\n",
        res);
    exit(EXIT_FAILURE);
  }
}

void TestStackedSeccompTraceHostArchCompatSyscall() {
  struct sock_filter filter[] = {
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
               static_cast<uint32_t>(offsetof(struct seccomp_data, arch))),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_I386, 0, 1),
      BPF_STMT(BPF_RET | BPF_K,
               SECCOMP_RET_TRACE | (sapi::cpu::kX8664 & SECCOMP_RET_DATA)),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
  };
  struct sock_fprog prog = {
      .len = static_cast<uint16_t>(sizeof(filter) / sizeof(filter[0])),
      .filter = filter,
  };
  if (syscall(__NR_seccomp, SECCOMP_SET_MODE_FILTER, 0, &prog) != 0) {
    printf("seccomp failed: %d\n", errno);
    exit(EXIT_FAILURE);
  }
  TestAMD64SyscallMismatch();
}
#endif  // SAPI_X86_64

void TestStackedSeccompTraceOutOfRangeData() {
  struct sock_filter filter[] = {
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
               static_cast<uint32_t>(offsetof(struct seccomp_data, nr))),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_personality, 0, 1),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRACE | 0xffff),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
  };
  struct sock_fprog prog = {
      .len = static_cast<uint16_t>(sizeof(filter) / sizeof(filter[0])),
      .filter = filter,
  };
  if (syscall(__NR_seccomp, SECCOMP_SET_MODE_FILTER, 0, &prog) != 0) {
    printf("seccomp failed: %d\n", errno);
    exit(EXIT_FAILURE);
  }
  syscall(__NR_personality, 0xffffffffUL);
  printf("Syscall violation should have been discovered by now\n");
  exit(EXIT_FAILURE);
}

void* MultithreadingWorker(void*) {
  int policy = 0;
  sched_param param = {};
  if (pthread_getschedparam(pthread_self(), &policy, &param) != 0) {
    printf("pthread_getschedparam failed\n");
    exit(EXIT_FAILURE);
  }
  if (sched_yield() != 0) {
    printf("sched_yield failed: %d\n", errno);
    exit(EXIT_FAILURE);
  }
  return nullptr;
}

void TestMultithreading() {
  pthread_t thread;
  if (pthread_create(&thread, nullptr, MultithreadingWorker, nullptr) != 0) {
    printf("pthread_create failed\n");
    exit(EXIT_FAILURE);
  }
  if (pthread_join(thread, nullptr) != 0) {
    printf("pthread_join failed\n");
    exit(EXIT_FAILURE);
  }
}

int main(int argc, char* argv[]) {
  // Disable buffering.
  setbuf(stdin, nullptr);
  setbuf(stdout, nullptr);
  setbuf(stderr, nullptr);

  if (argc < 2) {
    printf("argc < 3\n");
    return EXIT_FAILURE;
  }

  int testno = atoi(argv[1]);  // NOLINT
  switch (testno) {
#ifdef SAPI_X86_64
    case 1:
      TestAMD64SyscallMismatch();
      break;
    case 2:
      TestAMD64SyscallMismatchFs();
      break;
#endif
    case 3:
      TestPtraceDenied();
      break;
    case 4:
      TestCloneUntraced();
      break;
    case 5:
      TestBpf();
      break;
    case 6:
      TestIsatty();
      break;
    case 7:
      TestPtraceBlocked();
      [[fallthrough]];
    case 8:
      TestBpfBlocked();
      break;
    case 9:
      TestSafeBpf();
      break;
#ifdef SAPI_X86_64
    case 11:
      TestSpeculationAllowed();
      break;
    case 12:
      TestSpeculationBlocked();
      break;
#endif  // SAPI_X86_64
    case 13:
      TestSyscall(atoi(argv[2]), atoi(argv[3]), atoi(argv[4]));  // NOLINT
      break;
#ifdef SAPI_X86_64
    case 15:
      TestSpeculativeStoreBypassAllowed();
      break;
    case 16:
      TestStackedSeccompTraceHostArchCompatSyscall();
      break;
#endif  // SAPI_X86_64
    case 17:
      TestStackedSeccompTraceOutOfRangeData();
      break;
    case 18:
      TestMultithreading();
      break;
    default:
      printf("Unknown test: %d\n", testno);
      return EXIT_FAILURE;
  }

  printf("OK: All tests went OK\n");
  return EXIT_SUCCESS;
}
