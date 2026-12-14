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

// Implementation of sandbox2::Comms class.
//
// Warning: This class is not multi-thread safe (for callers). It uses a single
// communications channel (an AF_UNIX socket), so it requires exactly one sender
// and one receiver. If you plan to use it from many threads, provide external
// exclusive locking.

#include "sandboxed_api/sandbox2/comms.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "absl/base/dynamic_annotations.h"
#include "absl/cleanup/cleanup.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/cord.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_format.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "google/protobuf/io/coded_stream.h"
#include "google/protobuf/io/zero_copy_stream_impl_lite.h"
#include "google/protobuf/message_lite.h"
#include "sandboxed_api/sandbox2/buffer.h"
#include "sandboxed_api/sandbox2/util.h"
#include "sandboxed_api/sandbox2/util/asynchronous_byte_transport.h"
#include "sandboxed_api/sandbox2/util/potentially_blocking_region.h"
#include "sandboxed_api/util/fileops.h"
#include "sandboxed_api/util/raw_logging.h"
#include "sandboxed_api/util/status.h"
#include "sandboxed_api/util/status.pb.h"
#include "sandboxed_api/util/thread.h"

namespace sandbox2 {

namespace {

using sapi::file_util::fileops::FDCloser;

static constexpr size_t kRecvMsgControlBufferSize = 8192;
static constexpr size_t kMaxProtoBlockSize = 256 << 10;  // 256 KiB

bool IsFatalError(int saved_errno) {
  return saved_errno != EAGAIN && saved_errno != EWOULDBLOCK &&
         saved_errno != EFAULT && saved_errno != EINTR &&
         saved_errno != EINVAL && saved_errno != ENOMEM;
}

int GetDefaultCommsFd() {
  if (const char* var = getenv(Comms::kSandbox2CommsFDEnvVar); var) {
    int fd;
    SAPI_RAW_CHECK(absl::SimpleAtoi(var, &fd), "cannot parse comms fd var");
    unsetenv(Comms::kSandbox2CommsFDEnvVar);
    return fd;
  }
  return Comms::kSandbox2ClientCommsFD;
}

socklen_t CreateSockaddrUn(const std::string& socket_name, bool abstract_uds,
                           sockaddr_un* sun) {
  sun->sun_family = AF_UNIX;
  bzero(sun->sun_path, sizeof(sun->sun_path));
  socklen_t slen = sizeof(sun->sun_family) + strlen(socket_name.c_str());
  if (abstract_uds) {
    // Create an 'abstract socket address' by specifying a leading null byte.
    // The remainder of the path is used as a unique name, but no file is
    // created on the filesystem. No need to NUL-terminate the string. See `man
    // 7 unix` for further explanation.
    strncpy(&sun->sun_path[1], socket_name.c_str(), sizeof(sun->sun_path) - 1);
    // Len is complicated - it's essentially size of the path, plus initial
    // NUL-byte, minus size of the sun.sun_family.
    slen++;
  } else {
    // Create the socket address as it was passed from the constructor.
    strncpy(&sun->sun_path[0], socket_name.c_str(), sizeof(sun->sun_path));
  }

  // This takes care of the socket address overflow.
  if (slen > sizeof(sockaddr_un)) {
    SAPI_RAW_LOG(ERROR, "Socket address is too long, will be truncated");
    slen = sizeof(sockaddr_un);
  }
  return slen;
}

bool GetPassCred(int socket) {
  int passcred = 0;
  socklen_t optsize = sizeof(passcred);
  int rc = getsockopt(socket, SOL_SOCKET, SO_PASSCRED, &passcred, &optsize);
  SAPI_RAW_PCHECK(rc == 0, "Failed to get value of SO_PASSCRED");
  SAPI_RAW_CHECK(optsize == sizeof(passcred), "Wrong size of SO_PASSCRED opt");
  return passcred != 0;
}

std::string GetDefaultCommsName(int socket_fd) {
  // Generate a unique and meaningful socket name for this FD.
  // Note: getpid()/gettid() are non-blocking syscalls.
  return absl::StrFormat("sandbox2::Comms:FD=%d/PID=%d/TID=%ld", socket_fd,
                         getpid(), syscall(__NR_gettid));
}

void CloseAllFDs(msghdr* msg) {
  cmsghdr* cmsg = CMSG_FIRSTHDR(msg);
  while (cmsg) {
    ABSL_ANNOTATE_MEMORY_IS_INITIALIZED(cmsg, sizeof(cmsghdr));
    if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
      ABSL_ANNOTATE_MEMORY_IS_INITIALIZED(CMSG_DATA(cmsg), cmsg->cmsg_len);
      int* fds = reinterpret_cast<int*>(CMSG_DATA(cmsg));
      for (int i = 0; cmsg->cmsg_len >= CMSG_LEN(sizeof(int) * (i + 1)); ++i) {
        close(fds[i]);
      }
    }
    cmsg = CMSG_NXTHDR(msg, cmsg);
  }
}

}  // namespace

Comms::Comms(int socket_fd, absl::string_view name)
    : name_(name.empty() ? GetDefaultCommsName(socket_fd) : std::string(name)),
      raw_comms_(RawCommsFdImpl(socket_fd)) {}

Comms::Comms(Comms::DefaultConnectionTag) : Comms(GetDefaultCommsFd()) {}

Comms::~Comms() { Terminate(); }

int Comms::GetConnectionFD() const { return GetRawComms()->GetConnectionFD(); }

absl::StatusOr<ListeningComms> ListeningComms::Create(
    absl::string_view socket_name, bool abstract_uds) {
  ListeningComms comms(std::string(socket_name), abstract_uds);
  ABSL_RETURN_IF_ERROR(comms.Listen());
  return comms;
}

absl::Status ListeningComms::Listen() {
  bind_fd_ = FDCloser(socket(AF_UNIX, SOCK_STREAM, 0));  // Non-blocking
  if (bind_fd_.get() == -1) {
    return absl::ErrnoToStatus(errno, "socket(AF_UNIX) failed");
  }

  sockaddr_un sus;
  socklen_t slen = CreateSockaddrUn(socket_name_, abstract_uds_, &sus);
  // bind() is non-blocking.
  if (bind(bind_fd_.get(), reinterpret_cast<sockaddr*>(&sus), slen) == -1) {
    return absl::ErrnoToStatus(errno, "bind failed");
  }

  // listen() non-blocking.
  if (listen(bind_fd_.get(), 0) == -1) {
    return absl::ErrnoToStatus(errno, "listen failed");
  }

  SAPI_RAW_VLOG(1, "Listening at: %s", socket_name_.c_str());
  return absl::OkStatus();
}

absl::StatusOr<Comms> ListeningComms::Accept() {
  sockaddr_un suc;
  socklen_t len = sizeof(suc);
  int connection_fd;
  {
    PotentiallyBlockingRegion region;
    connection_fd = TEMP_FAILURE_RETRY(
        accept(bind_fd_.get(), reinterpret_cast<sockaddr*>(&suc), &len));
  }
  if (connection_fd == -1) {
    return absl::ErrnoToStatus(errno, "accept failed");
  }
  SAPI_RAW_VLOG(1, "Accepted connection at: %s, fd: %d", socket_name_.c_str(),
                connection_fd);
  return Comms(connection_fd, socket_name_);
}

absl::StatusOr<Comms> Comms::Connect(const std::string& socket_name,
                                     bool abstract_uds) {
  FDCloser connection_fd(socket(AF_UNIX, SOCK_STREAM, 0));  // Non-blocking
  if (connection_fd.get() == -1) {
    return absl::ErrnoToStatus(errno, "socket(AF_UNIX)");
  }

  sockaddr_un suc;
  socklen_t slen = CreateSockaddrUn(socket_name, abstract_uds, &suc);
  int ret;
  {
    PotentiallyBlockingRegion region;
    ret = TEMP_FAILURE_RETRY(
        connect(connection_fd.get(), reinterpret_cast<sockaddr*>(&suc), slen));
  }
  if (ret == -1) {
    return absl::ErrnoToStatus(errno, "connect(connection_fd)");
  }

  SAPI_RAW_VLOG(1, "Connected to: %s, fd: %d", socket_name.c_str(),
                connection_fd.get());
  return Comms(connection_fd.Release(), socket_name);
}

void Comms::Terminate() { GetRawComms()->Terminate(); }

bool Comms::SendTLV(uint32_t tag, size_t length, const void* value) {
  if (length > GetMaxMsgSize()) {
    SAPI_RAW_LOG(ERROR, "Maximum TLV message size exceeded: (%zu > %zu)",
                 length, GetMaxMsgSize());
    return false;
  }
  if (length > kWarnMsgSize) {
    // We should not spam the logs too much here, since this is limited by the
    // kWarnMsgSize (which is set to 256MiB).
    SAPI_RAW_LOG(WARNING,
                 "TLV message of size %zu detected. Please consider "
                 "switching to Buffer API instead.",
                 length);
  }

  SAPI_RAW_VLOG(3, "Sending a TLV message, tag: 0x%08x, length: %zu", tag,
                length);

  // To maintain consistency with `RecvTL()`, we wrap `tag` and `length` in a TL
  // struct.
  const InternalTLV tl = {
      .tag = tag,
      .len = length,
  };

  const size_t inline_size =
      std::min(length, kSendTLVTempBufferSize - sizeof(tl));
  uint8_t tlv[kSendTLVTempBufferSize];
  memcpy(tlv, &tl, sizeof(tl));
  memcpy(&tlv[sizeof(tl)], value, inline_size);
  if (!Send(&tlv, sizeof(tl) + inline_size)) {
    return false;
  }
  if (inline_size < length) {
    return Send(reinterpret_cast<const uint8_t*>(value) + inline_size,
                length - inline_size);
  }
  return true;
}

bool Comms::ExchangeTLV(uint32_t send_tag, absl::Span<const uint8_t> send_value,
                        uint32_t* recv_tag, std::vector<uint8_t>* recv_value) {
  if (send_value.size() > GetMaxMsgSize()) {
    SAPI_RAW_LOG(ERROR, "Maximum TLV message size exceeded: (%zu > %zu)",
                 send_value.size(), GetMaxMsgSize());
    return false;
  }

  const InternalTLV tl = {
      .tag = send_tag,
      .len = send_value.size(),
  };

  const size_t inline_size =
      std::min(send_value.size(), kSendTLVTempBufferSize - sizeof(tl));
  uint8_t tlv[kSendTLVTempBufferSize];
  memcpy(tlv, &tl, sizeof(tl));
  memcpy(&tlv[sizeof(tl)], send_value.data(), inline_size);

  InternalTLV recv_tl;
  if (inline_size < send_value.size()) {
    if (!Send(&tlv, sizeof(tl) + inline_size)) {
      return false;
    }
    if (!Exchange(send_value.data() + inline_size,
                  send_value.size() - inline_size, &recv_tl, sizeof(recv_tl))) {
      return false;
    }
  } else {
    if (!Exchange(&tlv, sizeof(tl) + inline_size, &recv_tl, sizeof(recv_tl))) {
      return false;
    }
  }

  *recv_tag = recv_tl.tag;
  if (recv_tl.len > GetMaxMsgSize()) {
    SAPI_RAW_LOG(ERROR,
                 "Maximum TLV message size exceeded on receive: (%zu > %zu)",
                 recv_tl.len, GetMaxMsgSize());
    return false;
  }

  recv_value->resize(recv_tl.len);
  if (recv_tl.len > 0) {
    if (!Recv(recv_value->data(), recv_value->size())) {
      return false;
    }
  }
  return true;
}

bool Comms::Exchange(const void* send_data, size_t send_len, void* recv_data,
                     size_t recv_len) {
  if (IsTerminated()) {
    SAPI_RAW_LOG(ERROR, "Exchange: connection terminated");
    return false;
  }
  std::optional<ssize_t> exchanged_len =
      GetRawComms()->RawExchange(send_data, send_len, recv_data, recv_len);
  if (!exchanged_len.has_value()) {
    // RawExchange is not implemented by the underlying RawComms, so we fall
    // back to the legacy implementation of calling Send() and Recv()
    // separately.
    return Send(send_data, send_len) && Recv(recv_data, recv_len);
  }

  if (exchanged_len.value() < 0) {
    Terminate();
    return false;
  }
  return exchanged_len.value() == recv_len;
}

bool Comms::RecvString(std::string* v) {
  uint32_t tag;
  if (!RecvTLV(&tag, v)) {
    if (IsConnected()) {
      SAPI_RAW_LOG(ERROR, "RecvString failed for (%s)", name_.c_str());
    }
    return false;
  }

  if (tag != kTagString) {
    v->clear();
    SAPI_RAW_LOG(ERROR, "Expected (kTagString == 0x%x), got: 0x%x", kTagString,
                 tag);
    return false;
  }
  return true;
}

bool Comms::SendString(const std::string& v) {
  return SendTLV(kTagString, v.length(), v.c_str());
}

bool Comms::RecvBytes(std::vector<uint8_t>* buffer) {
  uint32_t tag;
  if (!RecvTLV(&tag, buffer)) {
    if (IsConnected()) {
      SAPI_RAW_LOG(ERROR, "RecvBytes failed for (%s)", name_.c_str());
    }
    return false;
  }
  if (tag != kTagBytes) {
    buffer->clear();
    SAPI_RAW_LOG(ERROR, "Expected (kTagBytes == 0x%x), got: 0x%u", kTagBytes,
                 tag);
    return false;
  }
  return true;
}

bool Comms::SendBytes(const uint8_t* v, size_t len) {
  return SendTLV(kTagBytes, len, v);
}

bool Comms::SendBytes(const std::vector<uint8_t>& buffer) {
  return SendBytes(buffer.data(), buffer.size());
}

bool Comms::GetPeerCreds(pid_t* pid, uid_t* uid, gid_t* gid) {
  ucred uc;
  socklen_t sls = sizeof(uc);
  int rc;
  {
    // Not completely sure if getsockopt() can block on SO_PEERCRED, but let's
    // play it safe.
    PotentiallyBlockingRegion region;
    rc = getsockopt(GetConnectionFD(), SOL_SOCKET, SO_PEERCRED, &uc, &sls);
  }
  if (rc == -1) {
    SAPI_RAW_PLOG(ERROR, "getsockopt(SO_PEERCRED)");
    return false;
  }
  *pid = uc.pid;
  *uid = uc.uid;
  *gid = uc.gid;

  SAPI_RAW_VLOG(2, "Received credentials from PID/UID/GID: %d/%u/%u", *pid,
                *uid, *gid);
  return true;
}

bool Comms::RecvMsg(InternalTLV* tlv, absl::Span<char> data, void* vmsg) {
  if (IsTerminated()) {
    SAPI_RAW_LOG(ERROR, "RecvMsg: connection terminated");
    return false;
  }

  iovec iov[2];
  iov[0].iov_base = tlv;
  iov[0].iov_len = sizeof(*tlv);
  size_t total_len = sizeof(*tlv);
  size_t iov_len = 1;
  if (!data.empty()) {
    iov[1].iov_base = data.data();
    iov[1].iov_len = data.size();
    total_len += data.size();
    ++iov_len;
  }

  msghdr* msg = reinterpret_cast<msghdr*>(vmsg);
  msg->msg_name = nullptr;
  msg->msg_namelen = 0;
  msg->msg_iov = iov;
  msg->msg_iovlen = iov_len;
  msg->msg_flags = 0;

  ssize_t len = GetRawComms()->RawRecvMsg(msg);
  if (len < 0) {
    bool fatal = IsFatalError(errno);
    SAPI_RAW_PLOG(ERROR, "RecvMsg: %s error", fatal ? "fatal" : "normal");
    if (fatal) {
      Terminate();
    }
    return false;
  }
  if (len == 0) {
    Terminate();
    SAPI_RAW_VLOG(1, "RecvMsg: end-point terminated the connection.");
    return false;
  }
  if (len != total_len) {
    SAPI_RAW_LOG(ERROR, "RecvMsg: Expected size: %zu, got %zd", total_len, len);
    return false;
  }

  // At this point, we know that op() has been called successfully, therefore
  // msg struct has been fully populated. Apparently MSAN is not aware of
  // syscall(__NR_recvmsg) semantics so we need to suppress the error (here and
  // everywhere below).
  ABSL_ANNOTATE_MEMORY_IS_INITIALIZED(tlv, sizeof(*tlv));
  if (!data.empty()) {
    ABSL_ANNOTATE_MEMORY_IS_INITIALIZED(data.data(), data.size());
  }

  return true;
}

bool Comms::RecvFDImpl(void* vmsg, int* fd) {
  auto msg = reinterpret_cast<msghdr*>(vmsg);
  bool found_fd = false;
  cmsghdr* cmsg = CMSG_FIRSTHDR(msg);
  while (cmsg) {
    ABSL_ANNOTATE_MEMORY_IS_INITIALIZED(cmsg, sizeof(cmsghdr));
    if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
      ABSL_ANNOTATE_MEMORY_IS_INITIALIZED(CMSG_DATA(cmsg), cmsg->cmsg_len);
      int* fds = reinterpret_cast<int*>(CMSG_DATA(cmsg));
      for (int i = 0; cmsg->cmsg_len >= CMSG_LEN(sizeof(int) * (i + 1)); ++i) {
        if (!found_fd) {
          *fd = fds[i];
          found_fd = true;
          continue;
        }
        // Close any extra file descriptors.
        close(fds[i]);
      }
    }
    cmsg = CMSG_NXTHDR(msg, cmsg);
  }
  if (!found_fd) {
    SAPI_RAW_LOG(ERROR,
                 "RecvFD: No SCM_RIGHTS message received. Process is probably "
                 "out of free file descriptors");
    return false;
  }
  return true;
}

bool Comms::RecvFD(int* fd) {
  union {
    struct cmsghdr cmh;
    char buf[kRecvMsgControlBufferSize];
  } cmsg_buffer{};

  msghdr msg = {
      .msg_control = cmsg_buffer.buf,
      .msg_controllen = kRecvMsgControlBufferSize,
  };
  InternalTLV tlv;
  absl::Cleanup cleanup = [&msg] { CloseAllFDs(&msg); };
  if (!RecvMsg(&tlv, {}, &msg)) {
    return false;
  }
  if (tlv.tag != kTagFd) {
    SAPI_RAW_LOG(ERROR, "RecvFD: Expected (kTagFD: 0x%x), got: 0x%x", kTagFd,
                 tlv.tag);
    return false;
  }

  std::move(cleanup).Cancel();
  return RecvFDImpl(&msg, fd);
}

bool Comms::RecvCreds(pid_t* pid, uid_t* uid, gid_t* gid) {
  union {
    struct cmsghdr cmh;
    char buf[kRecvMsgControlBufferSize];
  } cmsg_buffer{};

  msghdr msg = {
      .msg_control = cmsg_buffer.buf,
      .msg_controllen = kRecvMsgControlBufferSize,
  };
  InternalTLV tlv;
  if (!RecvMsg(&tlv, {}, &msg)) {
    CloseAllFDs(&msg);
    return false;
  }
  CloseAllFDs(&msg);
  if (tlv.tag != kTagCreds) {
    SAPI_RAW_LOG(ERROR, "RecvCreds: Expected (kTagCreds: 0x%x), got: 0x%x",
                 kTagCreds, tlv.tag);
    return false;
  }
  cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
  while (cmsg) {
    ABSL_ANNOTATE_MEMORY_IS_INITIALIZED(cmsg, sizeof(cmsghdr));
    if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_CREDENTIALS) {
      if (cmsg->cmsg_len == CMSG_LEN(sizeof(struct ucred))) {
        ABSL_ANNOTATE_MEMORY_IS_INITIALIZED(CMSG_DATA(cmsg), cmsg->cmsg_len);
        struct ucred* creds = reinterpret_cast<struct ucred*>(CMSG_DATA(cmsg));
        if (pid) {
          *pid = creds->pid;
        }
        if (uid) {
          *uid = creds->uid;
        }
        if (gid) {
          *gid = creds->gid;
        }
        return true;
      }
      SAPI_RAW_VLOG(1,
                    "recvmsg(SCM_CREDENTIALS): cmsg->cmsg_len != "
                    "CMSG_LEN(sizeof(SCM_CREDENTIALS)), skipping");
    }
    cmsg = CMSG_NXTHDR(&msg, cmsg);
  }
  SAPI_RAW_LOG(ERROR, "RecvCreds: No SCM_CREDENTIALS message received.");
  return false;
}

bool Comms::SendMsg(const InternalTLV& tlv, absl::string_view data, void* cmsg,
                    size_t cmsg_len) {
  if (IsTerminated()) {
    SAPI_RAW_LOG(ERROR, "SendMsg: connection terminated");
    return false;
  }
  iovec iov[2];
  iov[0].iov_base = const_cast<InternalTLV*>(&tlv);
  iov[0].iov_len = sizeof(tlv);
  size_t total_len = sizeof(tlv);
  size_t iov_len = 1;
  if (!data.empty()) {
    iov[1].iov_base = const_cast<char*>(data.data());
    iov[1].iov_len = data.size();
    total_len += data.size();
    ++iov_len;
  }

  msghdr msg;
  msg.msg_name = nullptr;
  msg.msg_namelen = 0;
  msg.msg_iov = iov;
  msg.msg_iovlen = iov_len;
  msg.msg_control = cmsg;
  msg.msg_controllen = cmsg_len;
  msg.msg_flags = 0;

  ssize_t len = GetRawComms()->RawSendMsg(&msg);
  if (len == -1 && errno == EPIPE) {
    Terminate();
    SAPI_RAW_LOG(ERROR, "SendMsg: Peer disconnected");
    return false;
  }
  if (len < 0) {
    bool fatal = IsFatalError(errno);
    SAPI_RAW_PLOG(ERROR, "SendMsg: %s error", fatal ? "fatal" : "normal");
    if (fatal) {
      Terminate();
    }
    return false;
  }
  if (len != total_len) {
    SAPI_RAW_LOG(ERROR, "SendMsg: Expected to send %zu bytes, sent %zd",
                 total_len, len);
    return false;
  }
  return true;
}

bool Comms::SendFD(int fd) { return SendFD(fd, kTagFd); }

bool Comms::SendCreds() {
  if (IsTerminated()) {
    SAPI_RAW_LOG(ERROR, "SendCreds: connection terminated");
    return false;
  }
  if (!GetPassCred(GetConnectionFD())) {
    SAPI_RAW_LOG(ERROR, "SendCreds: SO_PASSCRED not enabled on the socket");
    return false;
  }
  return SendMsg({kTagCreds, 0}, "", nullptr, 0);
}

bool Comms::RecvProtoBuf(google::protobuf::MessageLite* message, size_t max_msg_size) {
  return RecvProtoBufWithStatus(message, max_msg_size).ok();
}

absl::Status Comms::RecvProtoBufWithStatus(google::protobuf::MessageLite* message,
                                           size_t max_msg_size) {
  uint32_t tag;
  size_t length;
  if (!RecvTL(&tag, &length)) {
    if (IsConnected()) {
      Terminate();
      SAPI_RAW_LOG(ERROR, "RecvProtoBuf failed for (%s)", name_.c_str());
      return absl::InternalError(
          absl::StrFormat("RecvTLV failed for (%s)", name_));
    }
    return absl::InternalError("RecvTLV failed");
  }

  if (tag != kTagProto2) {
    Terminate();
    SAPI_RAW_LOG(ERROR, "Expected tag: 0x%x, got: 0x%u", kTagProto2, tag);
    return absl::InternalError(
        absl::StrFormat("expected tag: 0x%x, got: 0x%u", kTagProto2, tag));
  }

  if (length > max_msg_size) {
    Terminate();
    SAPI_RAW_LOG(ERROR, "Maximum TLV message size exceeded: (%zu > %zu)",
                 length, max_msg_size);
    return absl::ResourceExhaustedError("maximum TLV message size exceeded");
  }

  std::vector<uint8_t> bytes(length);
  if (length > 0 && !Recv(bytes.data(), length)) {
    if (IsConnected()) {
      Terminate();
      SAPI_RAW_LOG(ERROR, "RecvProtoBuf failed for (%s)", name_.c_str());
      return absl::InternalError(
          absl::StrFormat("RecvTLV failed for (%s)", name_));
    }
    return absl::InternalError("RecvTLV failed");
  }

  absl::string_view bytes_view(reinterpret_cast<const char*>(bytes.data()),
                               bytes.size());
  absl::Cord cord =
      absl::MakeCordFromExternal(bytes_view, [bytes = std::move(bytes)]() {});
  if (!message->ParseFromString(cord)) {
    message->Clear();
    return absl::InternalError("failed to parse proto from received bytes");
  }
  return absl::OkStatus();
}

// CopyingOutputStream whose Write() forwards to Comms::Send(), so a message can
// be serialized straight to the wire without first materializing it into a
// std::string. Send() already loops on partial writes and handles EINTR/EPIPE.
class Comms::ProtoCopyingOutputStream : public google::protobuf::io::CopyingOutputStream {
 public:
  explicit ProtoCopyingOutputStream(Comms* comms) : comms_(comms) {}
  bool Write(const void* buffer, int size) override {
    return comms_->Send(buffer, size);
  }

 private:
  Comms* comms_;
};

bool Comms::SendProtoBuf(const google::protobuf::MessageLite& message) {
  // ByteSizeLong() caches the size for SerializeWithCachedSizes() below, so
  // there is no second size pass and no serialized std::string.
  const size_t length = message.ByteSizeLong();
  if (length > GetMaxMsgSize()) {
    SAPI_RAW_LOG(ERROR, "Maximum TLV message size exceeded: (%zu > %zu)",
                 length, GetMaxMsgSize());
    return false;
  }
  const InternalTLV tl = {
      .tag = kTagProto2,
      .len = length,
  };

  // Serialize header + body straight to Send() in message-sized blocks capped
  // at kMaxProtoBlockSize to bound peak memory.
  const int block_size =
      static_cast<int>(std::min(sizeof(tl) + length, kMaxProtoBlockSize));
  ProtoCopyingOutputStream copying(this);
  google::protobuf::io::CopyingOutputStreamAdaptor adaptor(&copying, block_size);

  {
    // Scope `coded` so it trims/backs-up the adaptor before we Flush() below;
    // flushing while it is still alive trips a CHECK (BackUp after Next) on
    // messages that stream across more than one block.
    google::protobuf::io::CodedOutputStream coded(&adaptor);
    coded.WriteRaw(&tl, sizeof(tl));
    message.SerializeWithCachedSizes(&coded);
    if (coded.HadError()) {
      SAPI_RAW_LOG(ERROR, "Couldn't serialize the ProtoBuf");
      return false;
    }
  }

  if (!adaptor.Flush()) {
    SAPI_RAW_LOG(ERROR, "Couldn't flush the ProtoBuf");
    return false;
  }

  return true;
}

// *****************************************************************************
// All methods below are private, for internal use only.
// *****************************************************************************

int Comms::RawCommsFdImpl::GetConnectionFD() const {
  return connection_fd_.get();
}

void Comms::RawCommsFdImpl::MoveToAnotherFd() {
  SAPI_RAW_CHECK(connection_fd_.get() != -1,
                 "Cannot move comms fd as it's not connected");
  FDCloser new_fd(dup(connection_fd_.get()));
  SAPI_RAW_CHECK(new_fd.get() != -1, "Failed to move comms to another fd");
  connection_fd_.Swap(new_fd);
}

ssize_t Comms::RawCommsFdImpl::RawSend(const void* data, size_t len) {
  PotentiallyBlockingRegion region;
  return TEMP_FAILURE_RETRY(write(connection_fd_.get(), data, len));
}

ssize_t Comms::RawCommsFdImpl::RawRecv(void* data, size_t len) {
  PotentiallyBlockingRegion region;
  return TEMP_FAILURE_RETRY(read(connection_fd_.get(), data, len));
}

ssize_t Comms::RawCommsFdImpl::RawSendMsg(const void* msg) {
  PotentiallyBlockingRegion region;
  // Use syscall, otherwise we would need to allow socketcall() on PPC.
  return TEMP_FAILURE_RETRY(util::Syscall(__NR_sendmsg, connection_fd_.get(),
                                          reinterpret_cast<uintptr_t>(msg), 0));
}

ssize_t Comms::RawCommsFdImpl::RawRecvMsg(void* msg) {
  PotentiallyBlockingRegion region;
  // Use syscall, otherwise we would need to allow socketcall() on PPC.
  return TEMP_FAILURE_RETRY(util::Syscall(__NR_recvmsg, connection_fd_.get(),
                                          reinterpret_cast<uintptr_t>(msg), 0));
}

void Comms::RawCommsFdImpl::Terminate() { connection_fd_.Close(); }

bool Comms::RawCommsFdImpl::IsTerminated() const {
  return connection_fd_.get() == -1;
}

// This class is used to monitor the socket fd for the SharedMemComms.
// It is needed to monitor the socket fd for disconnection, as the
// AsynchronousByteTransport does not provide a way to detect disconnection.
class Comms::SharedMemComms::SocketObserver {
 public:
  explicit SocketObserver(Comms::SharedMemComms* comms, int socket_fd);
  void Run();
  ~SocketObserver();

 private:
  int socket_fd_;
  sapi::file_util::fileops::FDCloser event_fd_;
  Comms::SharedMemComms* comms_;
  sapi::Thread thread_;
};

Comms::SharedMemComms::SocketObserver::SocketObserver(
    Comms::SharedMemComms* comms, int socket_fd)
    : socket_fd_(socket_fd), comms_(comms) {
  event_fd_ = FDCloser(eventfd(0, EFD_CLOEXEC));
  SAPI_RAW_CHECK(event_fd_.get() != -1, "Failed to create eventfd");
  thread_ = sapi::Thread(this, &SocketObserver::Run, "SocketObserver");
}

void Comms::SharedMemComms::SocketObserver::Run() {
  struct pollfd pollfd[2] = {
      {socket_fd_, 0, 0},
      {event_fd_.get(), POLLIN, 0},
  };
  while (true) {
    int res = TEMP_FAILURE_RETRY(poll(pollfd, 2, -1));
    if (res < 0) {
      SAPI_RAW_PLOG(ERROR, "poll failed");
      return;
    }
    if (pollfd[0].revents & (POLLHUP | POLLERR)) {
      // Terminate only the underlying transport (not `comms_`), so `RawRecv`
      // drains remaining buffered bytes and then returns 0 for clean EOF.
      comms_->transport_->Terminate();
      return;
    }
    if (pollfd[1].revents != 0) {
      return;
    }
  }
}

Comms::SharedMemComms::SocketObserver::~SocketObserver() {
  uint64_t one = 1;
  SAPI_RAW_CHECK(TEMP_FAILURE_RETRY(
                     write(event_fd_.get(), &one, sizeof(one))) == sizeof(one),
                 "Failed to write to eventfd");
  thread_.Join();
};

Comms::SharedMemComms::~SharedMemComms() { Terminate(); }

ssize_t Comms::SharedMemComms::RawSend(const void* data, size_t len) {
  auto status = transport_->Send(
      absl::Span<const uint8_t>(static_cast<const uint8_t*>(data), len));
  if (!status.ok()) {
    // AsynchronousByteTransport returns OutOfRange for out-of-bounds indices
    // and Aborted when the connection is closed.
    if (absl::IsAborted(status)) {
      errno = EPIPE;
    } else {
      LOG(ERROR) << "RawSend failed: " << status;
      errno = EIO;
    }
    return -1;
  }
  return len;
}

ssize_t Comms::SharedMemComms::RawRecv(void* data, size_t len) {
  auto status =
      transport_->Recv(absl::Span<uint8_t>(static_cast<uint8_t*>(data), len));
  if (!status.ok()) {
    if (absl::IsAborted(status) && !IsTerminated()) {
      return 0;
    }
    LOG(ERROR) << "RawRecv failed: " << status;
    errno = EIO;
    return -1;
  }
  return len;
}

std::optional<ssize_t> Comms::SharedMemComms::RawExchange(const void* send_data,
                                                          size_t send_len,
                                                          void* recv_data,
                                                          size_t recv_len) {
  auto status = transport_->Exchange(
      absl::Span<const uint8_t>(static_cast<const uint8_t*>(send_data),
                                send_len),
      absl::Span<uint8_t>(static_cast<uint8_t*>(recv_data), recv_len));
  if (!status.ok()) {
    if (absl::IsAborted(status)) {
      VLOG(2) << "RawExchange aborted on closed connection: " << status;
    } else {
      LOG(ERROR) << "RawExchange failed: " << status;
    }
    return -1;
  }
  return recv_len;
}

Comms::SharedMemComms::SharedMemComms(
    std::unique_ptr<RawComms> lower_comms,
    std::unique_ptr<AsynchronousByteTransport> transport, bool server_side)
    : lower_comms_(std::move(lower_comms)),
      transport_(std::move(transport)),
      socket_observer_(server_side ? std::make_unique<SocketObserver>(
                                         this, lower_comms_->GetConnectionFD())
                                   : nullptr) {}

void Comms::SharedMemComms::MoveToAnotherFd() {
  SAPI_RAW_LOG(FATAL, "SharedMemComms::MoveToAnotherFd is unsupported");
}

bool Comms::Send(const void* data, size_t len) {
  if (IsTerminated()) {
    SAPI_RAW_LOG(ERROR, "Send: connection terminated");
    return false;
  }

  size_t total_sent = 0;
  const char* bytes = reinterpret_cast<const char*>(data);
  while (total_sent < len) {
    ssize_t s = GetRawComms()->RawSend(&bytes[total_sent], len - total_sent);
    if (s == -1 && errno == EPIPE) {
      Terminate();
      // We do not expect the other end to disappear.
      SAPI_RAW_LOG(ERROR, "Send: end-point terminated the connection");
      return false;
    }
    if (s == -1) {
      bool fatal = IsFatalError(errno);
      SAPI_RAW_PLOG(ERROR, "write: %s error", fatal ? "fatal" : "normal");
      if (fatal) {
        Terminate();
      }
      return false;
    }
    if (s == 0) {
      SAPI_RAW_LOG(ERROR,
                   "Couldn't write more bytes, wrote: %zu, requested: %zu",
                   total_sent, len);
      return false;
    }
    total_sent += s;
  }
  return true;
}

bool Comms::Recv(void* data, size_t len) {
  if (IsTerminated()) {
    SAPI_RAW_LOG(ERROR, "Recv: connection terminated");
    return false;
  }

  size_t total_recv = 0;
  char* bytes = reinterpret_cast<char*>(data);
  while (total_recv < len) {
    ssize_t s = GetRawComms()->RawRecv(&bytes[total_recv], len - total_recv);
    if (s == -1) {
      bool fatal = IsFatalError(errno);
      SAPI_RAW_PLOG(ERROR, "read: %s error", fatal ? "fatal" : "normal");
      if (fatal) {
        Terminate();
      }
      return false;
    }
    if (s == 0) {
      Terminate();
      // The other end might have finished its work.
      SAPI_RAW_VLOG(2, "Recv: end-point terminated the connection.");
      return false;
    }
    total_recv += s;
  }
  return true;
}

// Internal helper method (low level).
bool Comms::RecvTL(uint32_t* tag, size_t* length) {
  InternalTLV tl;
  if (!Recv(reinterpret_cast<uint8_t*>(&tl), sizeof(tl))) {
    SAPI_RAW_VLOG(2, "RecvTL: Can't read tag and length");
    return false;
  }
  *tag = tl.tag;
  *length = tl.len;
  if (*length > GetMaxMsgSize()) {
    SAPI_RAW_LOG(ERROR, "Maximum TLV message size exceeded: (%zu > %zd)",
                 *length, GetMaxMsgSize());
    return false;
  }
  if (*length > kWarnMsgSize) {
    // We should not spam the logs too much here, since this is limited by the
    // kWarnMsgSize (which is set to 256MiB).
    SAPI_RAW_LOG(WARNING,
                 "TLV message of size %zu detected. Please consider "
                 "switching to Buffer API instead.",
                 *length);
  }
  return true;
}

bool Comms::RecvTLV(uint32_t* tag, std::vector<uint8_t>* value) {
  return RecvTLVGeneric(tag, value);
}

bool Comms::RecvTLV(uint32_t* tag, std::string* value) {
  return RecvTLVGeneric(tag, value);
}

bool Comms::RecvTLV(uint32_t* tag, size_t* length, void* buffer,
                    size_t buffer_size, std::optional<uint32_t> expected_tag) {
  if (!RecvTL(tag, length)) {
    return false;
  }

  if (expected_tag.has_value() && *tag != *expected_tag) {
    SAPI_RAW_LOG(ERROR, "Expected tag: 0x%08x, got: 0x%x", *expected_tag, *tag);
    return false;
  }

  if (*length == 0) {
    return true;
  }

  if (*length > buffer_size) {
    SAPI_RAW_LOG(ERROR, "Buffer size too small (0x%zx > 0x%zx)", *length,
                 buffer_size);
    return false;
  }

  return Recv(reinterpret_cast<uint8_t*>(buffer), *length);
}

bool Comms::RecvInt(void* buffer, size_t len, uint32_t tag) {
  uint32_t received_tag;
  size_t received_length;
  if (!RecvTLV(&received_tag, &received_length, buffer, len, tag)) {
    return false;
  }

  if (received_length != len) {
    SAPI_RAW_LOG(ERROR, "Expected length: %zu, got: %zu", len, received_length);
    return false;
  }
  return true;
}

bool Comms::RecvStatus(absl::Status* status) {
  sapi::StatusProto proto;
  if (!RecvProtoBuf(&proto)) {
    return false;
  }
  *status = sapi::MakeStatusFromProto(proto);
  return true;
}

bool Comms::SendStatus(const absl::Status& status) {
  sapi::StatusProto proto;
  sapi::SaveStatusToProto(status, &proto);
  return SendProtoBuf(proto);
}

void Comms::MoveToAnotherFd() {
  SAPI_RAW_CHECK(GetRawComms() != nullptr,
                 "Cannot move comms fd as it's not connected");
  GetRawComms()->MoveToAnotherFd();
}

bool Comms::SendFD(int fd, uint32_t tag) {
  char fd_msg[CMSG_SPACE(sizeof(int))] = {0};
  cmsghdr* cmsg = reinterpret_cast<cmsghdr*>(fd_msg);
  cmsg->cmsg_level = SOL_SOCKET;
  cmsg->cmsg_type = SCM_RIGHTS;
  cmsg->cmsg_len = CMSG_LEN(sizeof(int));
  int* fds = reinterpret_cast<int*>(CMSG_DATA(cmsg));
  fds[0] = fd;
  return SendMsg({tag, 0}, "", cmsg, sizeof(fd_msg));
}

absl::Status Comms::SendSharedMemUpgradeRequest(
    std::optional<size_t> shared_memory_comms_size) {
  if (!std::holds_alternative<RawCommsFdImpl>(raw_comms_)) {
    SAPI_RAW_LOG(ERROR, "Comms is already upgraded to shared memory");
    return absl::InternalError("Comms is already upgraded to shared memory");
  }

  if (!shared_memory_comms_size.has_value()) {
    if (!SendMsg({kTagCommsNoUpgrade, 0}, "", nullptr, 0)) {
      return absl::InternalError("Failed to send comms no upgrade tag");
    }
    return absl::OkStatus();
  }

  ABSL_ASSIGN_OR_RETURN(
      auto memfd, util::CreateMemFdWithSize(shared_memory_comms_size.value()));
  int fd = memfd.get();
  if (fcntl(fd, F_ADD_SEALS, F_SEAL_SEAL | F_SEAL_GROW | F_SEAL_SHRINK) < 0) {
    return absl::InternalError("Failed to seal memfd");
  }

  ABSL_ASSIGN_OR_RETURN(auto buffer,
                        sandbox2::Buffer::CreateFromFd(std::move(memfd)));

  ABSL_ASSIGN_OR_RETURN(
      auto transport,
      AsynchronousByteTransport::CreateHostSide(std::move(buffer)));

  if (!SendFD(fd, kTagCommsUpgrade)) {
    return absl::InternalError("Failed to send memfd");
  }

  raw_comms_ = std::make_unique<SharedMemComms>(
      std::make_unique<RawCommsFdImpl>(
          std::move(std::get<RawCommsFdImpl>(raw_comms_))),
      std::move(transport), true);

  return absl::OkStatus();
}

bool Comms::RecvSharedMemUpgradeResponse(int* fd) {
  union {
    struct cmsghdr cmh;
    char buf[kRecvMsgControlBufferSize];
  } cmsg_buffer{};

  msghdr msg = {
      .msg_control = cmsg_buffer.buf,
      .msg_controllen = kRecvMsgControlBufferSize,
  };
  InternalTLV tlv;
  absl::Cleanup cleanup = [&msg] { CloseAllFDs(&msg); };
  if (!RecvMsg(&tlv, {}, &msg)) {
    return false;
  }

  if (tlv.tag == kTagCommsNoUpgrade) {
    // No upgrade requested.
    *fd = -1;
    return true;
  }

  if (tlv.tag != kTagCommsUpgrade) {
    SAPI_RAW_LOG(ERROR,
                 "RecvFD: Expected (kTagCommsNoUpgrade: 0x%x or "
                 "kTagCommsUpgrade: 0x%x), got: 0x%x",
                 kTagCommsNoUpgrade, kTagCommsUpgrade, tlv.tag);
    return false;
  }

  std::move(cleanup).Cancel();
  return RecvFDImpl(&msg, fd);
}

absl::Status Comms::RecvSharedMemUpgrade() {
  if (!std::holds_alternative<RawCommsFdImpl>(raw_comms_)) {
    SAPI_RAW_LOG(ERROR, "Comms is already upgraded to shared memory");
    return absl::InternalError("Comms is already upgraded to shared memory");
  }

  int memfd;
  if (!RecvSharedMemUpgradeResponse(&memfd)) {
    return absl::InternalError("Failed to receive memfd");
  }

  if (memfd == -1) {
    return absl::OkStatus();
  }

  ABSL_ASSIGN_OR_RETURN(auto buffer,
                        sandbox2::Buffer::CreateFromFd(
                            sapi::file_util::fileops::FDCloser(memfd)));

  ABSL_ASSIGN_OR_RETURN(
      auto transport,
      AsynchronousByteTransport::CreateSandboxeeSide(std::move(buffer)));

  raw_comms_ = std::make_unique<SharedMemComms>(
      std::make_unique<RawCommsFdImpl>(
          std::move(std::get<RawCommsFdImpl>(raw_comms_))),
      std::move(transport), false);
  return absl::OkStatus();
}

}  // namespace sandbox2
