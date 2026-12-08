#include "sandboxed_api/sandbox2/regs.h"

#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/log/check.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "sandboxed_api/config.h"
#include "sandboxed_api/sandbox2/sanitizer.h"
#include "sandboxed_api/sandbox2/syscall.h"
#include "sandboxed_api/sandbox2/util.h"
#include "sandboxed_api/sandbox2/util/bpf_helper.h"

namespace sandbox2 {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;
using ::testing::Not;

#define __WPTRACEEVENT(x) ((x & 0xff0000) >> 16)

TEST(RegsTest, SkipSyscallWorks) {
  std::vector<sock_filter> policy = {
      LOAD_SYSCALL_NR,
      JEQ32(__NR_getpid, TRACE(0)),
      ALLOW,
  };
  sock_fprog prog = {
      .len = static_cast<uint8_t>(policy.size()),
      .filter = policy.data(),
  };
  // Create socketpair for synchronization
  int sv[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
  // Fork a child process to run the syscalls in.
  pid_t ppid = util::Syscall(__NR_gettid);
  pid_t pid = fork();
  ASSERT_NE(pid, -1);
  char c = 'C';
  if (pid == 0) {
    // Get ready for being ptraced.
    sanitizer::WaitForSanitizer();
    CHECK_EQ(prctl(PR_SET_DUMPABLE, 1), 0);
    prctl(PR_SET_PTRACER, ppid);
    CHECK_EQ(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0), 0);
    CHECK_EQ(prctl(PR_SET_KEEPCAPS, 0), 0);
    // Notify parent that we're ready for ptrace.
    CHECK_EQ(write(sv[0], &c, 1), 1);
    // Apply seccomp policy
    CHECK_EQ(util::Syscall(__NR_seccomp, SECCOMP_SET_MODE_FILTER, 0,
                           reinterpret_cast<uintptr_t>(&prog)),
             0);
    // Wait for tracer to be attached.
    CHECK_EQ(read(sv[0], &c, 1), 1);
    // Run the test syscall
    errno = 0;
    util::Syscall(__NR_getpid, 123, reinterpret_cast<uintptr_t>(&c), 1);
    _Exit(errno == ENOENT ? 0 : 1);
  }
  // Wait for child to be ready for ptrace
  ASSERT_EQ(read(sv[1], &c, 1), 1);
  ASSERT_EQ(ptrace(PTRACE_SEIZE, pid, 0, PTRACE_O_TRACESECCOMP), 0);
  // Notify child it has been ptraced.
  ASSERT_EQ(write(sv[1], &c, 1), 1);
  // Wait for seccomp TRACE stop
  int status;
  ASSERT_EQ(waitpid(pid, &status, __WNOTHREAD | __WALL | WUNTRACED), pid);
  ASSERT_TRUE(WIFSTOPPED(status));
  ASSERT_EQ(__WPTRACEEVENT(status), PTRACE_EVENT_SECCOMP);
  // Fetch the registers
  Regs regs(pid);
  ASSERT_THAT(regs.Fetch(), IsOk());
  // Check syscall arguments
  Syscall syscall = regs.ToSyscall(sapi::host_cpu::Architecture());
  EXPECT_EQ(syscall.nr(), __NR_getpid);
  EXPECT_EQ(syscall.args()[0], 123);
  EXPECT_EQ(syscall.args()[1], reinterpret_cast<uintptr_t>(&c));
  EXPECT_EQ(syscall.args()[2], 1);
  // Skip syscall
  ASSERT_THAT(regs.SkipSyscallReturnValue(-ENOENT), IsOk());
  // Continue&detach the child process
  ASSERT_EQ(ptrace(PTRACE_DETACH, pid, 0, 0), 0);
  // Wait for the child to exit
  ASSERT_EQ(waitpid(pid, &status, __WNOTHREAD | __WALL | WUNTRACED), pid);
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 0);
}

TEST(RegsTest, SkipSyscallDoesNotExecuteSyscall) {
  std::vector<sock_filter> policy = {
      LOAD_SYSCALL_NR,
      JEQ32(__NR_close, TRACE(0)),
      ALLOW,
  };
  sock_fprog prog = {
      .len = static_cast<uint16_t>(policy.size()),
      .filter = policy.data(),
  };
  int sv[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
  int test_pipe[2];
  ASSERT_EQ(pipe(test_pipe), 0);
  pid_t ppid = util::Syscall(__NR_gettid);
  pid_t pid = fork();
  ASSERT_NE(pid, -1);
  char c = 'C';
  if (pid == 0) {
    sanitizer::WaitForSanitizer();
    CHECK_EQ(prctl(PR_SET_DUMPABLE, 1), 0);
    prctl(PR_SET_PTRACER, ppid);
    CHECK_EQ(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0), 0);
    CHECK_EQ(prctl(PR_SET_KEEPCAPS, 0), 0);
    CHECK_EQ(write(sv[0], &c, 1), 1);
    CHECK_EQ(util::Syscall(__NR_seccomp, SECCOMP_SET_MODE_FILTER, 0,
                           reinterpret_cast<uintptr_t>(&prog)),
             0);
    CHECK_EQ(read(sv[0], &c, 1), 1);
    errno = 0;
    int64_t ret = util::Syscall(__NR_close, test_pipe[0]);
    int saved_errno = errno;
    bool fd_still_open = fcntl(test_pipe[0], F_GETFD) != -1;
    _Exit(ret == -1 && saved_errno == EPERM && fd_still_open ? 0 : 1);
  }
  ASSERT_EQ(read(sv[1], &c, 1), 1);
  ASSERT_EQ(ptrace(PTRACE_SEIZE, pid, 0, PTRACE_O_TRACESECCOMP), 0);
  ASSERT_EQ(write(sv[1], &c, 1), 1);
  int status;
  ASSERT_EQ(waitpid(pid, &status, __WNOTHREAD | __WALL | WUNTRACED), pid);
  ASSERT_TRUE(WIFSTOPPED(status));
  ASSERT_EQ(__WPTRACEEVENT(status), PTRACE_EVENT_SECCOMP);
  Regs regs(pid);
  ASSERT_THAT(regs.Fetch(), IsOk());
  Syscall syscall = regs.ToSyscall(sapi::host_cpu::Architecture());
  EXPECT_EQ(syscall.nr(), __NR_close);
  EXPECT_EQ(syscall.args()[0], static_cast<uint64_t>(test_pipe[0]));
  ASSERT_THAT(regs.SkipSyscallReturnValue(-EPERM), IsOk());
  ASSERT_EQ(ptrace(PTRACE_DETACH, pid, 0, 0), 0);
  ASSERT_EQ(waitpid(pid, &status, __WNOTHREAD | __WALL | WUNTRACED), pid);
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 0);
  close(test_pipe[0]);
  close(test_pipe[1]);
  close(sv[0]);
  close(sv[1]);
}

TEST(RegsTest, SkipSyscallFailsForUntracedPid) {
  Regs regs(0);
  EXPECT_THAT(regs.SkipSyscallReturnValue(-EPERM), Not(IsOk()));
}

TEST(RegsTest, FetchSeccompSyscallInfoWorks) {
  std::vector<sock_filter> policy = {
      LOAD_SYSCALL_NR,
      JEQ32(__NR_getpid, TRACE(0)),
      ALLOW,
  };
  sock_fprog prog = {
      .len = static_cast<uint16_t>(policy.size()),
      .filter = policy.data(),
  };
  int sv[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
  pid_t ppid = util::Syscall(__NR_gettid);
  pid_t pid = fork();
  ASSERT_NE(pid, -1);
  char c = 'C';
  if (pid == 0) {
    sanitizer::WaitForSanitizer();
    CHECK_EQ(prctl(PR_SET_DUMPABLE, 1), 0);
    prctl(PR_SET_PTRACER, ppid);
    CHECK_EQ(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0), 0);
    CHECK_EQ(prctl(PR_SET_KEEPCAPS, 0), 0);
    CHECK_EQ(write(sv[0], &c, 1), 1);
    CHECK_EQ(util::Syscall(__NR_seccomp, SECCOMP_SET_MODE_FILTER, 0,
                           reinterpret_cast<uintptr_t>(&prog)),
             0);
    CHECK_EQ(read(sv[0], &c, 1), 1);
    util::Syscall(__NR_getpid, 123, reinterpret_cast<uintptr_t>(&c), 1);
    _Exit(0);
  }
  ASSERT_EQ(read(sv[1], &c, 1), 1);
  ASSERT_EQ(ptrace(PTRACE_SEIZE, pid, 0, PTRACE_O_TRACESECCOMP), 0);
  ASSERT_EQ(write(sv[1], &c, 1), 1);
  int status;
  ASSERT_EQ(waitpid(pid, &status, __WNOTHREAD | __WALL | WUNTRACED), pid);
  ASSERT_TRUE(WIFSTOPPED(status));
  ASSERT_EQ(__WPTRACEEVENT(status), PTRACE_EVENT_SECCOMP);

  absl::StatusOr<Syscall> syscall = Regs::FetchSeccompSyscallInfo(pid);
  ASSERT_THAT(syscall, IsOk());
  EXPECT_EQ(syscall->arch(), Syscall::GetHostArch());
  EXPECT_EQ(syscall->nr(), __NR_getpid);
  EXPECT_EQ(syscall->args()[0], 123);
  EXPECT_EQ(syscall->args()[1], reinterpret_cast<uintptr_t>(&c));
  EXPECT_EQ(syscall->args()[2], 1);

  ASSERT_EQ(ptrace(PTRACE_DETACH, pid, 0, 0), 0);
  ASSERT_EQ(waitpid(pid, &status, __WNOTHREAD | __WALL | WUNTRACED), pid);
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 0);
  close(sv[0]);
  close(sv[1]);
}

#ifdef SAPI_X86_64
TEST(RegsTest, FetchSeccompSyscallInfoIgnoresEventMsgOnCompatSyscall) {
  std::vector<sock_filter> policy = {
      LOAD_ARCH,
      JEQ32(AUDIT_ARCH_I386, TRACE(sapi::cpu::kX8664)),
      ALLOW,
  };
  sock_fprog prog = {
      .len = static_cast<uint16_t>(policy.size()),
      .filter = policy.data(),
  };
  int sv[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
  pid_t ppid = util::Syscall(__NR_gettid);
  pid_t pid = fork();
  ASSERT_NE(pid, -1);
  char c = 'C';
  if (pid == 0) {
    sanitizer::WaitForSanitizer();
    CHECK_EQ(prctl(PR_SET_DUMPABLE, 1), 0);
    prctl(PR_SET_PTRACER, ppid);
    CHECK_EQ(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0), 0);
    CHECK_EQ(prctl(PR_SET_KEEPCAPS, 0), 0);
    CHECK_EQ(write(sv[0], &c, 1), 1);
    CHECK_EQ(util::Syscall(__NR_seccomp, SECCOMP_SET_MODE_FILTER, 0,
                           reinterpret_cast<uintptr_t>(&prog)),
             0);
    CHECK_EQ(read(sv[0], &c, 1), 1);
    int64_t result;
    asm("movq $1, %%rax\n"
        "movq $42, %%rbx\n"
        "int $0x80\n"
        "movq %%rax, %0\n"
        : "=r"(result)
        :
        : "rax", "rbx");
    _Exit(result == -ENOSYS ? 0 : 1);
  }
  ASSERT_EQ(read(sv[1], &c, 1), 1);
  ASSERT_EQ(
      ptrace(PTRACE_SEIZE, pid, 0, PTRACE_O_TRACESECCOMP | PTRACE_O_TRACEEXIT),
      0);
  ASSERT_EQ(write(sv[1], &c, 1), 1);
  int status;
  ASSERT_EQ(waitpid(pid, &status, __WNOTHREAD | __WALL | WUNTRACED), pid);
  ASSERT_TRUE(WIFSTOPPED(status));
  if (__WPTRACEEVENT(status) == PTRACE_EVENT_EXIT) {
    ASSERT_EQ(ptrace(PTRACE_DETACH, pid, 0, 0), 0);
    ASSERT_EQ(waitpid(pid, &status, __WNOTHREAD | __WALL | WUNTRACED), pid);
    close(sv[0]);
    close(sv[1]);
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
      GTEST_SKIP() << "Kernel rejects 32-bit compat syscalls before seccomp";
    }
    FAIL() << "Child exited before seccomp stop: status=" << status
           << " wifexited=" << WIFEXITED(status)
           << " wexitstatus=" << WEXITSTATUS(status)
           << " wifsignaled=" << WIFSIGNALED(status)
           << " wtermsig=" << WTERMSIG(status);
  }
  ASSERT_EQ(__WPTRACEEVENT(status), PTRACE_EVENT_SECCOMP);

  unsigned long event_msg = 0;  // NOLINT
  ASSERT_EQ(ptrace(PTRACE_GETEVENTMSG, pid, 0, &event_msg), 0);
  ASSERT_EQ(event_msg, sapi::cpu::kX8664);

  absl::StatusOr<Syscall> syscall = Regs::FetchSeccompSyscallInfo(pid);
  ASSERT_THAT(syscall, IsOk());
  EXPECT_EQ(syscall->arch(), sapi::cpu::kX86);
  EXPECT_EQ(syscall->nr(), 1);
  EXPECT_EQ(syscall->args()[0], 42);

  Regs regs(pid);
  ASSERT_THAT(regs.Fetch(), IsOk());
  ASSERT_THAT(regs.SkipSyscallReturnValue(-ENOSYS), IsOk());
  ASSERT_EQ(ptrace(PTRACE_DETACH, pid, 0, 0), 0);
  ASSERT_EQ(waitpid(pid, &status, __WNOTHREAD | __WALL | WUNTRACED), pid);
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 0);
  close(sv[0]);
  close(sv[1]);
}
#endif  // SAPI_X86_64

TEST(RegsTest, FetchSeccompSyscallInfoFailsAtExitStop) {
  int sv[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
  pid_t ppid = util::Syscall(__NR_gettid);
  pid_t pid = fork();
  ASSERT_NE(pid, -1);
  char c = 'C';
  if (pid == 0) {
    sanitizer::WaitForSanitizer();
    CHECK_EQ(prctl(PR_SET_DUMPABLE, 1), 0);
    prctl(PR_SET_PTRACER, ppid);
    CHECK_EQ(write(sv[0], &c, 1), 1);
    CHECK_EQ(read(sv[0], &c, 1), 1);
    _Exit(42);
  }
  ASSERT_EQ(read(sv[1], &c, 1), 1);
  ASSERT_EQ(ptrace(PTRACE_SEIZE, pid, 0, PTRACE_O_TRACEEXIT), 0);
  ASSERT_EQ(write(sv[1], &c, 1), 1);
  int status;
  ASSERT_EQ(waitpid(pid, &status, __WNOTHREAD | __WALL | WUNTRACED), pid);
  ASSERT_TRUE(WIFSTOPPED(status));
  ASSERT_EQ(__WPTRACEEVENT(status), PTRACE_EVENT_EXIT);

  EXPECT_THAT(Regs::FetchSeccompSyscallInfo(pid),
              StatusIs(absl::StatusCode::kFailedPrecondition));

  ASSERT_EQ(ptrace(PTRACE_DETACH, pid, 0, 0), 0);
  ASSERT_EQ(waitpid(pid, &status, __WNOTHREAD | __WALL | WUNTRACED), pid);
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 42);
  close(sv[0]);
  close(sv[1]);
}

TEST(RegsTest, FetchSeccompSyscallInfoFailsForUntracedPid) {
  EXPECT_THAT(Regs::FetchSeccompSyscallInfo(0),
              StatusIs(absl::StatusCode::kNotFound));
}

}  // namespace
}  // namespace sandbox2
