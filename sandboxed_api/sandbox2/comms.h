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

// The sandbox2::Comms class uses AF_UNIX sockets (man 7 unix) to send pieces of
// data between processes. It uses the TLV encoding and provides some useful
// helpers.
//
// The endianness is platform-specific, but as it can be used over abstract
// sockets only, that's not a problem.

#ifndef SANDBOXED_API_SANDBOX2_COMMS_H_
#define SANDBOXED_API_SANDBOX2_COMMS_H_

#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "absl/base/attributes.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "google/protobuf/message_lite.h"
#include "sandboxed_api/sandbox2/util/asynchronous_byte_transport.h"
#include "sandboxed_api/util/fileops.h"

namespace proto2 {
class Message;
}  // namespace proto2

namespace sandbox2 {

// Envvar indicating that this process should not start the fork-server.
constexpr inline char kForkServerDisableEnv[] = "SANDBOX2_NOFORKSERVER";

class Client;

class Comms {
 public:
  struct DefaultConnectionTag {};

  // Default tags, custom tags should be <0x80000000.
  static constexpr uint32_t kTagBool = 0x80000001;
  static constexpr uint32_t kTagInt8 = 0x80000002;
  static constexpr uint32_t kTagUint8 = 0x80000003;
  static constexpr uint32_t kTagInt16 = 0x80000004;
  static constexpr uint32_t kTagUint16 = 0x80000005;
  static constexpr uint32_t kTagInt32 = 0x80000006;
  static constexpr uint32_t kTagUint32 = 0x80000007;
  static constexpr uint32_t kTagInt64 = 0x80000008;
  static constexpr uint32_t kTagUint64 = 0x80000009;
  static constexpr uint32_t kTagString = 0x80000100;
  static constexpr uint32_t kTagBytes = 0x80000101;
  static constexpr uint32_t kTagProto2 = 0x80000102;
  static constexpr uint32_t kTagBarrier = 0x80000103;
  static constexpr uint32_t kTagVersion = 0x80000104;
  static constexpr uint32_t kTagFd = 0X80000201;
  static constexpr uint32_t kTagCreds = 0X80000202;
  static constexpr uint32_t kTagCommsUpgrade = 0x80000203;
  static constexpr uint32_t kTagCommsNoUpgrade = 0x80000204;
  static constexpr uint32_t kTagLatencyBreakdown = 0x80000205;

  // Any payload size above this limit will LOG(WARNING).
  static constexpr size_t kWarnMsgSize = (256ULL << 20);

  // A high file descriptor number to be used with certain fork server request
  // modes to map the target executable. This is considered to be an
  // implementation detail.
  // This number is chosen so that low FD numbers are not interfered with.
  static constexpr int kSandbox2TargetExecFD = 1022;

  // Sandbox2-specific convention where FD=1023 is always passed to the
  // sandboxed process as a communication channel (encapsulated in the
  // sandbox2::Comms object at the server-side).
  static constexpr int kSandbox2ClientCommsFD = 1023;

  // Within SendTLV, a stack-allocated buffer is created to contiguously store
  // the TLV in order to perform one call to Send.
  // If the TLV is larger than the size below, two calls to Send are
  // used.
  static constexpr size_t kSendTLVTempBufferSize = 1024;

  static constexpr DefaultConnectionTag kDefaultConnection = {};

  static constexpr const char* kSandbox2CommsFDEnvVar = "SANDBOX2_COMMS_FD";

  static absl::StatusOr<Comms> Connect(const std::string& socket_name,
                                       bool abstract_uds = true);

  Comms(Comms&& other) : raw_comms_(RawCommsFdImpl(-1)) {
    *this = std::move(other);
  }
  Comms& operator=(Comms&& other) {
    if (this != &other) {
      using std::swap;
      swap(*this, other);
      other.Terminate();
    }
    return *this;
  }

  Comms(const Comms&) = delete;
  Comms& operator=(const Comms&) = delete;

  // Instantiates a pre-connected object. This will use the socket based comms.
  // Takes ownership over fd, which will be closed on object's destruction.
  explicit Comms(int socket_fd, absl::string_view name = "");

  // Instantiates a pre-connected object using the default connection params.
  explicit Comms(DefaultConnectionTag);

  ~Comms();

  // Terminates all underlying file descriptors, and sets the status of the
  // Comms object to TERMINATED.
  void Terminate();

  // Returns the already connected socket FD.
  int GetConnectionFD() const;

  bool IsConnected() const { return !IsTerminated(); }
  bool IsTerminated() const { return GetRawComms()->IsTerminated(); }

  // Returns the maximum size of a message that can be send over the comms
  // channel.
  // Note: The actual size is "unlimited", although the Buffer API is more
  // efficient for large transfers. There is an arbitrary limit to ~2GiB to
  // avoid protobuf serialization issues.
  size_t GetMaxMsgSize() const { return std::numeric_limits<int32_t>::max(); }

  bool SendTLV(uint32_t tag, size_t length, const void* value);
  // Receive a TLV structure, the memory for the value will be allocated
  // by std::vector.
  bool RecvTLV(uint32_t* tag, std::vector<uint8_t>* value);
  // Receive a TLV structure, the memory for the value will be allocated
  // by std::string.
  bool RecvTLV(uint32_t* tag, std::string* value);
  // Receives a TLV value into a specified buffer without allocating memory.
  bool RecvTLV(uint32_t* tag, size_t* length, void* buffer, size_t buffer_size,
               std::optional<uint32_t> expected_tag = std::nullopt);

  // Exchange a TLV message (Send request, receive response).
  bool ExchangeTLV(uint32_t send_tag, absl::Span<const uint8_t> send_value,
                   uint32_t* recv_tag, std::vector<uint8_t>* recv_value);

  // Sends/receives various types of data.
  bool RecvUint8(uint8_t* v) { return RecvIntGeneric(v, kTagUint8); }
  bool SendUint8(uint8_t v) { return SendGeneric(v, kTagUint8); }
  bool RecvInt8(int8_t* v) { return RecvIntGeneric(v, kTagInt8); }
  bool SendInt8(int8_t v) { return SendGeneric(v, kTagInt8); }
  bool RecvUint16(uint16_t* v) { return RecvIntGeneric(v, kTagUint16); }
  bool SendUint16(uint16_t v) { return SendGeneric(v, kTagUint16); }
  bool RecvInt16(int16_t* v) { return RecvIntGeneric(v, kTagInt16); }
  bool SendInt16(int16_t v) { return SendGeneric(v, kTagInt16); }
  bool RecvUint32(uint32_t* v) { return RecvIntGeneric(v, kTagUint32); }
  bool SendUint32(uint32_t v) { return SendGeneric(v, kTagUint32); }
  bool RecvInt32(int32_t* v) { return RecvIntGeneric(v, kTagInt32); }
  bool SendInt32(int32_t v) { return SendGeneric(v, kTagInt32); }
  bool RecvUint64(uint64_t* v) { return RecvIntGeneric(v, kTagUint64); }
  bool SendUint64(uint64_t v) { return SendGeneric(v, kTagUint64); }
  bool RecvInt64(int64_t* v) { return RecvIntGeneric(v, kTagInt64); }
  bool SendInt64(int64_t v) { return SendGeneric(v, kTagInt64); }
  bool RecvBool(bool* v) {
    uint8_t tmp;
    static_assert(sizeof(bool) == sizeof(uint8_t));
    if (!RecvIntGeneric(&tmp, kTagBool)) {
      return false;
    }
    *v = tmp != 0;
    return true;
  }
  bool SendBool(bool v) { return SendGeneric(v, kTagBool); }
  bool RecvString(std::string* v);
  bool SendString(const std::string& v);
  bool RecvBarrier() {
    uint32_t tag;
    size_t length;
    return RecvTLV(&tag, &length, nullptr, 0, kTagBarrier);
  }
  bool SendBarrier() { return SendTLV(kTagBarrier, 0, nullptr); }

  bool RecvBytes(std::vector<uint8_t>* buffer);
  bool SendBytes(const uint8_t* v, size_t len);
  bool SendBytes(const std::vector<uint8_t>& buffer);

  // Receives remote process credentials.
  bool SendCreds();
  bool RecvCreds(pid_t* pid, uid_t* uid, gid_t* gid);
  bool GetPeerCreds(pid_t* pid, uid_t* uid, gid_t* gid);

  // Receives/sends file descriptors.
  bool RecvFD(int* fd);
  bool SendFD(int fd);
  // Convenience wrapper for RecvFD() that creates an FDCloser.
  bool RecvFD(sapi::file_util::fileops::FDCloser* fd) {
    int raw_fd;
    bool ok = RecvFD(&raw_fd);
    if (ok) {
      *fd = sapi::file_util::fileops::FDCloser(raw_fd);
    }
    return ok;
  }

  // Receives/sends protobufs.
  // Frames exceeding `max_msg_size` are rejected before allocating or reading
  // payload bytes (`kResourceExhausted` / `false`).
  bool RecvProtoBuf(google::protobuf::MessageLite* message,
                    size_t max_msg_size = std::numeric_limits<size_t>::max());
  absl::Status RecvProtoBufWithStatus(
      google::protobuf::MessageLite* message,
      size_t max_msg_size = std::numeric_limits<size_t>::max());
  bool SendProtoBuf(const google::protobuf::MessageLite& message);

  // Receives/sends Status objects.
  bool RecvStatus(absl::Status* status);
  bool SendStatus(const absl::Status& status);

  void Swap(Comms& other) {
    if (this == &other) {
      return;
    }
    using std::swap;
    swap(name_, other.name_);
    swap(abstract_uds_, other.abstract_uds_);
    swap(raw_comms_, other.raw_comms_);
  }

  friend void swap(Comms& x, Comms& y) { return x.Swap(y); }

  // Sends a message indicating whether the comms should be upgraded to shared
  // memory. If so, also sends the memfd to use for the upgrade.
  // If shared_memory_comms_size is nullopt, the comms will not be upgraded.
  absl::Status SendSharedMemUpgradeRequest(
      std::optional<size_t> shared_memory_comms_size);

  // Receives a message indicating whether the comms should be upgraded to
  // shared memory. If so, also receives the memfd to use for the upgrade and
  // upgrades the comms to shared memory.
  absl::Status RecvSharedMemUpgrade();

 protected:
  class RawComms {
   public:
    virtual ~RawComms() {};
    virtual int GetConnectionFD() const = 0;
    virtual void MoveToAnotherFd() = 0;
    virtual ssize_t RawSend(const void* data, size_t len) = 0;
    virtual ssize_t RawRecv(void* data, size_t len) = 0;
    // This method first sends the entire send_data and then immediately
    // receives the entire recv_data. It returns the number of bytes
    // successfully received. It is expected that the entire send_data is sent
    // before any data is received. In case of failure, it returns -1.
    virtual std::optional<ssize_t> RawExchange(const void* send_data,
                                               size_t send_len, void* recv_data,
                                               size_t recv_len) {
      return std::nullopt;
    }
    virtual ssize_t RawSendMsg(const void* msg) = 0;
    virtual ssize_t RawRecvMsg(void* msg) = 0;
    virtual void Terminate() = 0;
    virtual bool IsTerminated() const = 0;
  };

  class RawCommsFdImpl : public RawComms {
   public:
    RawCommsFdImpl(int fd) : connection_fd_(fd) {}
    int GetConnectionFD() const override;
    void MoveToAnotherFd() override;
    ssize_t RawSend(const void* data, size_t len) override;
    ssize_t RawRecv(void* data, size_t len) override;
    ssize_t RawSendMsg(const void* msg) override;
    ssize_t RawRecvMsg(void* msg) override;
    void Terminate() override;
    bool IsTerminated() const override;

   private:
    sapi::file_util::fileops::FDCloser connection_fd_;
  };

  class SharedMemComms : public RawComms {
   public:
    SharedMemComms(std::unique_ptr<RawComms> lower_comms,
                   std::unique_ptr<AsynchronousByteTransport> transport,
                   bool server_side);
    ~SharedMemComms() override;

    // Not movable due to atomic members.
    SharedMemComms(SharedMemComms&&) = delete;
    SharedMemComms& operator=(SharedMemComms&&) = delete;

    void MoveToAnotherFd() override;
    ssize_t RawSendMsg(const void* msg) override {
      return lower_comms_->RawSendMsg(msg);
    }
    ssize_t RawRecvMsg(void* msg) override {
      return lower_comms_->RawRecvMsg(msg);
    }
    int GetConnectionFD() const override {
      return lower_comms_->GetConnectionFD();
    }
    void Terminate() override {
      if (terminated_.test_and_set(std::memory_order_relaxed)) {
        return;
      }
      transport_->Terminate();
    }
    bool IsTerminated() const override {
      return terminated_.test(std::memory_order_relaxed);
    }
    ssize_t RawSend(const void* data, size_t len) override;
    ssize_t RawRecv(void* data, size_t len) override;
    std::optional<ssize_t> RawExchange(const void* send_data, size_t send_len,
                                       void* recv_data,
                                       size_t recv_len) override;

   private:
    class SocketObserver;

    std::unique_ptr<RawComms> lower_comms_;
    std::unique_ptr<AsynchronousByteTransport> transport_;
    std::unique_ptr<SocketObserver> socket_observer_;
    std::atomic_flag terminated_ = false;
  };

 private:
  friend class Client;

  class ProtoCopyingOutputStream;

  // Connection parameters.
  std::string name_;
  bool abstract_uds_ = true;
  std::variant<std::unique_ptr<RawComms>, RawCommsFdImpl> raw_comms_;

  // Special struct for passing credentials or FDs.
  // When passing credentials or FDs, it inlines the value. This is important as
  // the data is transmitted using sendmsg/recvmsg instead of send/recv.
  // It is also used when sending/receiving through SendTLV/RecvTLV to reduce
  // writes/reads, although the value is written/read separately.
  struct ABSL_ATTRIBUTE_PACKED InternalTLV {
    uint32_t tag;
    size_t len;
  };

  Comms(std::unique_ptr<RawComms> raw_comms)
      : raw_comms_(std::move(raw_comms)) {}

  RawComms* GetRawComms() {
    RawComms* raw_comms = std::get_if<RawCommsFdImpl>(&raw_comms_);
    if (!raw_comms) {
      raw_comms = std::get<std::unique_ptr<RawComms>>(raw_comms_).get();
    }
    return raw_comms;
  }

  const RawComms* GetRawComms() const {
    const RawComms* raw_comms = std::get_if<RawCommsFdImpl>(&raw_comms_);
    if (!raw_comms) {
      raw_comms = std::get<std::unique_ptr<RawComms>>(raw_comms_).get();
    }
    return raw_comms;
  }

  // Moves the comms fd to an other free file descriptor.
  void MoveToAnotherFd();

  bool SendFD(int fd, uint32_t tag);

  // If the comms is upgraded to shared memory, this will receive the memfd and
  // return true. If the comms is not upgraded, it will return true but set the
  // fd to -1. Otherwise, it will return false.
  bool RecvSharedMemUpgradeResponse(int* fd);

  // Support for EINTR and size completion.
  bool Send(const void* data, size_t len);
  bool Recv(void* data, size_t len);

  // Receives tag and length.
  bool RecvTL(uint32_t* tag, size_t* length);

  template <typename T>
  // T has to be a ContiguousContainer, use std::contiguous_iterator as a
  // proxy for this requirement.
    requires std::contiguous_iterator<typename T::iterator> &&
             std::contiguous_iterator<typename T::const_iterator>
  bool RecvTLVGeneric(uint32_t* tag, T* value) {
    size_t length;
    if (!RecvTL(tag, &length)) {
      return false;
    }

    value->resize(length);
    return length == 0 ||
           Recv(reinterpret_cast<uint8_t*>(value->data()), length);
  }

  // Receives arbitrary integers.
  bool RecvInt(void* buffer, size_t len, uint32_t tag);

  template <typename T>
  bool RecvIntGeneric(T* output, uint32_t tag) {
    return RecvInt(output, sizeof(T), tag);
  }

  template <typename T>
  bool SendGeneric(T value, uint32_t tag) {
    return SendTLV(tag, sizeof(T), &value);
  }

  bool RecvFDImpl(void* vmsg, int* fd);
  bool RecvMsg(InternalTLV* tlv, absl::Span<char> data, void* vmsg);
  bool SendMsg(const InternalTLV& tlv, absl::string_view data, void* cmsg,
               size_t cmsg_len);

  // Send data and immediately receive data, leveraging smart context switching
  // if supported by the transport.
  bool Exchange(const void* send_data, size_t send_len, void* recv_data,
                size_t recv_len);
};

class ListeningComms {
 public:
  static absl::StatusOr<ListeningComms> Create(absl::string_view socket_name,
                                               bool abstract_uds = true);

  ListeningComms(ListeningComms&& other) = default;
  ListeningComms& operator=(ListeningComms&& other) = default;

  ~ListeningComms() = default;

  absl::StatusOr<Comms> Accept();

 private:
  ListeningComms(absl::string_view socket_name, bool abstract_uds)
      : socket_name_(socket_name), abstract_uds_(abstract_uds), bind_fd_(-1) {}

  absl::Status Listen();

  std::string socket_name_;
  bool abstract_uds_;
  sapi::file_util::fileops::FDCloser bind_fd_;
};

}  // namespace sandbox2

#endif  // SANDBOXED_API_SANDBOX2_COMMS_H_
