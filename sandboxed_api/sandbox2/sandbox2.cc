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

// Implementation file for the sandbox2::Sandbox class.

#include "sandboxed_api/sandbox2/sandbox2.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

#include "absl/base/call_once.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/time/time.h"
#include "sandboxed_api/sandbox2/buffer.h"
#include "sandboxed_api/sandbox2/comms.h"
#include "sandboxed_api/sandbox2/executor.h"
#include "sandboxed_api/sandbox2/forkserver.pb.h"
#include "sandboxed_api/sandbox2/monitor_base.h"
#include "sandboxed_api/sandbox2/monitor_ptrace.h"
#include "sandboxed_api/sandbox2/monitor_unotify.h"
#include "sandboxed_api/sandbox2/namespace.h"
#include "sandboxed_api/sandbox2/notify.h"
#include "sandboxed_api/sandbox2/policy.h"
#include "sandboxed_api/sandbox2/result.h"
#include "sandboxed_api/sandbox2/sandbox_config.h"
#include "sandboxed_api/sandbox2/stack_trace.h"
#include "sandboxed_api/sandbox2/util.h"
#include "sandboxed_api/util/fileops.h"

namespace sandbox2 {

namespace {

class Sandbox2Peer : public sandbox_internal::SandboxPeer {
 public:
  static std::unique_ptr<SandboxPeer> Spawn(std::unique_ptr<Executor> executor,
                                            std::unique_ptr<Policy> policy) {
    bool use_landlock =
        policy->GetNamespace() && policy->GetNamespace()->use_landlock();
    return std::make_unique<Sandbox2Peer>(std::move(executor),
                                          std::move(policy), use_landlock);
  }

  Sandbox2Peer(std::unique_ptr<Executor> executor,
               std::unique_ptr<Policy> policy, bool use_landlock)
      : sandbox_(std::move(executor), std::move(policy)) {
    if (!use_landlock) {
      if (absl::Status status = sandbox_.EnableUnotifyMonitor(); !status.ok()) {
        LOG(WARNING) << "Failed to enable unotify monitor: " << status;
      }
    }
    sandbox_.RunAsync();
  }

  Comms* comms() override { return sandbox_.comms(); }
  void Kill() override { sandbox_.Kill(); }
  Result AwaitResult() override { return sandbox_.AwaitResult(); }

 private:
  Sandbox2 sandbox_;
};

absl::StatusOr<sapi::file_util::fileops::FDCloser> CreateMemFdForSharedMemory(
    const SharedMemoryConfig& config) {
  uintptr_t flags = util::kMfdCloseOnExec | util::kMfdAllowSealing;
  // On non-prodkernels, we will just try to use THP using madvise.
  return util::CreateMemFd("s2_shared_memory", flags);
}

absl::StatusOr<std::unique_ptr<sandbox2::Buffer>> CreateSharedMemoryBuffer(
    const SharedMemoryConfig& config) {
  ABSL_ASSIGN_OR_RETURN(auto fd, CreateMemFdForSharedMemory(config));
  if (TEMP_FAILURE_RETRY(ftruncate(fd.get(), config.size)) < 0) {
    return absl::ErrnoToStatus(errno, "Could not truncate shared memory file");
  }

  ABSL_ASSIGN_OR_RETURN(std::unique_ptr<Buffer> buffer,
                        Buffer::CreateFromFd(std::move(fd)));
  if (config.enable_huge_pages) {
    if (madvise(buffer->data(), buffer->size(), MADV_HUGEPAGE) < 0) {
      return absl::ErrnoToStatus(errno, "Could not madvise huge pages");
    }
  }
  return buffer;
}
}  // namespace

absl::StatusOr<Result> Sandbox2::AwaitResultWithTimeout(
    absl::Duration timeout) {
  CHECK(monitor_ != nullptr) << "Sandbox was not launched yet";
  return monitor_->AwaitResultWithTimeout(timeout);
}

Result Sandbox2::AwaitResult() {
  return AwaitResultWithTimeout(absl::InfiniteDuration()).value();
}

bool Sandbox2::RunAsync() {
  CHECK(monitor_ == nullptr) << "Sandbox was launched already";
  Launch();

  // If the sandboxee setup failed we return 'false' here.
  if (monitor_->IsDone() &&
      monitor_->result().final_status() == Result::SETUP_ERROR) {
    return false;
  }
  return true;
}

void Sandbox2::Kill() {
  CHECK(monitor_ != nullptr) << "Sandbox was not launched yet";
  monitor_->Kill();
}

void Sandbox2::DumpStackTrace() {
  CHECK(monitor_ != nullptr) << "Sandbox was not launched yet";
  monitor_->DumpStackTrace();
}

bool Sandbox2::IsTerminated() const {
  CHECK(monitor_ != nullptr) << "Sandbox was not launched yet";
  return monitor_->IsDone();
}

void Sandbox2::set_walltime_limit(absl::Duration limit) const {
  CHECK(monitor_ != nullptr) << "Sandbox was not launched yet";
  monitor_->SetWallTimeLimit(limit);
}

void Sandbox2::Launch() {
  static absl::once_flag init_sandbox_peer_flag;
  absl::call_once(init_sandbox_peer_flag, []() {
    sandbox_internal::SandboxPeer::spawn_fn_ = Sandbox2Peer::Spawn;
  });

  monitor_ = CreateMonitor();
  if (testonly_override_version_) {
    monitor_->TestOnlyOverrideVersion(*testonly_override_version_);
  }
  monitor_->Launch();
}

absl::Status Sandbox2::EnableUnotifyMonitor() {
  if (notify_) {
    LOG(WARNING) << "Using unotify monitor with experimental support for "
                    "notifications. Notifications about signals via "
                    "EventSignal will not work.";
  }
  if (!policy_->GetNamespace()) {
    return absl::FailedPreconditionError(
        "Unotify monitor can only be used together with namespaces");
  }
  if (policy_->GetNamespace()->use_landlock()) {
    return absl::FailedPreconditionError(
        "Using unotify monitor with Landlock mode is not "
        "fully supported yet (e.g. orphaned double-forked session "
        "leaders may outlive sandbox teardown).");
  }
  if (policy_->collect_stacktrace_on_signal()) {
    return absl::FailedPreconditionError(
        "Unotify monitor cannot collect stack traces on signal");
  }

  if (policy_->collect_stacktrace_on_exit()) {
    return absl::FailedPreconditionError(
        "Unotify monitor cannot collect stack traces on normal exit");
  }
  use_unotify_monitor_ = true;
  return absl::OkStatus();
}

absl::Status Sandbox2::EnableSharedMemoryComms(size_t shared_memory_size) {
  if (monitor_ != nullptr) {
    return absl::FailedPreconditionError("Sandbox was already launched");
  }
  if (executor_->is_pre_execve_sandboxing_enabled()) {
    return absl::FailedPreconditionError(
        "Shared memory comms should be enabled manually in pre-execve mode");
  }
  if (shared_memory_size < kDefaultCommsSharedMemorySize) {
    return absl::InvalidArgumentError(
        absl::StrCat("Shared memory size must be at least ",
                     kDefaultCommsSharedMemorySize, " bytes"));
  }
  shared_memory_comms_size_ = shared_memory_size;
  return absl::OkStatus();
}

absl::Status Sandbox2::EnableSharedMountNamespace() {
  if (monitor_ != nullptr) {
    return absl::FailedPreconditionError("Sandbox was already launched");
  }
  if (!policy_->namespace_) {
    return absl::FailedPreconditionError(
        "Shared mount namespace can only be used together with namespaces");
  }
  if (policy_->namespace_->use_landlock()) {
    return absl::FailedPreconditionError(
        "Shared mount namespace is not supported together with Landlock mode");
  }
  Namespace& ns = *policy_->namespace_;
  if (ns.netns_config() != NETNS_MODE_SHARED_PER_FORKSERVER &&
      ns.netns_config() != NETNS_MODE_NONE) {
    return absl::FailedPreconditionError(
        "Shared mount namespace requires UseForkServerSharedNetNs() or "
        "UnrestrictedNetworking()");
  }
  ABSL_RETURN_IF_ERROR(ns.mounts().EnableSharedMountNamespace());
  return absl::OkStatus();
}

absl::StatusOr<const Buffer*> Sandbox2::CreateSharedMemoryMapping(
    const SharedMemoryConfig& config) {
  if (monitor_ != nullptr) {
    return absl::FailedPreconditionError("Sandbox was already launched");
  }
  if (shared_memory_buffer_ != nullptr) {
    return absl::FailedPreconditionError("Shared memory was already created");
  }
  ABSL_ASSIGN_OR_RETURN(auto buffer, CreateSharedMemoryBuffer(config));

  // Seal the shared memory file descriptor to prevent the sandboxee from
  // growing or shrinking it.
  if (fcntl(buffer->fd(), F_ADD_SEALS,
            F_SEAL_SEAL | F_SEAL_GROW | F_SEAL_SHRINK) < 0) {
    return absl::ErrnoToStatus(errno,
                               "Could not seal shared memory file descriptor");
  }
  executor_->ipc()->MapDupedFd(buffer->fd(), "s2_shared_memory");
  shared_memory_buffer_ = std::move(buffer);
  return shared_memory_buffer_.get();
}

std::unique_ptr<MonitorBase> Sandbox2::CreateMonitor() {
  if (!notify_) {
    notify_ = std::make_unique<Notify>();
  }
  if (use_unotify_monitor_) {
    return std::make_unique<UnotifyMonitor>(executor_.get(), policy_.get(),
                                            notify_.get(),
                                            shared_memory_comms_size_);
  }
  return std::make_unique<PtraceMonitor>(
      executor_.get(), policy_.get(), notify_.get(), shared_memory_comms_size_);
}

}  // namespace sandbox2
