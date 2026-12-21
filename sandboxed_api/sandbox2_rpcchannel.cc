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

#include "sandboxed_api/sandbox2_rpcchannel.h"

#include <sys/socket.h>
#include <sys/types.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/functional/any_invocable.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "absl/types/span.h"
#include "sandboxed_api/call.h"
#include "sandboxed_api/config.h"
#include "sandboxed_api/rpcchannel.h"
#include "sandboxed_api/sandbox2/comms.h"
#include "sandboxed_api/sandbox2/util.h"
#include "sandboxed_api/util/fileops.h"
#include "sandboxed_api/util/recursive_mutex.h"
#include "sandboxed_api/var_type.h"

namespace sapi {
using sapi::file_util::fileops::FDCloser;

Sandbox2RPCChannel::Sandbox2RPCChannel(sandbox2::Comms* comms, pid_t pid)
    : comms_(comms),
      pid_(pid),
      callback_table_(std::make_shared<CallbackTable>()) {}

Sandbox2RPCChannel::Sandbox2RPCChannel(
    std::unique_ptr<sandbox2::Comms> comms, pid_t pid, uint64_t session_id,
    std::shared_ptr<CallbackTable> callback_table)
    : RPCChannel(session_id),
      owned_comms_(std::move(comms)),
      comms_(owned_comms_.get()),
      pid_(pid),
      callback_table_(std::move(callback_table)) {}

Sandbox2RPCChannel::~Sandbox2RPCChannel() = default;

absl::Status Sandbox2RPCChannel::Call(const FuncCall& call, uint32_t tag,
                                      FuncRet* ret, v::Type exp_type) {
  RecursiveMutexLock lock(mutex_);
  ABSL_ASSIGN_OR_RETURN(*ret, Exchange(tag, &call, sizeof(call), exp_type));
  return absl::OkStatus();
}

absl::StatusOr<FuncRet> Sandbox2RPCChannel::Exchange(uint32_t tag,
                                                     const void* data,
                                                     size_t len,
                                                     v::Type exp_type) {
  uint32_t recv_tag;
  std::vector<uint8_t> recv_value;
  if (!comms_->ExchangeTLV(
          tag, absl::MakeSpan(static_cast<const uint8_t*>(data), len),
          &recv_tag, &recv_value)) {
    return absl::UnavailableError("Exchanging TLV value failed");
  }

  while (recv_tag == comms::kMsgCallback) {
    if (recv_value.size() != sizeof(CallbackRequest)) {
      return absl::UnavailableError(
          "Received incorrect length for CallbackRequest");
    }
    CallbackRequest req;
    memcpy(&req, recv_value.data(), sizeof(CallbackRequest));

    uint64_t ret = 0;
    std::shared_ptr<CallbackSlot> slot;
    if (req.index < kMaxCallbacks) {
      absl::MutexLock table_lock(callback_table_->mu);
      slot = callback_table_->slots[req.index];
    }
    if (slot != nullptr) {
      RecursiveMutexLock slot_lock(slot->mu);
      ret = slot->cb(req.args);
    } else {
      LOG(ERROR) << "Callback index " << req.index << " not registered or null";
    }

    CallbackResponse resp;
    resp.ret = ret;

    if (!comms_->ExchangeTLV(
            comms::kMsgCallbackRet,
            absl::MakeSpan(reinterpret_cast<const uint8_t*>(&resp),
                           sizeof(resp)),
            &recv_tag, &recv_value)) {
      return absl::UnavailableError("Callback response ExchangeTLV failed");
    }
  }

  if (recv_tag != comms::kMsgReturn) {
    LOG(ERROR) << "recv_tag != kMsgReturn (" << recv_tag
               << " != " << comms::kMsgReturn << ")";
    return absl::UnavailableError("Received unexpected tag");
  }
  if (recv_value.size() != sizeof(FuncRet)) {
    LOG(ERROR) << "recv_value.size() != sizeof(FuncRet) (" << recv_value.size()
               << " != " << sizeof(FuncRet) << ")";
    return absl::UnavailableError("Received incorrect length");
  }
  FuncRet ret;
  memcpy(&ret, recv_value.data(), sizeof(FuncRet));
  if (ret.ret_type != exp_type &&
      !(exp_type == v::Type::kFd && ret.ret_type == v::Type::kInt)) {
    LOG(ERROR) << "FuncRet->type != exp_type (" << ret.ret_type
               << " != " << exp_type << ")";
    return absl::UnavailableError("Received TLV has incorrect return type");
  }
  if (!ret.success) {
    LOG(ERROR) << "FuncRet->success == false";
    return absl::UnavailableError("Function call failed");
  }
  return ret;
}

absl::StatusOr<FuncRet> Sandbox2RPCChannel::Return(v::Type exp_type) {
  uint32_t tag;
  size_t len;
  FuncRet ret;
  if (!comms_->RecvTLV(&tag, &len, &ret, sizeof(ret), comms::kMsgReturn)) {
    return absl::UnavailableError("Receiving TLV value failed");
  }
  if (len != sizeof(FuncRet)) {
    LOG(ERROR) << "len != sizeof(FuncReturn) (" << len
               << " != " << sizeof(FuncRet) << ")";
    return absl::UnavailableError("Received TLV has incorrect length");
  }
  if (!ret.success) {
    LOG(ERROR) << "FuncRet->success == false";
    return absl::UnavailableError("Function call failed");
  }
  if (ret.ret_type != exp_type &&
      !(exp_type == v::Type::kFd && ret.ret_type == v::Type::kInt)) {
    LOG(ERROR) << "FuncRet->type != exp_type (" << ret.ret_type
               << " != " << exp_type << ")";
    return absl::UnavailableError("Received TLV has incorrect return type");
  }
  return ret;
}

absl::Status Sandbox2RPCChannel::Allocate(size_t size, void** addr,
                                          bool disable_shared_memory) {
  RecursiveMutexLock lock(mutex_);
  ABSL_ASSIGN_OR_RETURN(auto fret, Exchange(comms::kMsgAllocate, &size,
                                            sizeof(size), v::Type::kPointer));
  *addr = reinterpret_cast<void*>(fret.int_val);
  return absl::OkStatus();
}

absl::Status Sandbox2RPCChannel::Reallocate(void* old_addr, size_t size,
                                            void** new_addr) {
  RecursiveMutexLock lock(mutex_);
  comms::ReallocRequest req = {
      .old_addr = reinterpret_cast<uintptr_t>(old_addr),
      .size = size,
  };

  auto fret =
      Exchange(comms::kMsgReallocate, &req, sizeof(req), v::Type::kPointer);
  if (!fret.ok()) {
    *new_addr = nullptr;
    return absl::UnavailableError(absl::StrCat(
        "Reallocate() failed on the remote side: ", fret.status().message()));
  }
  *new_addr = reinterpret_cast<void*>(fret->int_val);
  return absl::OkStatus();
}

absl::Status Sandbox2RPCChannel::Free(void* addr) {
  RecursiveMutexLock lock(mutex_);
  uintptr_t remote = reinterpret_cast<uintptr_t>(addr);
  return Exchange(comms::kMsgFree, &remote, sizeof(remote), v::Type::kVoid)
      .status();
}

absl::StatusOr<size_t> Sandbox2RPCChannel::CopyFromSandbox(
    uintptr_t ptr, absl::Span<char> data) {
  return sandbox2::util::ReadBytesFromPidInto(pid_, ptr, data);
}

absl::StatusOr<size_t> Sandbox2RPCChannel::CopyToSandbox(
    uintptr_t remote_ptr, absl::Span<const char> data) {
  ABSL_ASSIGN_OR_RETURN(
      size_t ret, sandbox2::util::WriteBytesToPidFrom(pid_, remote_ptr, data));
  ABSL_RETURN_IF_ERROR(
      MarkMemoryInit(reinterpret_cast<void*>(remote_ptr), data.size()));
  return ret;
}

absl::Status Sandbox2RPCChannel::Symbol(const char* symname, void** addr) {
  RecursiveMutexLock lock(mutex_);
  ABSL_ASSIGN_OR_RETURN(
      auto fret, Exchange(comms::kMsgSymbol, symname, strlen(symname) + 1,
                          v::Type::kPointer));
  *addr = reinterpret_cast<void*>(fret.int_val);
  return absl::OkStatus();
}

absl::Status Sandbox2RPCChannel::Exit() {
  RecursiveMutexLock lock(mutex_);
  if (comms_->IsTerminated()) {
    VLOG(2) << "Comms channel already terminated";
    return absl::OkStatus();
  }

  // Try the RPC exit sequence. But, the only thing that matters as a success
  // indicator is whether the Comms channel had been closed
  comms_->SendTLV(comms::kMsgExit, 0, nullptr);
  return absl::OkStatus();
}

absl::Status Sandbox2RPCChannel::SendFD(int local_fd, int* remote_fd) {
  RecursiveMutexLock lock(mutex_);
  if (!comms_->SendTLV(comms::kMsgSendFd, 0, nullptr)) {
    return absl::UnavailableError("Sending TLV value failed");
  }
  if (!comms_->SendFD(local_fd)) {
    return absl::UnavailableError("Sending FD failed");
  }

  ABSL_ASSIGN_OR_RETURN(auto fret, Return(v::Type::kInt));
  if (!fret.success) {
    return absl::UnavailableError("SendFD failed on the remote side");
  }
  *remote_fd = fret.int_val;
  return absl::OkStatus();
}

absl::Status Sandbox2RPCChannel::RecvFD(int remote_fd, int* local_fd) {
  RecursiveMutexLock lock(mutex_);
  if (!comms_->SendTLV(comms::kMsgRecvFd, sizeof(remote_fd), &remote_fd)) {
    return absl::UnavailableError("Sending TLV value failed");
  }

  FDCloser fd;
  if (!comms_->RecvFD(&fd)) {
    return absl::UnavailableError("Receving FD failed");
  }

  ABSL_ASSIGN_OR_RETURN(auto fret, Return(v::Type::kVoid));
  if (!fret.success) {
    return absl::UnavailableError("RecvFD failed on the remote side");
  }
  *local_fd = fd.Release();
  return absl::OkStatus();
}

absl::Status Sandbox2RPCChannel::Close(int remote_fd) {
  RecursiveMutexLock lock(mutex_);
  ABSL_RETURN_IF_ERROR(
      Exchange(comms::kMsgClose, &remote_fd, sizeof(remote_fd), v::Type::kVoid)
          .status());
  return absl::OkStatus();
}

absl::StatusOr<std::unique_ptr<RPCChannel>> Sandbox2RPCChannel::SpawnThread() {
  int sv[2];
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) < 0) {
    return absl::ErrnoToStatus(errno, "socketpair failed");
  }
  sapi::file_util::fileops::FDCloser host_fd(sv[0]);
  sapi::file_util::fileops::FDCloser sandboxee_fd(sv[1]);

  {
    RecursiveMutexLock lock(mutex_);
    if (!comms_->SendTLV(comms::kMsgSpawnThread, 0, nullptr)) {
      return absl::UnavailableError("Sending spawn thread TLV failed");
    }
    if (!comms_->SendFD(sandboxee_fd.get())) {
      return absl::UnavailableError("Sending spawn thread FD failed");
    }

    ABSL_ASSIGN_OR_RETURN(auto fret, Return(v::Type::kVoid));
    if (!fret.success) {
      return absl::UnavailableError("SpawnThread failed on the remote side");
    }
  }

  auto thread_comms = std::make_unique<sandbox2::Comms>(host_fd.Release());
  return std::unique_ptr<RPCChannel>(new Sandbox2RPCChannel(
      std::move(thread_comms), pid_, session_id(), callback_table_));
}

absl::StatusOr<size_t> Sandbox2RPCChannel::Strlen(void* str) {
  RecursiveMutexLock lock(mutex_);
  ABSL_ASSIGN_OR_RETURN(
      auto fret, Exchange(comms::kMsgStrlen, &str, sizeof(str), v::Type::kInt));
  return fret.int_val;
}

absl::Status Sandbox2RPCChannel::MarkMemoryInit(void* addr, size_t size) {
  if constexpr (sapi::sanitizers::IsMSan()) {
    RecursiveMutexLock lock(mutex_);
    comms::ReallocRequest req = {
        .old_addr = reinterpret_cast<uintptr_t>(addr),
        .size = size,
    };
    ABSL_RETURN_IF_ERROR(
        Exchange(comms::kMsgMarkMemoryInit, &req, sizeof(req), v::Type::kVoid)
            .status());
  }
  return absl::OkStatus();
}

absl::StatusOr<uintptr_t> Sandbox2RPCChannel::GetTrampolineTableAddr() {
  {
    absl::MutexLock table_lock(callback_table_->mu);
    if (callback_table_->trampoline_table_addr != 0) {
      return callback_table_->trampoline_table_addr;
    }
  }
  const std::string_view symname = "sapi_callback_trampolines";
  ABSL_ASSIGN_OR_RETURN(auto fret,
                        Exchange(comms::kMsgSymbol, symname.data(),
                                 symname.length() + 1, v::Type::kPointer));
  if (fret.int_val == 0) {
    return absl::NotFoundError(
        "sapi_callback_trampolines symbol not found in sandboxee");
  }
  absl::MutexLock table_lock(callback_table_->mu);
  callback_table_->trampoline_table_addr = fret.int_val;
  return callback_table_->trampoline_table_addr;
}

absl::StatusOr<uintptr_t> Sandbox2RPCChannel::RegisterCallback(
    absl::AnyInvocable<uint64_t(absl::Span<const uint64_t>)> cb) {
  return RegisterCallbackWithStackArgs(std::move(cb), /*stack_arg_count=*/0);
}

absl::StatusOr<uintptr_t> Sandbox2RPCChannel::RegisterCallbackWithStackArgs(
    absl::AnyInvocable<uint64_t(absl::Span<const uint64_t>)> cb,
    size_t stack_arg_count) {
  if (stack_arg_count > kMaxCallbackStackArgs) {
    return absl::InvalidArgumentError(absl::StrCat(
        "Callback requires ", stack_arg_count,
        " stack arguments, exceeding maximum ", kMaxCallbackStackArgs));
  }
  uintptr_t trampoline_table_addr = 0;
  {
    absl::MutexLock table_lock(callback_table_->mu);
    trampoline_table_addr = callback_table_->trampoline_table_addr;
  }
  if (trampoline_table_addr == 0) {
    RecursiveMutexLock lock(mutex_);
    ABSL_ASSIGN_OR_RETURN(trampoline_table_addr, GetTrampolineTableAddr());
  }

  absl::MutexLock table_lock(callback_table_->mu);
  auto it = std::find(callback_table_->slots.begin(),
                      callback_table_->slots.end(), nullptr);
  if (it == callback_table_->slots.end()) {
    return absl::ResourceExhaustedError(absl::StrCat(
        "All ", kMaxCallbacks, " callback slots are already registered"));
  }
  *it = std::make_shared<CallbackSlot>(std::move(cb), stack_arg_count);
  size_t slot = std::distance(callback_table_->slots.begin(), it);
  size_t entry = stack_arg_count * kMaxCallbacks + slot;
  return trampoline_table_addr + entry * kTrampolineSize;
}

absl::Status Sandbox2RPCChannel::UnregisterCallback(uintptr_t remote_ptr) {
  uintptr_t trampoline_table_addr = 0;
  {
    absl::MutexLock table_lock(callback_table_->mu);
    trampoline_table_addr = callback_table_->trampoline_table_addr;
  }
  if (trampoline_table_addr == 0) {
    RecursiveMutexLock lock(mutex_);
    ABSL_ASSIGN_OR_RETURN(trampoline_table_addr, GetTrampolineTableAddr());
  }
  if (remote_ptr < trampoline_table_addr) {
    return absl::InvalidArgumentError("Invalid remote_ptr");
  }
  size_t offset = remote_ptr - trampoline_table_addr;
  if (offset % kTrampolineSize != 0) {
    return absl::InvalidArgumentError("Invalid remote_ptr alignment");
  }
  size_t entry = offset / kTrampolineSize;
  if (entry >= kTrampolineGroups * kMaxCallbacks) {
    return absl::InvalidArgumentError("Invalid remote_ptr slot");
  }
  size_t group = entry / kMaxCallbacks;
  size_t slot = entry % kMaxCallbacks;
  std::shared_ptr<CallbackSlot> removed_slot;
  {
    absl::MutexLock table_lock(callback_table_->mu);
    if (callback_table_->slots[slot] != nullptr &&
        callback_table_->slots[slot]->stack_arg_count != group) {
      return absl::InvalidArgumentError("Invalid remote_ptr stack-arg group");
    }
    removed_slot = std::move(callback_table_->slots[slot]);
  }
  return absl::OkStatus();
}

}  // namespace sapi
