#ifndef SANDBOXED_API_SANDBOX2_MONITOR_UNOTIFY_H_
#define SANDBOXED_API_SANDBOX2_MONITOR_UNOTIFY_H_

#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/sysinfo.h>
#include <sys/types.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/log/log.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "sandboxed_api/sandbox2/executor.h"
#include "sandboxed_api/sandbox2/monitor_base.h"
#include "sandboxed_api/sandbox2/notify.h"
#include "sandboxed_api/sandbox2/policy.h"
#include "sandboxed_api/sandbox2/result.h"
#include "sandboxed_api/sandbox2/util/seccomp_unotify.h"
#include "sandboxed_api/util/fileops.h"
#include "sandboxed_api/util/thread.h"

namespace sandbox2 {

class UnotifyMonitor : public MonitorBase {
 public:
  UnotifyMonitor(Executor* executor, Policy* policy, Notify* notify,
                 std::optional<size_t> shared_memory_comms_size = std::nullopt);
  ~UnotifyMonitor() override {
    Join();
    DestroyNetworkProxyServer();
  }

  void Kill() override {
    external_kill_request_flag_.clear(std::memory_order_relaxed);
    NotifyMonitor();
  }

  void DumpStackTrace() override {
    dump_stack_request_flag_.clear(std::memory_order_relaxed);
    NotifyMonitor();
  }

  void SetWallTimeLimit(absl::Duration limit) override {
    if (limit == absl::ZeroDuration()) {
      VLOG(1) << "Disarming walltime timer to ";
      deadline_millis_.store(0, std::memory_order_relaxed);
    } else {
      VLOG(1) << "Will set the walltime timer to " << limit;
      absl::Time deadline = absl::Now() + limit;
      deadline_millis_.store(absl::ToUnixMillis(deadline),
                             std::memory_order_relaxed);
      NotifyMonitor();
    }
  }

  void NotifyNetworkViolation() override { NotifyMonitor(); }

 private:
  // Custom deleter for req_ and resp_ members which need to allocate space
  // using malloc.
  struct StdFreeDeleter {
    void operator()(void* p) { std::free(p); }
  };

  struct ExitStatus {
    int code = 0;
    int status = 0;
  };

  // Waits for events from monitored clients and signals from the main process.
  void RunInternal() override;
  void Join() override;
  void Run();

  void ModifyPolicy(std::vector<sock_filter>& policy) override;
  void HandlePreSandboxCommsTermination() override;

  bool InitSetupUnotify();
  bool InitSetupNotifyEventFd();
  // Kills the main traced PID with SIGKILL.
  void KillSandboxee();
  void KillInit();

  void AllowSyscallViaUnotify(seccomp_notif req);
  void RespondErrnoViaUnotify(seccomp_notif req, int error_code);
  void HandleViolation(const Syscall& syscall);
  void HandleUnotify();
  absl::StatusOr<ExitStatus> ReadExitStatusFromStatusPipe();
  void SetExitStatusFromStatusPipe();

  void MaybeGetStackTrace(pid_t pid, Result::StatusEnum status);
  absl::StatusOr<std::vector<std::string>> GetStackTrace(pid_t pid);
  absl::StatusOr<std::vector<std::pair<pid_t, std::vector<std::string>>>>
  GetThreadStackTraces(pid_t pid);

  // Notifies monitor about a state change
  void NotifyMonitor();

  absl::Notification setup_notification_;
  sapi::file_util::fileops::FDCloser monitor_notify_fd_;
  // Original policy as configured by the user.
  std::vector<sock_filter> original_policy_;
  // Deadline in Unix millis
  std::atomic<int64_t> deadline_millis_{0};
  // False iff external kill is requested
  std::atomic_flag external_kill_request_flag_ = ATOMIC_FLAG_INIT;
  // False iff dump stack is requested
  std::atomic_flag dump_stack_request_flag_ = ATOMIC_FLAG_INIT;

  // Was external kill sent to the sandboxee
  bool external_kill_ = false;
  // Network violation occurred and process of killing sandboxee started
  bool network_violation_ = false;
  // Whether the sandboxee timed out
  bool timed_out_ = false;

  // Monitor thread object.
  sapi::Thread thread_;

  // Synchronizes monitor thread deletion and notifying the monitor.
  absl::Mutex notify_mutex_;

  util::SeccompUnotify seccomp_unotify_;
};

}  // namespace sandbox2

#endif  // SANDBOXED_API_SANDBOX2_MONITOR_UNOTIFY_H_
