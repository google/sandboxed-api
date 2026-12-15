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

#include "sandboxed_api/sandbox2/util/asynchronous_byte_transport.h"

#include <linux/prctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/log/check.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "sandboxed_api/sandbox2/buffer.h"
#include "sandboxed_api/sandbox2/comms.h"
#include "sandboxed_api/testing.h"
#include "sandboxed_api/util/fileops.h"
#include "sandboxed_api/util/raw_logging.h"
#include "sandboxed_api/util/thread.h"

namespace sandbox2 {

class AsynchronousByteTransportPeer {
 public:
  static constexpr uint32_t kConnectionClosedBit =
      AsynchronousByteTransport::kConnectionClosedBit;
  static constexpr uint32_t kWriteIndexMask =
      AsynchronousByteTransport::kWriteIndexMask;

  // Simulates `Read` finishing a chunk (`state = write_index`, read before
  // `Terminate()`) while the peer concurrently sets `kConnectionClosedBit` on
  // `read_channel_->state`. `ResetWriteIndex` must preserve
  // `kConnectionClosedBit` on the retry CAS.
  static bool SimulateConcurrentCloseDuringResetWriteIndex(
      AsynchronousByteTransport* transport, uint32_t write_index) {
    transport->read_channel_->state.store(write_index | kConnectionClosedBit,
                                          std::memory_order_release);
    return transport->ResetWriteIndex(transport->read_channel_, write_index);
  }

  static uint32_t LoadReadChannelState(AsynchronousByteTransport* transport) {
    return transport->read_channel_->state.load(std::memory_order_acquire);
  }

  static void StoreReadChannelState(AsynchronousByteTransport* transport,
                                    uint32_t state) {
    transport->read_channel_->state.store(state, std::memory_order_release);
  }
};

namespace {

using ::absl_testing::StatusIs;

class ScopedTimeout {
 public:
  ScopedTimeout(sandbox2::AsynchronousByteTransport* transport,
                absl::Duration timeout)
      : transport_(transport), timeout_(timeout) {
    thread_ = sapi::Thread(this, &ScopedTimeout::Run, "ScopedTimeout");
    start_notification_.WaitForNotification();
  }
  ~ScopedTimeout() {
    finish_notification_.Notify();
    thread_.Join();
  }
  void Run() {
    start_notification_.Notify();
    bool done = finish_notification_.WaitForNotificationWithTimeout(timeout_);
    if (!done) {
      transport_->Terminate();
    }
  }

 private:
  sandbox2::AsynchronousByteTransport* transport_;
  sapi::Thread thread_;
  absl::Notification start_notification_, finish_notification_;
  absl::Duration timeout_;
};

// Helper class to communicate with a fake sandboxee process that reads commands
// from a pipe and communicates with the host process through the
// AsynchronousByteTransport.
class TestHelper {
 public:
  enum class ActionType { kSend, kExchange, kRecv, kTerminate };
  explicit TestHelper() {}

  void StartAsync(int memfd, size_t data_size) {
    int socket_fds[2];
    CHECK_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, socket_fds), 0);

    SAPI_ASSERT_OK_AND_ASSIGN(
        auto buffer_client,
        sandbox2::Buffer::CreateFromFd(
            sapi::file_util::fileops::FDCloser(dup(memfd)), data_size));
    SAPI_ASSERT_OK_AND_ASSIGN(
        auto transport_client,
        sandbox2::AsynchronousByteTransport::CreateSandboxeeSide(
            std::move(buffer_client)));

    std::vector<uint8_t> data_buf(data_size * 4);
    std::vector<uint8_t> data_to_send_buf(data_size * 4);
    std::vector<uint8_t> data_to_recv_buf(data_size * 4);
    std::vector<uint8_t> recv_data_buf(data_size * 4);

    sandbox2::Comms comms_child(socket_fds[0], "test_comms_sandboxee");

    pid_ = fork();
    CHECK_NE(pid_, -1);
    if (pid_ == 0) {
      // At this point, we should avoid any heap allocations to prevent
      // potential deadlocks in TCMalloc.
      SAPI_RAW_CHECK(prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) == 0,
                     "Failed to set PR_SET_PDEATHSIG");
      close(socket_fds[1]);
      Communicate(&comms_child, transport_client.get(),
                  absl::MakeSpan(data_buf), absl::MakeSpan(data_to_send_buf),
                  absl::MakeSpan(data_to_recv_buf),
                  absl::MakeSpan(recv_data_buf));
      close(socket_fds[0]);
      _exit(0);
    }
    comms_ = std::make_unique<sandbox2::Comms>(socket_fds[1], "test_comms");
  }

  void Stop() {
    if (pid_ == -1) {
      return;
    }
    comms_->Terminate();
    comms_.reset();
    int status;
    ASSERT_EQ(waitpid(pid_, &status, 0), pid_);
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQ(WEXITSTATUS(status), 0);
    pid_ = -1;
  }

  void RequestSend(absl::Span<const uint8_t> data) {
    SendAction(TestHelper::ActionType::kSend, data);
  }

  void RequestExchange(absl::Span<const uint8_t> data,
                       absl::Span<const uint8_t> data_to_recv) {
    SendAction(TestHelper::ActionType::kExchange, data, data_to_recv);
  }

  void RequestRecv(absl::Span<const uint8_t> data) {
    SendAction(TestHelper::ActionType::kRecv, data);
  }

  void RequestTerminate() {
    ActionType action_type = ActionType::kTerminate;
    ASSERT_TRUE(comms_->SendInt32(static_cast<int32_t>(action_type)));
  }

 private:
  void Communicate(sandbox2::Comms* comms,
                   sandbox2::AsynchronousByteTransport* transport_client,
                   absl::Span<uint8_t> data_buf,
                   absl::Span<uint8_t> data_to_send_buf,
                   absl::Span<uint8_t> data_to_recv_buf,
                   absl::Span<uint8_t> recv_data_buf) {
    // This function should avoid allocations to avoid any potential deadlocks
    // in TCMalloc. This is why we use fixed-size buffers and raw logging.
    ActionType action_type;
    uint32_t tag;
    size_t len;
    while (comms->RecvInt32(reinterpret_cast<int32_t*>(&action_type))) {
      if (action_type == ActionType::kSend) {
        SAPI_RAW_CHECK(
            comms->RecvTLV(&tag, &len, data_buf.data(), data_buf.size(),
                           sandbox2::Comms::kTagBytes),
            "RecvTLV failed");
        SAPI_RAW_CHECK(transport_client->Send(data_buf.subspan(0, len)).ok(),
                       "Send failed");
      } else if (action_type == ActionType::kExchange) {
        SAPI_RAW_CHECK(
            comms->RecvTLV(&tag, &len, data_to_send_buf.data(),
                           data_to_send_buf.size(), sandbox2::Comms::kTagBytes),
            "RecvTLV send_data failed");
        size_t send_len = len;
        SAPI_RAW_CHECK(
            comms->RecvTLV(&tag, &len, data_to_recv_buf.data(),
                           data_to_recv_buf.size(), sandbox2::Comms::kTagBytes),
            "RecvTLV recv_data failed");
        size_t recv_len = len;
        SAPI_RAW_CHECK(transport_client
                           ->Exchange(data_to_send_buf.subspan(0, send_len),
                                      recv_data_buf.subspan(0, recv_len))
                           .ok(),
                       "Exchange failed");
        SAPI_RAW_CHECK(recv_data_buf.subspan(0, recv_len) ==
                           data_to_recv_buf.subspan(0, recv_len),
                       "Exchange data mismatch");
      } else if (action_type == ActionType::kRecv) {
        SAPI_RAW_CHECK(
            comms->RecvTLV(&tag, &len, data_buf.data(), data_buf.size(),
                           sandbox2::Comms::kTagBytes),
            "RecvTLV failed");
        SAPI_RAW_CHECK(
            transport_client->Recv(recv_data_buf.subspan(0, len)).ok(),
            "Recv failed");
        SAPI_RAW_CHECK(
            recv_data_buf.subspan(0, len) == data_buf.subspan(0, len),
            "Recv data mismatch");
      } else if (action_type == ActionType::kTerminate) {
        transport_client->Terminate();
      }
    }
  }

  void SendAction(TestHelper::ActionType action_type,
                  absl::Span<const uint8_t> data,
                  absl::Span<const uint8_t> data_to_recv = {}) {
    ASSERT_TRUE(comms_->SendInt32(static_cast<int32_t>(action_type)));
    ASSERT_TRUE(comms_->SendBytes(data.data(), data.size()));
    if (!data_to_recv.empty()) {
      ASSERT_TRUE(comms_->SendBytes(data_to_recv.data(), data_to_recv.size()));
    }
  }

  std::unique_ptr<sandbox2::Comms> comms_;
  pid_t pid_ = -1;
};

class AsynchronousByteTransportTest
    : public ::testing::TestWithParam<
          sandbox2::AsynchronousByteTransport::SynchronizationType> {
 protected:
  void SetUp() override {
    SAPI_ASSERT_OK_AND_ASSIGN(auto buffer,
                              sandbox2::Buffer::CreateWithSize(buffer_size_));
    buffer_data_ = absl::MakeSpan(buffer->data(), buffer->size());
    memset(buffer->data(), 0x41, 4 << 10);
    int memfd = buffer->fd();
    size_t size = buffer->size();
    sandbox2::AsynchronousByteTransport::SynchronizationType
        synchronization_type = GetParam();
    SAPI_ASSERT_OK_AND_ASSIGN(
        transport_, sandbox2::AsynchronousByteTransport::CreateHostSide(
                        std::move(buffer), synchronization_type));
    test_helper_.StartAsync(memfd, size);
    timeout_ =
        std::make_unique<ScopedTimeout>(GetTransport(), absl::Seconds(5));
  }

  void TearDown() override {
    test_helper_.Stop();
    timeout_.reset();
  }

  sandbox2::AsynchronousByteTransport* GetTransport() {
    return transport_.get();
  }

  size_t GetBufferSize() const { return buffer_size_; }

  absl::Span<uint8_t> GetBufferData() { return buffer_data_; }

 protected:
  TestHelper test_helper_;

 private:
  size_t buffer_size_ = 132 << 10;
  absl::Span<uint8_t> buffer_data_;
  std::unique_ptr<ScopedTimeout> timeout_;
  std::unique_ptr<sandbox2::AsynchronousByteTransport> transport_;
};

TEST_P(AsynchronousByteTransportTest, SendRecv) {
  std::vector<uint8_t> data(10, 'a');
  test_helper_.RequestSend(data);
  data = std::vector<uint8_t>(10, 'b');
  test_helper_.RequestRecv(data);

  std::vector<uint8_t> data_recv(10);
  ABSL_ASSERT_OK(GetTransport()->Recv(
      absl::Span<uint8_t>(data_recv.data(), data_recv.size())));
  ASSERT_EQ(data_recv, std::vector<uint8_t>(10, 'a'));
  data = std::vector<uint8_t>(10, 'b');
  ABSL_ASSERT_OK(GetTransport()->Send(data));
}

TEST_P(AsynchronousByteTransportTest, SendRecvMultiple) {
  static constexpr int kNumberOfIterations = 100;
  for (int i = 0; i < kNumberOfIterations; ++i) {
    std::vector<uint8_t> data_a(10, 'a' + i);
    std::vector<uint8_t> data_b(10, 'b' + i);

    test_helper_.RequestSend(data_a);
    std::vector<uint8_t> data_recv(10);
    ABSL_ASSERT_OK(GetTransport()->Recv(
        absl::Span<uint8_t>(data_recv.data(), data_recv.size())));
    ASSERT_EQ(data_recv, data_a);
    test_helper_.RequestRecv(data_b);
    ABSL_ASSERT_OK(GetTransport()->Send(data_b));
  }
}

TEST_P(AsynchronousByteTransportTest, SendWillRead) {
  test_helper_.RequestRecv(std::vector<uint8_t>(10, 'a'));
  test_helper_.RequestExchange(std::vector<uint8_t>(10, 'b'),
                               std::vector<uint8_t>(10, 'c'));
  // Wait for the sandboxee to block in Recv() (setting kWaitForReadingBit) so
  // that Exchange() below enters TransferInternal() while the read channel is
  // still empty.
  absl::SleepFor(absl::Milliseconds(10));
  std::vector<uint8_t> data_recv(10);
  ABSL_ASSERT_OK(GetTransport()->Exchange(
      std::vector<uint8_t>(10, 'a'),
      absl::Span<uint8_t>(data_recv.data(), data_recv.size())));
  ASSERT_EQ(data_recv, std::vector<uint8_t>(10, 'b'));
  ABSL_ASSERT_OK(GetTransport()->Send(std::vector<uint8_t>(10, 'c')));
}

TEST_P(AsynchronousByteTransportTest, SendWillReadMultiChunk) {
  for (size_t size : {size_t{8192}, size_t{8193}, size_t{16384}}) {
    std::vector<uint8_t> data_a(size, 'a');
    std::vector<uint8_t> data_b(size, 'b');
    std::vector<uint8_t> data_c(10, 'c');
    test_helper_.RequestRecv(data_a);
    test_helper_.RequestExchange(data_b, data_c);
    // Wait for the sandboxee to block in Recv() (setting kWaitForReadingBit) so
    // Exchange() must only transfer control on the final chunk.
    absl::SleepFor(absl::Milliseconds(10));
    std::vector<uint8_t> data_recv(size);
    ABSL_ASSERT_OK(GetTransport()->Exchange(data_a, absl::MakeSpan(data_recv)));
    ASSERT_EQ(data_recv, data_b);
    ABSL_ASSERT_OK(GetTransport()->Send(data_c));
  }
  // Also exercise a payload larger than a single half-buffer (forces
  // WaitForWriting) while keeping the queued reply small on the control socket.
  std::vector<uint8_t> large_a(GetBufferSize(), 'x');
  std::vector<uint8_t> small_b(10, 'y');
  std::vector<uint8_t> small_c(10, 'z');
  test_helper_.RequestRecv(large_a);
  test_helper_.RequestExchange(small_b, small_c);
  absl::SleepFor(absl::Milliseconds(10));
  std::vector<uint8_t> small_recv(10);
  ABSL_ASSERT_OK(GetTransport()->Exchange(large_a, absl::MakeSpan(small_recv)));
  ASSERT_EQ(small_recv, small_b);
  ABSL_ASSERT_OK(GetTransport()->Send(small_c));
}

TEST_P(AsynchronousByteTransportTest, SendRecvMultipleWillRead) {
  static constexpr int kNumberOfIterations = 100;
  for (int i = 0; i < kNumberOfIterations; ++i) {
    std::vector<uint8_t> data_a(10, 'a' + i);
    std::vector<uint8_t> data_b(10, 'b' + i);
    std::vector<uint8_t> data_c(10, 'c' + i);

    test_helper_.RequestRecv(data_a);
    test_helper_.RequestExchange(data_b, data_c);

    std::vector<uint8_t> data_recv(10);
    ABSL_ASSERT_OK(GetTransport()->Exchange(
        data_a, absl::Span<uint8_t>(data_recv.data(), data_recv.size())));
    ASSERT_EQ(data_recv, data_b);
    ABSL_ASSERT_OK(GetTransport()->Send(data_c));
  }
}

// On one side, we're using will then read, but on the other side, we're not.
TEST_P(AsynchronousByteTransportTest, OneSideWillThenRead) {
  static constexpr int kNumberOfIterations = 100;
  for (int i = 0; i < kNumberOfIterations; ++i) {
    std::vector<uint8_t> data_a(10, 'a' + i);
    std::vector<uint8_t> data_b(10, 'b' + i);
    std::vector<uint8_t> data_c(10, 'c' + i);

    test_helper_.RequestRecv(data_a);
    test_helper_.RequestExchange(data_b, data_c);

    ABSL_ASSERT_OK(GetTransport()->Send(data_a));
    std::vector<uint8_t> data_recv(10);
    ABSL_ASSERT_OK(GetTransport()->Recv(
        absl::Span<uint8_t>(data_recv.data(), data_recv.size())));
    ASSERT_EQ(data_recv, data_b);
    ABSL_ASSERT_OK(GetTransport()->Send(data_c));
  }
}

// Sending multiple large data works, even if sending multiple large messages
// that combined are larger than the buffer.
TEST_P(AsynchronousByteTransportTest, SendingMultipleLargeDataWorks) {
  size_t max_size = GetBufferSize();
  std::vector<uint8_t> data_1(max_size, 'a');
  std::vector<uint8_t> data_2(max_size, 'b');
  std::vector<uint8_t> data_3(max_size, 'c');
  std::vector<uint8_t> data_4(max_size, 'd');

  std::vector<uint8_t> data_recv(max_size);

  test_helper_.RequestRecv(data_1);
  ABSL_ASSERT_OK(GetTransport()->Send(data_1));
  test_helper_.RequestRecv(data_2);
  ABSL_ASSERT_OK(GetTransport()->Send(data_2));
  test_helper_.RequestSend(data_3);
  ABSL_ASSERT_OK(GetTransport()->Recv(
      absl::Span<uint8_t>(data_recv.data(), data_recv.size())));
  ASSERT_EQ(data_recv, data_3);
  test_helper_.RequestSend(data_4);
  ABSL_ASSERT_OK(GetTransport()->Recv(
      absl::Span<uint8_t>(data_recv.data(), data_recv.size())));
  ASSERT_EQ(data_recv, data_4);
}

TEST_P(AsynchronousByteTransportTest, SendLargeData) {
  // That's bigger than the buffer size, so we'll have to send and receive in
  // chunks.
  size_t max_size = GetBufferSize() * 4;
  std::vector<uint8_t> data_to_send(max_size, 'a');
  test_helper_.RequestRecv(data_to_send);
  ABSL_ASSERT_OK(GetTransport()->Send(data_to_send));
}

TEST_P(AsynchronousByteTransportTest, TerminateBeforeRecvWillNotBlock) {
  GetTransport()->Terminate();
  std::vector<uint8_t> data(100);
  ASSERT_THAT(
      GetTransport()->Recv(absl::Span<uint8_t>(data.data(), data.size())),
      StatusIs(absl::StatusCode::kAborted));
}

TEST_P(AsynchronousByteTransportTest, TerminateBeforeSendWillReturnError) {
  GetTransport()->Terminate();
  std::vector<uint8_t> data(100, 'a');
  ASSERT_THAT(
      GetTransport()->Send(absl::Span<const uint8_t>(data.data(), data.size())),
      StatusIs(absl::StatusCode::kAborted));
}

TEST_P(AsynchronousByteTransportTest, TerminateAfterRecvWakesUpWaiting) {
  ScopedTimeout timeout(GetTransport(), absl::Milliseconds(5));
  std::vector<uint8_t> data(100);
  ASSERT_THAT(
      GetTransport()->Recv(absl::Span<uint8_t>(data.data(), data.size())),
      StatusIs(absl::StatusCode::kAborted));
}

TEST_P(AsynchronousByteTransportTest, ReadDataThenTerminate) {
  std::vector<uint8_t> data(100, 'a');
  test_helper_.RequestSend(data);
  test_helper_.RequestTerminate();
  std::vector<uint8_t> data_recv(100);
  ABSL_ASSERT_OK(GetTransport()->Recv(
      absl::Span<uint8_t>(data_recv.data(), data_recv.size())));
  ASSERT_EQ(data_recv, data);
  ASSERT_THAT(GetTransport()->Recv(
                  absl::Span<uint8_t>(data_recv.data(), data_recv.size())),
              StatusIs(absl::StatusCode::kAborted));
}

TEST_P(AsynchronousByteTransportTest, ExchangeWhenDataIsAlreadyInTheBuffer) {
  std::vector<uint8_t> data(100, 'a');
  test_helper_.RequestSend(data);
  std::vector<uint8_t> data_to_send(100, 'b');
  test_helper_.RequestRecv(data_to_send);
  // Wait for the sandboxee to finish writing `data` into the host's read
  // channel and block in Recv() on the host's write channel so that Exchange()
  // below hits the short-circuit path in TransferInternal().
  absl::SleepFor(absl::Milliseconds(10));
  std::vector<uint8_t> data_recv(100);
  ABSL_ASSERT_OK(GetTransport()->Exchange(
      data_to_send, absl::Span<uint8_t>(data_recv.data(), data_recv.size())));
  ASSERT_EQ(data_recv, data);
}

TEST_P(AsynchronousByteTransportTest, LastReadAfterConnectionClosedWorks) {
  std::vector<uint8_t> data(100, 'a');
  test_helper_.RequestSend(data);
  test_helper_.RequestTerminate();
  std::vector<uint8_t> data_recv(100);
  ABSL_ASSERT_OK(GetTransport()->Recv(
      absl::Span<uint8_t>(data_recv.data(), data_recv.size())));
  ASSERT_EQ(data_recv, data);
}

TEST_P(AsynchronousByteTransportTest, TwoReadsAfterConnectionClosedFails) {
  std::vector<uint8_t> data(100, 'a');
  test_helper_.RequestSend(data);
  test_helper_.RequestTerminate();
  std::vector<uint8_t> data_recv(100);
  ABSL_ASSERT_OK(GetTransport()->Recv(
      absl::Span<uint8_t>(data_recv.data(), data_recv.size())));
  ASSERT_EQ(data_recv, data);
  ASSERT_THAT(GetTransport()->Recv(
                  absl::Span<uint8_t>(data_recv.data(), data_recv.size())),
              StatusIs(absl::StatusCode::kAborted));
}

TEST_P(AsynchronousByteTransportTest,
       DrainsMultipleChunksBeforeEofWhenPeerTerminatesConcurrently) {
  std::vector<uint8_t> header(12, 'h');
  std::vector<uint8_t> body(64, 'b');
  test_helper_.RequestSend(header);
  test_helper_.RequestSend(body);
  test_helper_.RequestTerminate();

  std::vector<uint8_t> header_recv(header.size());
  std::vector<uint8_t> body_recv(body.size());
  ABSL_ASSERT_OK(GetTransport()->Recv(absl::MakeSpan(header_recv)));
  EXPECT_EQ(header_recv, header);
  ABSL_ASSERT_OK(GetTransport()->Recv(absl::MakeSpan(body_recv)));
  EXPECT_EQ(body_recv, body);

  std::vector<uint8_t> eof_recv(1);
  EXPECT_THAT(GetTransport()->Recv(absl::MakeSpan(eof_recv)),
              StatusIs(absl::StatusCode::kAborted, "Connection closed"));
}

TEST_P(AsynchronousByteTransportTest,
       ReadMoreThanBufferWillNotTriggerOutOfBounds) {
  std::vector<uint8_t> data(10, 'a');
  ABSL_ASSERT_OK(GetTransport()->Send(
      absl::Span<const uint8_t>(data.data(), data.size() / 2)));
  test_helper_.RequestRecv(data);
  absl::SleepFor(absl::Milliseconds(10));
  ABSL_ASSERT_OK(GetTransport()->Send(absl::Span<const uint8_t>(
      data.data() + data.size() / 2, data.size() / 2)));
}

TEST_P(AsynchronousByteTransportTest, BufferTooSmall) {
  SAPI_ASSERT_OK_AND_ASSIGN(auto host_buffer,
                            sandbox2::Buffer::CreateWithSize(4 << 10));
  EXPECT_THAT(sandbox2::AsynchronousByteTransport::CreateHostSide(
                  std::move(host_buffer), GetParam()),
              StatusIs(absl::StatusCode::kInvalidArgument));

  SAPI_ASSERT_OK_AND_ASSIGN(auto sandboxee_buffer,
                            sandbox2::Buffer::CreateWithSize(4 << 10));
  EXPECT_THAT(sandbox2::AsynchronousByteTransport::CreateSandboxeeSide(
                  std::move(sandboxee_buffer)),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST_P(AsynchronousByteTransportTest, WriteIndexOutOfBounds) {
  memset(GetBufferData().data(), 0x41, 4 << 10);
  std::vector<uint8_t> data(10, 'a');

  EXPECT_THAT(
      GetTransport()->Send(data),
      StatusIs(absl::StatusCode::kOutOfRange, "Write index out of bounds"));
  EXPECT_THAT(
      GetTransport()->Recv(absl::MakeSpan(data)),
      StatusIs(absl::StatusCode::kOutOfRange, "Write index out of bounds"));
}

TEST_P(AsynchronousByteTransportTest, ReadIndexOutOfBounds) {
  std::vector<uint8_t> data(10, 'a');
  test_helper_.RequestSend(data);
  std::vector<uint8_t> data_recv(5);
  ABSL_ASSERT_OK(GetTransport()->Recv(absl::MakeSpan(data_recv)));
  ASSERT_EQ(data_recv, std::vector<uint8_t>(5, 'a'));

  memset(GetBufferData().data(), 0, 4 << 10);

  EXPECT_THAT(
      GetTransport()->Recv(absl::MakeSpan(data_recv)),
      StatusIs(absl::StatusCode::kOutOfRange, "Read index out of bounds"));
}

TEST_P(AsynchronousByteTransportTest,
       ResetWriteIndexPreservesConcurrentConnectionClosedBit) {
  ASSERT_TRUE(
      AsynchronousByteTransportPeer::
          SimulateConcurrentCloseDuringResetWriteIndex(GetTransport(), 16));
  EXPECT_EQ(AsynchronousByteTransportPeer::LoadReadChannelState(GetTransport()),
            AsynchronousByteTransportPeer::kConnectionClosedBit);

  std::vector<uint8_t> data_recv(16);
  EXPECT_THAT(GetTransport()->Recv(absl::MakeSpan(data_recv)),
              StatusIs(absl::StatusCode::kAborted, "Connection closed"));
}

TEST_P(AsynchronousByteTransportTest,
       TerminateStopsDrainingEvenIfPeerClearsConnectionClosedBit) {
  std::vector<uint8_t> data(10, 'a');
  test_helper_.RequestSend(data);
  // Wait for the sandboxee to finish publishing `data` into the read channel
  // before terminating locally.
  while ((AsynchronousByteTransportPeer::LoadReadChannelState(GetTransport()) &
          AsynchronousByteTransportPeer::kWriteIndexMask) < data.size()) {
    absl::SleepFor(absl::Milliseconds(1));
  }

  // Local `Terminate()` records closure in both shared channel state and
  // host-private `termination_state_`.
  GetTransport()->Terminate();

  // Simulate a compromised peer clearing `kConnectionClosedBit` in shared
  // memory while leaving the buffered bytes in place.
  AsynchronousByteTransportPeer::StoreReadChannelState(GetTransport(),
                                                       data.size());

  // The buffered bytes are drained, and host-private `termination_state_` must
  // still latch `last_data_was_read_`.
  std::vector<uint8_t> data_recv(data.size());
  ABSL_ASSERT_OK(GetTransport()->Recv(absl::MakeSpan(data_recv)));
  EXPECT_EQ(data_recv, data);

  // Even if the peer subsequently publishes more bytes without setting
  // `kConnectionClosedBit`, further reads must fail closed.
  AsynchronousByteTransportPeer::StoreReadChannelState(GetTransport(),
                                                       data.size());
  EXPECT_THAT(GetTransport()->Recv(absl::MakeSpan(data_recv)),
              StatusIs(absl::StatusCode::kAborted, "Connection closed"));
}

INSTANTIATE_TEST_SUITE_P(
    AsynchronousByteTransportTest, AsynchronousByteTransportTest,
    ::testing::Values(
        AsynchronousByteTransport::SynchronizationType::kFutex),
    [](const ::testing::TestParamInfo<
        AsynchronousByteTransport::SynchronizationType>& info) {
      switch (info.param) {
        using enum AsynchronousByteTransport::SynchronizationType;
        case kFutex:
          return "Futex";
        default:
          return "Invalid";
      }
    });

}  // namespace
}  // namespace sandbox2
