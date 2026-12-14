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

// Unittest for the sandbox2::Comms class.

#include "sandboxed_api/sandbox2/comms.h"

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "benchmark/benchmark.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/base/attributes.h"
#include "absl/container/fixed_array.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "sandboxed_api/sandbox2/comms_test.pb.h"
#include "sandboxed_api/sandbox2/sanitizer.h"
#include "sandboxed_api/testing.h"
#include "sandboxed_api/util/path.h"
#include "sandboxed_api/util/temp_file.h"
#include "sandboxed_api/util/thread.h"

namespace sandbox2 {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;
using ::testing::AnyOf;
using ::testing::Eq;
using ::testing::Ge;
using ::testing::IsEmpty;
using ::testing::IsFalse;
using ::testing::IsTrue;
using ::testing::Lt;
using ::testing::Not;

using CommunicationHandler = std::function<void(Comms* comms)>;

constexpr char kProtoStr[] = "ABCD";
static absl::string_view NullTestString() {
  static constexpr char kHelperStr[] = "test\0\n\r\t\x01\x02";
  return absl::string_view(kHelperStr, sizeof(kHelperStr) - 1);
}

// Helper function that handles the communication between the two handler
// functions.
void HandleCommunication(const CommunicationHandler& a,
                         const CommunicationHandler& b, bool passcred = false) {
  int sv[2];
  CHECK_NE(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), -1);
  if (passcred) {
    for (int i = 0; i < 2; ++i) {
      int val = 1;
      CHECK_NE(setsockopt(sv[i], SOL_SOCKET, SO_PASSCRED, &val, sizeof(val)),
               -1);
    }
  }

  // Start handler a.
  sapi::Thread remote([sv, &a]() {
    Comms my_comms(sv[1]);
    a(&my_comms);
  });

  // Accept connection and run handler b.
  {
    Comms comms(sv[0]);
    b(&comms);
  }
  remote.Join();
}

TEST(CommsTest, TestSendRecv8) {
  auto a = [](Comms* comms) {
    // Send Uint8.
    ASSERT_THAT(comms->SendUint8(192), IsTrue());

    // Recv Int8.
    int8_t tmp8;
    ASSERT_THAT(comms->RecvInt8(&tmp8), IsTrue());
    EXPECT_THAT(tmp8, Eq(-7));
  };
  auto b = [](Comms* comms) {
    // Recv Uint8.
    uint8_t tmpu8;
    ASSERT_THAT(comms->RecvUint8(&tmpu8), IsTrue());
    EXPECT_THAT(tmpu8, Eq(192));

    // Send Int8.
    ASSERT_THAT(comms->SendInt8(-7), IsTrue());
  };
  HandleCommunication(a, b);
}

TEST(CommsTest, TestSendRecv16) {
  auto a = [](Comms* comms) {
    // Send Uint16.
    ASSERT_THAT(comms->SendUint16(40001), IsTrue());

    // Recv Int16.
    int16_t tmp16;
    ASSERT_THAT(comms->RecvInt16(&tmp16), IsTrue());
    EXPECT_THAT(tmp16, Eq(-22050));
  };
  auto b = [](Comms* comms) {
    // Recv Uint16.
    uint16_t tmpu16;
    ASSERT_THAT(comms->RecvUint16(&tmpu16), IsTrue());
    EXPECT_THAT(tmpu16, Eq(40001));

    // Send Int16.
    ASSERT_THAT(comms->SendInt16(-22050), IsTrue());
  };
  HandleCommunication(a, b);
}

TEST(CommsTest, TestSendRecv32) {
  auto a = [](Comms* comms) {
    // SendUint32.
    ASSERT_THAT(comms->SendUint32(3221225472UL), IsTrue());

    // Recv Int32.
    int32_t tmp32;
    ASSERT_THAT(comms->RecvInt32(&tmp32), IsTrue());
    EXPECT_THAT(tmp32, Eq(-1073741824));
  };
  auto b = [](Comms* comms) {
    // Recv Uint32.
    uint32_t tmpu32;
    ASSERT_THAT(comms->RecvUint32(&tmpu32), IsTrue());
    EXPECT_THAT(tmpu32, Eq(3221225472UL));

    // Send Int32.
    ASSERT_THAT(comms->SendInt32(-1073741824), IsTrue());
  };
  HandleCommunication(a, b);
}

TEST(CommsTest, TestSendRecv64) {
  auto a = [](Comms* comms) {
    // SendUint64.
    ASSERT_THAT(comms->SendUint64(1099511627776ULL), IsTrue());

    // Recv Int64.
    int64_t tmp64;
    ASSERT_THAT(comms->RecvInt64(&tmp64), IsTrue());
    EXPECT_THAT(tmp64, Eq(-1099511627776LL));
  };
  auto b = [](Comms* comms) {
    // Recv Uint64.
    uint64_t tmpu64;
    ASSERT_THAT(comms->RecvUint64(&tmpu64), IsTrue());
    EXPECT_THAT(tmpu64, Eq(1099511627776ULL));

    // Send Int64.
    ASSERT_THAT(comms->SendInt64(-1099511627776LL), IsTrue());
  };
  HandleCommunication(a, b);
}

TEST(CommsTest, TestTypeMismatch) {
  auto a = [](Comms* comms) {
    uint8_t tmpu8;
    // Receive Int8 (but Uint8 expected).
    EXPECT_THAT(comms->RecvUint8(&tmpu8), IsFalse());
  };
  auto b = [](Comms* comms) {
    // Send Int8 (but Uint8 expected).
    ASSERT_THAT(comms->SendInt8(-93), IsTrue());
  };
  HandleCommunication(a, b);
}

TEST(CommsTest, TestSendRecvString) {
  auto a = [](Comms* comms) {
    std::string tmps;
    ASSERT_THAT(comms->RecvString(&tmps), IsTrue());
    EXPECT_TRUE(tmps == NullTestString());
    EXPECT_THAT(tmps.size(), Eq(NullTestString().size()));
  };
  auto b = [](Comms* comms) {
    ASSERT_THAT(comms->SendString(std::string(NullTestString())), IsTrue());
  };
  HandleCommunication(a, b);
}

TEST(CommsTest, TestSendRecvArray) {
  auto a = [](Comms* comms) {
    // Receive 1M bytes.
    std::vector<uint8_t> buffer;
    ASSERT_THAT(comms->RecvBytes(&buffer), IsTrue());
    EXPECT_THAT(buffer.size(), Eq(1024 * 1024));
  };
  auto b = [](Comms* comms) {
    // Send 1M bytes.
    std::vector<uint8_t> buffer(1024 * 1024, 0);
    ASSERT_THAT(comms->SendBytes(buffer), IsTrue());
  };
  HandleCommunication(a, b);
}

TEST(CommsTest, TestSendRecvEmptyArray) {
  auto a = [](Comms* comms) {
    std::vector<uint8_t> buffer;
    ASSERT_THAT(comms->RecvBytes(&buffer), IsTrue());
    EXPECT_THAT(buffer, IsEmpty());
  };
  auto b = [](Comms* comms) { ASSERT_THAT(comms->SendBytes({}), IsTrue()); };
  HandleCommunication(a, b);
}

TEST(CommsTest, TestSendRecvFD) {
  auto a = [](Comms* comms) {
    // Receive FD and test it.
    int fd = -1;
    ASSERT_THAT(comms->RecvFD(&fd), IsTrue());
    EXPECT_GE(fd, 0);
    EXPECT_NE(fcntl(fd, F_GETFD), -1);
    close(fd);
  };
  auto b = [](Comms* comms) {
    // Send our STDERR to the thread.
    ASSERT_THAT(comms->SendFD(STDERR_FILENO), IsTrue());
  };
  HandleCommunication(a, b);
}

TEST(CommsTest, TestSendRecvCreds) {
  pid_t pid = getpid();
  uid_t uid = getuid();
  gid_t gid = getgid();
  auto a = [&](Comms* comms) {
    // Receive FD and test it.
    pid_t recv_pid;
    uid_t recv_uid;
    gid_t recv_gid;
    ASSERT_THAT(comms->RecvCreds(&recv_pid, &recv_uid, &recv_gid), IsTrue());
    EXPECT_THAT(recv_pid, Eq(pid));
    EXPECT_THAT(recv_uid, Eq(uid));
    EXPECT_THAT(recv_gid, Eq(gid));
  };
  auto b = [](Comms* comms) {
    // Send our STDERR to the thread.
    ASSERT_THAT(comms->SendCreds(), IsTrue());
  };
  HandleCommunication(a, b, /*passcred=*/true);
}

TEST(CommsTest, RecvCredsHandlesMalformedCmsgLen) {
  constexpr int kMalformedCmsgLen = 5;
  ASSERT_THAT(kMalformedCmsgLen, Lt(sizeof(struct ucred)));
  auto a = [](Comms* comms) {
    pid_t pid = 0;
    uid_t uid = 0;
    gid_t gid = 0;
    // Should return false and not hang.
    EXPECT_THAT(comms->RecvCreds(&pid, &uid, &gid), IsFalse());
  };
  auto b = [](Comms* comms) {
    int fd = comms->GetConnectionFD();

    struct ABSL_ATTRIBUTE_PACKED TestInternalTLV {
      uint32_t tag;
      size_t len;
    } tlv = {Comms::kTagCreds, 0};

    iovec iov[1];
    iov[0].iov_base = &tlv;
    iov[0].iov_len = sizeof(tlv);

    char creds_msg[CMSG_SPACE(kMalformedCmsgLen)] = {0};
    cmsghdr* cmsg = reinterpret_cast<cmsghdr*>(creds_msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_CREDENTIALS;
    cmsg->cmsg_len = CMSG_LEN(kMalformedCmsgLen);

    msghdr msg = {
        .msg_iov = iov,
        .msg_iovlen = 1,
        .msg_control = creds_msg,
        .msg_controllen = sizeof(creds_msg),
    };

    // Note: The kernel might reject manual SCM_CREDENTIALS if they don't match,
    // or if they are malformed. If sendmsg fails with EINVAL, that's also a way
    // the system prevents malformed messages.
    errno = 0;
    sendmsg(fd, &msg, 0);
    EXPECT_THAT(errno, AnyOf(Eq(EINVAL),  // Kernel rejects malformed message.
                             Eq(0)));
  };
  HandleCommunication(a, b, /*passcred=*/true);
}

TEST(CommsTest, RecvCredsClosesFDs) {
  auto a = [](Comms* comms) {
    pid_t pid = 0;
    uid_t uid = 0;
    gid_t gid = 0;
    SAPI_ASSERT_OK_AND_ASSIGN(auto old_fds, sanitizer::GetListOfFDs());
    EXPECT_THAT(comms->RecvCreds(&pid, &uid, &gid), IsTrue());
    SAPI_ASSERT_OK_AND_ASSIGN(auto new_fds, sanitizer::GetListOfFDs());
    EXPECT_THAT(new_fds, Eq(old_fds));
  };
  auto b = [](Comms* comms) {
    // Fake the SendCreds with extra fds.
    int fd = comms->GetConnectionFD();
    struct ABSL_ATTRIBUTE_PACKED TestInternalTLV {
      uint32_t tag;
      size_t len;
    } tlv = {Comms::kTagCreds, 0};
    iovec iov[1];
    iov[0].iov_base = &tlv;
    iov[0].iov_len = sizeof(tlv);
    char fd_msg[CMSG_SPACE(sizeof(int) * 2)] = {0};
    cmsghdr* cmsg = reinterpret_cast<cmsghdr*>(fd_msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int) * 2);
    int* fds = reinterpret_cast<int*>(CMSG_DATA(cmsg));
    fds[0] = STDERR_FILENO;
    fds[1] = STDERR_FILENO;
    msghdr msg = {
        .msg_iov = iov,
        .msg_iovlen = 1,
        .msg_control = fd_msg,
        .msg_controllen = sizeof(fd_msg),
    };
    ASSERT_EQ(sendmsg(fd, &msg, 0), sizeof(tlv));
  };
  HandleCommunication(a, b, /*passcred=*/true);
}

TEST(CommsTest, TestSendRecvCredsFailsWithoutPassCred) {
  auto a = [](Comms* comms) {
    // Receive FD and test it.
    pid_t recv_pid;
    uid_t recv_uid;
    gid_t recv_gid;
    EXPECT_THAT(comms->RecvCreds(&recv_pid, &recv_uid, &recv_gid), IsFalse());
  };
  auto b = [](Comms* comms) { ASSERT_THAT(comms->SendCreds(), IsFalse()); };
  HandleCommunication(a, b, /*passcred=*/false);
}

TEST(CommsTest, TestSendRecvEmptyTLV) {
  auto a = [](Comms* comms) {
    // Receive TLV without a value.
    uint32_t tag;
    std::vector<uint8_t> value;
    ASSERT_THAT(comms->RecvTLV(&tag, &value), IsTrue());  // NOLINT
    EXPECT_THAT(tag, Eq(0x00DEADBE));
    EXPECT_THAT(value.size(), Eq(0));
  };
  auto b = [](Comms* comms) {
    // Send TLV without a value.
    ASSERT_THAT(comms->SendTLV(0x00DEADBE, 0, nullptr), IsTrue());
  };
  HandleCommunication(a, b);
}

TEST(CommsTest, TestSendRecvEmptyTLV2) {
  auto a = [](Comms* comms) {
    // Receive TLV without a value.
    uint32_t tag;
    std::vector<uint8_t> data;
    ASSERT_THAT(comms->RecvTLV(&tag, &data), IsTrue());
    EXPECT_THAT(tag, Eq(0x00DEADBE));
    EXPECT_THAT(data.size(), Eq(0));
  };
  auto b = [](Comms* comms) {
    // Send TLV without a value.
    ASSERT_THAT(comms->SendTLV(0x00DEADBE, 0, nullptr), IsTrue());
  };
  HandleCommunication(a, b);
}

TEST(CommsTest, TestSendRecvBarrier) {
  auto a = [](Comms* comms) {
    // Waits for a barrier, and then sends one.
    ASSERT_THAT(comms->RecvBarrier(), IsTrue());
    ASSERT_THAT(comms->SendBarrier(), IsTrue());
  };
  auto b = [](Comms* comms) {
    // Sends a barrier, and then waits for one.
    ASSERT_THAT(comms->SendBarrier(), IsTrue());
    ASSERT_THAT(comms->RecvBarrier(), IsTrue());
  };
  HandleCommunication(a, b);
}

TEST(CommsTest, TestSendRecvProto) {
  auto a = [](Comms* comms) {
    // Receive a ProtoBuf.
    std::unique_ptr<CommsTestMsg> comms_msg(new CommsTestMsg());
    ASSERT_THAT(comms->RecvProtoBuf(comms_msg.get()), IsTrue());
    ASSERT_THAT(comms_msg->value_size(), Eq(1));
    EXPECT_THAT(comms_msg->value(0), Eq(kProtoStr));
  };
  auto b = [](Comms* comms) {
    // Send a ProtoBuf.
    std::unique_ptr<CommsTestMsg> comms_msg(new CommsTestMsg());
    comms_msg->add_value(kProtoStr);
    ASSERT_THAT(comms_msg->value_size(), Eq(1));
    ASSERT_THAT(comms->SendProtoBuf(*comms_msg), IsTrue());
  };
  HandleCommunication(a, b);
}

TEST(CommsTest, TestSendRecvProtoMultiBlock) {
  // kMaxProtoBlockSize is 256KiB, so this data should span multiple blocks.
  const std::string data(2 * (256 << 10) + 123, 'x');
  auto a = [&data](Comms* comms) {
    CommsTestMsg msg;
    ASSERT_THAT(comms->RecvProtoBuf(&msg), IsTrue());
    ASSERT_THAT(msg.value_size(), Eq(1));
    EXPECT_THAT(msg.value(0), Eq(data));
  };
  auto b = [&data](Comms* comms) {
    CommsTestMsg msg;
    msg.add_value(data);
    ASSERT_THAT(comms->SendProtoBuf(msg), IsTrue());
  };
  HandleCommunication(a, b);
}

TEST(CommsTest, TestSendRecvStatusOK) {
  auto a = [](Comms* comms) {
    // Receive a good status.
    absl::Status status;
    ASSERT_THAT(comms->RecvStatus(&status), IsTrue());
    EXPECT_THAT(status, IsOk());
  };
  auto b = [](Comms* comms) {
    // Send a good status.
    ASSERT_THAT(comms->SendStatus(absl::OkStatus()), IsTrue());
  };
  HandleCommunication(a, b);
}

TEST(CommsTest, TestSendRecvStatusFailing) {
  auto a = [](Comms* comms) {
    // Receive a failing status.
    absl::Status status;
    ASSERT_THAT(comms->RecvStatus(&status), IsTrue());
    EXPECT_THAT(status, Not(IsOk()));
    EXPECT_THAT(status, StatusIs(absl::StatusCode::kInternal, "something odd"));
  };
  auto b = [](Comms* comms) {
    // Send a failing status.
    ASSERT_THAT(comms->SendStatus(
                    absl::Status{absl::StatusCode::kInternal, "something odd"}),
                IsTrue());
  };
  HandleCommunication(a, b);
}

TEST(CommsTest, TestUsesDistinctBuffers) {
  auto a = [](Comms* comms) {
    // Receive 1M bytes.
    std::vector<uint8_t> buffer1, buffer2;
    ASSERT_THAT(comms->RecvBytes(&buffer1), IsTrue());  // NOLINT
    EXPECT_THAT(buffer1.size(), Eq(1024 * 1024));

    ASSERT_THAT(comms->RecvBytes(&buffer2), IsTrue());  // NOLINT
    EXPECT_THAT(buffer2.size(), Eq(1024 * 1024));

    // Make sure we can access the buffer (memory was not free'd).
    // Probably only useful when running with ASAN/MSAN.
    EXPECT_THAT(buffer1[1024 * 1024 - 1], Eq(buffer1[1024 * 1024 - 1]));
    EXPECT_THAT(buffer2[1024 * 1024 - 1], Eq(buffer2[1024 * 1024 - 1]));
    EXPECT_NE(buffer1.data(), buffer2.data());
  };
  auto b = [](Comms* comms) {
    // Send 1M bytes.
    absl::FixedArray<uint8_t> buf(1024 * 1024);
    memset(buf.data(), 0, buf.size());
    ASSERT_THAT(comms->SendBytes(buf.data(), buf.size()), IsTrue());
    ASSERT_THAT(comms->SendBytes(buf.data(), buf.size()), IsTrue());
  };
  HandleCommunication(a, b);
}

TEST(CommsTest, TestSendRecvCredentials) {
  auto a = [](Comms* comms) {
    // Check credentials.
    pid_t pid;
    uid_t uid;
    gid_t gid;
    ASSERT_THAT(comms->GetPeerCreds(&pid, &uid, &gid), IsTrue());
    EXPECT_THAT(pid, Eq(getpid()));
    EXPECT_THAT(uid, Eq(getuid()));
    EXPECT_THAT(gid, Eq(getgid()));
  };
  auto b = [](Comms* comms) {
    // Nothing to do here.
  };
  HandleCommunication(a, b);
}

TEST(CommsTest, TestSendTooMuchData) {
  auto a = [](Comms* comms) {
    // Nothing to do here.
  };
  auto b = [](Comms* comms) {
    // Send too much data.
    ASSERT_THAT(comms->SendBytes(nullptr, comms->GetMaxMsgSize() + 1),
                IsFalse());
  };
  HandleCommunication(a, b);
}

TEST(CommsTest, TestSendRecvBytes) {
  auto a = [](Comms* comms) {
    std::vector<uint8_t> buffer;
    ASSERT_THAT(comms->RecvBytes(&buffer), IsTrue());
    ASSERT_THAT(comms->SendBytes(buffer), IsTrue());
  };
  auto b = [](Comms* comms) {
    const std::vector<uint8_t> request = {0, 1, 2, 3, 7};
    ASSERT_THAT(comms->SendBytes(request), IsTrue());

    std::vector<uint8_t> response;
    ASSERT_THAT(comms->RecvBytes(&response), IsTrue());
    EXPECT_THAT(request, Eq(response));
  };
  HandleCommunication(a, b);
}

TEST(CommsTest, TestExchangeTLV) {
  auto a = [](Comms* comms) {
    uint32_t r_tag;
    std::vector<uint8_t> r_val;
    ASSERT_THAT(
        comms->ExchangeTLV(
            0x1, absl::MakeSpan(reinterpret_cast<const uint8_t*>("hello"), 5),
            &r_tag, &r_val),
        IsTrue());
    EXPECT_THAT(r_tag, Eq(0x2));
    EXPECT_THAT(
        std::string(reinterpret_cast<char*>(r_val.data()), r_val.size()),
        Eq("world"));
  };
  auto b = [](Comms* comms) {
    uint32_t tag;
    std::vector<uint8_t> val;
    ASSERT_THAT(comms->RecvTLV(&tag, &val), IsTrue());
    EXPECT_THAT(tag, Eq(0x1));
    EXPECT_THAT(std::string(reinterpret_cast<char*>(val.data()), val.size()),
                Eq("hello"));
    ASSERT_THAT(comms->SendTLV(0x2, 5, "world"), IsTrue());
  };
  HandleCommunication(a, b);
}

TEST(CommsTest, TestBigExchangeTLV) {
  auto a = [](Comms* comms) {
    uint32_t r_tag;
    std::vector<uint8_t> r_val;
    std::string data(256 << 10, 'x');
    ASSERT_THAT(
        comms->ExchangeTLV(
            0x1,
            absl::MakeSpan(reinterpret_cast<const uint8_t*>(data.data()),
                           data.size()),
            &r_tag, &r_val),
        IsTrue());
    EXPECT_THAT(r_tag, Eq(0x2));
    EXPECT_THAT(
        std::string(reinterpret_cast<char*>(r_val.data()), r_val.size()),
        Eq("world"));
  };
  auto b = [](Comms* comms) {
    uint32_t tag;
    std::vector<uint8_t> val;
    ASSERT_THAT(comms->RecvTLV(&tag, &val), IsTrue());
    EXPECT_THAT(tag, Eq(0x1));
    EXPECT_THAT(std::string(reinterpret_cast<char*>(val.data()), val.size()),
                Eq(std::string(256 << 10, 'x')));
    ASSERT_THAT(comms->SendTLV(0x2, 5, "world"), IsTrue());
  };
  HandleCommunication(a, b);
}

TEST(CommsTest, SendRecvFailsAfterTerminate) {
  auto a = [](Comms* comms) {
    comms->Terminate();
    ASSERT_THAT(comms->IsTerminated(), IsTrue());
    EXPECT_THAT(comms->SendInt8(0), IsFalse());
    EXPECT_THAT(comms->SendFD(STDERR_FILENO), IsFalse());
    int8_t tmp;
    EXPECT_THAT(comms->RecvInt8(&tmp), IsFalse());
    std::string s;
    EXPECT_THAT(comms->RecvString(&s), IsFalse());
    std::vector<uint8_t> b;
    EXPECT_THAT(comms->RecvBytes(&b), IsFalse());
    int fd;
    EXPECT_THAT(comms->RecvFD(&fd), IsFalse());
    CommsTestMsg msg;
    EXPECT_THAT(comms->RecvProtoBufWithStatus(&msg),
                StatusIs(absl::StatusCode::kInternal, "RecvTLV failed"));
  };
  auto b = [](Comms* comms) {};
  HandleCommunication(a, b);
}

TEST(CommsTest, RecvIntFailsOnTagMismatch) {
  auto a = [](Comms* comms) {
    int8_t tmp;
    EXPECT_THAT(comms->RecvInt8(&tmp), IsFalse());
  };
  auto b = [](Comms* comms) { ASSERT_THAT(comms->SendUint8(0), IsTrue()); };
  HandleCommunication(a, b);
}

TEST(CommsTest, RecvStringBytesFailsOnTagMismatch) {
  auto a = [](Comms* comms) {
    std::string s;
    EXPECT_THAT(comms->RecvString(&s), IsFalse());
    EXPECT_THAT(s, IsEmpty());
    ASSERT_THAT(comms->SendString("hello"), IsTrue());
  };
  auto b = [](Comms* comms) {
    ASSERT_THAT(comms->SendBytes({1, 0}), IsTrue());
    std::vector<uint8_t> b;
    EXPECT_THAT(comms->RecvBytes(&b), IsFalse());
    EXPECT_THAT(b, IsEmpty());
  };
  HandleCommunication(a, b);
}

TEST(CommsTest, RecvFDFailsOnTagMismatch) {
  auto a = [](Comms* comms) {
    int fd;
    EXPECT_THAT(comms->RecvFD(&fd), IsFalse());
  };
  auto b = [](Comms* comms) { ASSERT_THAT(comms->SendCreds(), IsTrue()); };
  HandleCommunication(a, b, /*passcred=*/true);
}

TEST(CommsTest, RecvFDClosesExtraFDs) {
  auto a = [](Comms* comms) {
    int fd;
    SAPI_ASSERT_OK_AND_ASSIGN(auto old_fds, sanitizer::GetListOfFDs());
    EXPECT_THAT(comms->RecvFD(&fd), IsTrue());
    SAPI_ASSERT_OK_AND_ASSIGN(auto new_fds, sanitizer::GetListOfFDs());
    absl::flat_hash_set<int> expected_fds = old_fds;
    expected_fds.insert(fd);
    EXPECT_THAT(new_fds, Eq(expected_fds));
  };
  auto b = [](Comms* comms) {
    // Fake the SendFD with extra fds.
    int fd = comms->GetConnectionFD();
    struct ABSL_ATTRIBUTE_PACKED TestInternalTLV {
      uint32_t tag;
      size_t len;
    } tlv = {Comms::kTagFd, 0};
    iovec iov[1];
    iov[0].iov_base = &tlv;
    iov[0].iov_len = sizeof(tlv);
    char fd_msg[CMSG_SPACE(sizeof(int) * 2)] = {0};
    cmsghdr* cmsg = reinterpret_cast<cmsghdr*>(fd_msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int) * 2);
    int* fds = reinterpret_cast<int*>(CMSG_DATA(cmsg));
    fds[0] = STDERR_FILENO;
    fds[1] = STDERR_FILENO;
    msghdr msg = {
        .msg_iov = iov,
        .msg_iovlen = 1,
        .msg_control = fd_msg,
        .msg_controllen = sizeof(fd_msg),
    };
    ASSERT_EQ(sendmsg(fd, &msg, 0), sizeof(tlv));
  };
  HandleCommunication(a, b, /*passcred=*/true);
}

TEST(CommsTest, RecvFDClosesExtraFDsMultipleHeaders) {
  auto a = [](Comms* comms) {
    int fd;
    SAPI_ASSERT_OK_AND_ASSIGN(auto old_fds, sanitizer::GetListOfFDs());
    EXPECT_THAT(comms->RecvFD(&fd), IsTrue());
    SAPI_ASSERT_OK_AND_ASSIGN(auto new_fds, sanitizer::GetListOfFDs());
    absl::flat_hash_set<int> expected_fds = old_fds;
    expected_fds.insert(fd);
    EXPECT_THAT(new_fds, Eq(expected_fds));
  };
  auto b = [](Comms* comms) {
    // Fake the SendFD with extra fds.
    int fd = comms->GetConnectionFD();
    struct ABSL_ATTRIBUTE_PACKED TestInternalTLV {
      uint32_t tag;
      size_t len;
    } tlv = {Comms::kTagFd, 0};
    iovec iov[1];
    iov[0].iov_base = &tlv;
    iov[0].iov_len = sizeof(tlv);
    char fd_msg[2 * CMSG_SPACE(sizeof(int))] = {0};
    msghdr msg = {
        .msg_iov = iov,
        .msg_iovlen = 1,
        .msg_control = fd_msg,
        .msg_controllen = sizeof(fd_msg),
    };
    cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    int* fds = reinterpret_cast<int*>(CMSG_DATA(cmsg));
    fds[0] = STDERR_FILENO;
    cmsg = CMSG_NXTHDR(&msg, cmsg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    fds = reinterpret_cast<int*>(CMSG_DATA(cmsg));
    fds[0] = STDERR_FILENO;
    ASSERT_EQ(sendmsg(fd, &msg, 0), sizeof(tlv));
  };
  HandleCommunication(a, b, /*passcred=*/true);
}

TEST(CommsTest, RecvFDClosesFDsOnWrongTag) {
  auto a = [](Comms* comms) {
    int fd;
    SAPI_ASSERT_OK_AND_ASSIGN(auto old_fds, sanitizer::GetListOfFDs());
    EXPECT_THAT(comms->RecvFD(&fd), IsFalse());
    SAPI_ASSERT_OK_AND_ASSIGN(auto new_fds, sanitizer::GetListOfFDs());
    EXPECT_THAT(new_fds, Eq(old_fds));
  };
  auto b = [](Comms* comms) {
    // Fake the SendFD with extra fds.
    int fd = comms->GetConnectionFD();
    struct ABSL_ATTRIBUTE_PACKED TestInternalTLV {
      uint32_t tag;
      size_t len;
    } tlv = {Comms::kTagBytes, 0};
    iovec iov[1];
    iov[0].iov_base = &tlv;
    iov[0].iov_len = sizeof(tlv);
    char fd_msg[CMSG_SPACE(sizeof(int))] = {0};
    cmsghdr* cmsg = reinterpret_cast<cmsghdr*>(fd_msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    int* fds = reinterpret_cast<int*>(CMSG_DATA(cmsg));
    fds[0] = STDERR_FILENO;
    msghdr msg = {
        .msg_iov = iov,
        .msg_iovlen = 1,
        .msg_control = fd_msg,
        .msg_controllen = sizeof(fd_msg),
    };
    ASSERT_EQ(sendmsg(fd, &msg, 0), sizeof(tlv));
  };
  HandleCommunication(a, b, /*passcred=*/true);
}

TEST(CommsTest, RecvFDClosesFDsOnTruncation) {
  auto a = [](Comms* comms) {
    int fd;
    SAPI_ASSERT_OK_AND_ASSIGN(auto old_fds, sanitizer::GetListOfFDs());
    EXPECT_THAT(comms->RecvFD(&fd), IsFalse());
    SAPI_ASSERT_OK_AND_ASSIGN(auto new_fds, sanitizer::GetListOfFDs());
    EXPECT_THAT(new_fds, Eq(old_fds));
  };
  auto b = [](Comms* comms) {
    // Fake the SendFD with extra fds.
    int fd = comms->GetConnectionFD();
    struct ABSL_ATTRIBUTE_PACKED TestInternalTLV {
      uint32_t tag;
      size_t len;
    } tlv = {Comms::kTagBytes, 0};
    iovec iov[1];
    iov[0].iov_base = &tlv;
    iov[0].iov_len = sizeof(tlv) - 1;
    char fd_msg[CMSG_SPACE(sizeof(int))] = {0};
    cmsghdr* cmsg = reinterpret_cast<cmsghdr*>(fd_msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    int* fds = reinterpret_cast<int*>(CMSG_DATA(cmsg));
    fds[0] = STDERR_FILENO;
    msghdr msg = {
        .msg_iov = iov,
        .msg_iovlen = 1,
        .msg_control = fd_msg,
        .msg_controllen = sizeof(fd_msg),
    };
    ASSERT_EQ(sendmsg(fd, &msg, 0), sizeof(tlv) - 1);
  };
  HandleCommunication(a, b, /*passcred=*/true);
}

TEST(CommsTest, RecvCredsFailsOnTagMismatch) {
  auto a = [](Comms* comms) {
    EXPECT_THAT(comms->RecvCreds(nullptr, nullptr, nullptr), IsFalse());
  };
  auto b = [](Comms* comms) {
    ASSERT_THAT(comms->SendFD(STDERR_FILENO), IsTrue());
  };
  HandleCommunication(a, b, /*passcred=*/true);
}

TEST(CommsTest, RecvProtoBufFailsOnTagMismatch) {
  auto a = [](Comms* comms) {
    CommsTestMsg msg;
    EXPECT_THAT(comms->RecvProtoBufWithStatus(&msg),
                StatusIs(absl::StatusCode::kInternal,
                         "expected tag: 0x80000102, got: 0x2147483904"));
  };
  auto b = [](Comms* comms) {
    ASSERT_THAT(comms->SendString("hello"), IsTrue());
  };
  HandleCommunication(a, b);
}

TEST(CommsTest, RecvProtoBufBoundedRejectsOversized) {
  const std::string data(160 * 1024, 'B');
  auto a = [&data](Comms* comms) {
    CommsTestMsg msg;
    ASSERT_THAT(
        comms->RecvProtoBufWithStatus(&msg, /*max_msg_size=*/256 * 1024),
        IsOk());
    ASSERT_THAT(msg.value_size(), Eq(1));
    EXPECT_THAT(msg.value(0), Eq(data));

    EXPECT_THAT(comms->RecvProtoBufWithStatus(&msg, /*max_msg_size=*/64),
                StatusIs(absl::StatusCode::kResourceExhausted));
    EXPECT_THAT(comms->IsTerminated(), IsTrue());
  };
  auto b = [&data](Comms* comms) {
    CommsTestMsg msg;
    msg.add_value(data);
    ASSERT_THAT(comms->SendProtoBuf(msg), IsTrue());
    // Second send may fail early with EPIPE once receiver rejects the header.
    (void)comms->SendProtoBuf(msg);
  };
  HandleCommunication(a, b);
}

TEST(Comms, UpgradeToSharedMemory) {
  static constexpr size_t kSharedMemorySize = 1024 * 1024 * 16;
  auto a = [](Comms* comms) {
    ASSERT_THAT(comms->SendSharedMemUpgradeRequest(kSharedMemorySize), IsOk());
    int32_t value;
    ASSERT_THAT(comms->RecvInt32(&value), IsTrue());
    EXPECT_THAT(value, Eq(0xDEADBEEF));
    ASSERT_THAT(comms->SendInt32(0xC0FEBABE), IsTrue());
  };
  auto b = [](Comms* comms) {
    ASSERT_THAT(comms->RecvSharedMemUpgrade(), IsOk());
    ASSERT_THAT(comms->SendInt32(0xDEADBEEF), IsTrue());
    int32_t value;
    ASSERT_THAT(comms->RecvInt32(&value), IsTrue());
    EXPECT_THAT(value, Eq(0xC0FEBABE));
  };
  HandleCommunication(a, b);
}

TEST(Comms, NoUpgradeToSharedMemory) {
  auto a = [](Comms* comms) {
    ASSERT_THAT(comms->SendSharedMemUpgradeRequest(std::nullopt), IsOk());
  };
  auto b = [](Comms* comms) {
    ASSERT_THAT(comms->RecvSharedMemUpgrade(), IsOk());
  };
  HandleCommunication(a, b);
}

TEST(Comms, BrokenNoUpgradeToSharedMemory) {
  absl::Notification notification;
  auto a = [&notification](Comms* comms) {
    notification.WaitForNotification();
    EXPECT_THAT(comms->SendSharedMemUpgradeRequest(std::nullopt), Not(IsOk()));
  };
  auto b = [&notification](Comms* comms) {
    comms->Terminate();
    notification.Notify();
  };
  HandleCommunication(a, b);
}

TEST(Comms, BrokenSenderNoUpgradeToSharedMemory) {
  absl::Notification notification;
  auto a = [&notification](Comms* comms) {
    notification.WaitForNotification();
    EXPECT_THAT(comms->RecvSharedMemUpgrade(), Not(IsOk()));
  };
  auto b = [&notification](Comms* comms) {
    comms->Terminate();
    notification.Notify();
  };
  HandleCommunication(a, b);
}

TEST(Comms, DuplicateUpgradeToSharedMemory) {
  static constexpr size_t kSharedMemorySize = 1024 * 1024 * 16;
  auto a = [](Comms* comms) {
    ASSERT_THAT(comms->SendSharedMemUpgradeRequest(kSharedMemorySize), IsOk());
    ASSERT_THAT(comms->SendSharedMemUpgradeRequest(kSharedMemorySize),
                Not(IsOk()));
    ASSERT_THAT(comms->SendInt32(0xC0FEBABE), IsTrue());
  };
  auto b = [](Comms* comms) {
    ASSERT_THAT(comms->RecvSharedMemUpgrade(), IsOk());
    ASSERT_THAT(comms->RecvSharedMemUpgrade(), Not(IsOk()));
    int32_t value;
    ASSERT_THAT(comms->RecvInt32(&value), IsTrue());
    EXPECT_THAT(value, Eq(0xC0FEBABE));
  };
  HandleCommunication(a, b);
}

TEST(Comms, BrokenUpgradeToSharedMemory) {
  static constexpr size_t kSharedMemorySize = 1024 * 1024 * 16;
  absl::Notification notification;
  auto a = [&notification](Comms* comms) {
    notification.WaitForNotification();
    EXPECT_THAT(comms->SendSharedMemUpgradeRequest(kSharedMemorySize),
                Not(IsOk()));
  };
  auto b = [&notification](Comms* comms) {
    comms->Terminate();
    notification.Notify();
  };
  HandleCommunication(a, b);
}

TEST(Comms, UnmatchedUpgradeToSharedMemory) {
  auto a = [](Comms* comms) { EXPECT_THAT(comms->SendBool(false), IsTrue()); };
  auto b = [](Comms* comms) {
    EXPECT_THAT(comms->RecvSharedMemUpgrade(), Not(IsOk()));
  };
  HandleCommunication(a, b);
}

TEST(Comms, SharedMemoryExchangeTLV) {
  static constexpr size_t kSharedMemorySize = 1024 * 1024 * 16;
  auto a = [](Comms* comms) {
    ASSERT_THAT(comms->SendSharedMemUpgradeRequest(kSharedMemorySize), IsOk());
    int32_t send_value = 0xDEADBEEF;
    uint32_t recv_tag;
    std::vector<uint8_t> recv_buf;
    ASSERT_THAT(
        comms->ExchangeTLV(
            Comms::kTagInt32,
            absl::MakeSpan(reinterpret_cast<const uint8_t*>(&send_value),
                           sizeof(send_value)),
            &recv_tag, &recv_buf),
        IsTrue());
    ASSERT_THAT(recv_tag, Eq(Comms::kTagInt32));
    int32_t recv_value;
    ASSERT_THAT(recv_buf.size(), Eq(sizeof(recv_value)));
    memcpy(&recv_value, recv_buf.data(), sizeof(recv_value));
    EXPECT_THAT(recv_value, Eq(0xC0FEBABE));
  };
  auto b = [](Comms* comms) {
    ASSERT_THAT(comms->RecvSharedMemUpgrade(), IsOk());
    int32_t send_value = 0xC0FEBABE;
    uint32_t recv_tag;
    std::vector<uint8_t> recv_buf;
    ASSERT_THAT(
        comms->ExchangeTLV(
            Comms::kTagInt32,
            absl::MakeSpan(reinterpret_cast<const uint8_t*>(&send_value),
                           sizeof(send_value)),
            &recv_tag, &recv_buf),
        IsTrue());
    ASSERT_THAT(recv_tag, Eq(Comms::kTagInt32));
    int32_t recv_value;
    ASSERT_THAT(recv_buf.size(), Eq(sizeof(recv_value)));
    memcpy(&recv_value, recv_buf.data(), sizeof(recv_value));
    EXPECT_THAT(recv_value, Eq(0xDEADBEEF));
  };
  HandleCommunication(a, b);
}

TEST(Comms, SharedMemoryDrainsBufferedMessagesAfterPeerDisconnect) {
  static constexpr size_t kSharedMemorySize = 1024 * 1024;
  int sv[2];
  ASSERT_NE(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), -1);

  Comms server(sv[0]);
  sapi::Thread peer([fd = sv[1]]() {
    Comms client(fd);
    ASSERT_THAT(client.RecvSharedMemUpgrade(), IsOk());
    ASSERT_THAT(client.SendUint64(0x1122334455667788ULL), IsTrue());
    ASSERT_THAT(client.SendUint64(0x99AABBCCDDEEFF00ULL), IsTrue());
    // Destroying `client` terminates the transport and closes `sv[1]`,
    // delivering `POLLHUP` to the server's `SocketObserver` before the server
    // reads the buffered messages.
  });
  ASSERT_THAT(server.SendSharedMemUpgradeRequest(kSharedMemorySize), IsOk());
  peer.Join();
  // Let `SocketObserver` observe `POLLHUP` on `sv[0]`.
  absl::SleepFor(absl::Milliseconds(20));

  uint64_t v1 = 0;
  uint64_t v2 = 0;
  EXPECT_THAT(server.RecvUint64(&v1), IsTrue());
  EXPECT_THAT(v1, Eq(0x1122334455667788ULL));
  EXPECT_THAT(server.RecvUint64(&v2), IsTrue());
  EXPECT_THAT(v2, Eq(0x99AABBCCDDEEFF00ULL));

  uint64_t v3 = 0;
  EXPECT_THAT(server.RecvUint64(&v3), IsFalse());
  EXPECT_THAT(server.IsTerminated(), IsTrue());
}

TEST(CommsTest, SendWithBrokenPipeFails) {
  absl::Notification notification;
  auto a = [&notification](Comms* comms) {
    comms->Terminate();
    notification.Notify();
  };
  auto b = [&notification](Comms* comms) {
    notification.WaitForNotification();
    ASSERT_THAT(comms->SendInt8(-7), IsFalse());
  };
  HandleCommunication(a, b);
}

TEST(CommsTest, SendFailsWithReadOnlyFd) {
  SAPI_ASSERT_OK_AND_ASSIGN(auto temp_file,
                            sapi::CreateNamedTempFile(sapi::GetTestTempPath()));
  sapi::file_util::fileops::FDCloser fd(
      open(temp_file.first.c_str(), O_RDONLY));
  ASSERT_NE(fd.get(), -1);
  Comms comms(fd.Release());
  ASSERT_THAT(comms.SendBool(true), IsFalse());
}

TEST(CommsTest, GetPeerCredsFailsOnNonSocket) {
  SAPI_ASSERT_OK_AND_ASSIGN(auto temp_file,
                            sapi::CreateNamedTempFile(sapi::GetTestTempPath()));
  sapi::file_util::fileops::FDCloser fd(
      open(temp_file.first.c_str(), O_RDONLY));
  ASSERT_NE(fd.get(), -1);
  Comms comms(fd.Release());
  pid_t pid;
  uid_t uid;
  gid_t gid;
  ASSERT_THAT(comms.GetPeerCreds(&pid, &uid, &gid), IsFalse());
}

TEST(CommsTest, RecvFdFailsOnNonSocket) {
  SAPI_ASSERT_OK_AND_ASSIGN(auto temp_file,
                            sapi::CreateNamedTempFile(sapi::GetTestTempPath()));
  sapi::file_util::fileops::FDCloser fd(
      open(temp_file.first.c_str(), O_RDONLY));
  ASSERT_NE(fd.get(), -1);
  Comms comms(fd.Release());
  int recv_fd;
  ASSERT_THAT(comms.RecvFD(&recv_fd), IsFalse());
}

TEST(CommsTest, SendFdFailsOnNonSocket) {
  SAPI_ASSERT_OK_AND_ASSIGN(auto temp_file,
                            sapi::CreateNamedTempFile(sapi::GetTestTempPath()));
  sapi::file_util::fileops::FDCloser fd(
      open(temp_file.first.c_str(), O_RDONLY));
  ASSERT_NE(fd.get(), -1);
  Comms comms(fd.Release());
  ASSERT_THAT(comms.SendFD(STDERR_FILENO), IsFalse());
}

TEST(CommsTest, NonCanonicalBoolFixed) {
  auto a = [](Comms* comms) {
    ASSERT_THAT(comms->SendTLV(Comms::kTagBool, 1, "\xba"), IsTrue());
  };
  auto b = [](Comms* comms) {
    bool b;
    ASSERT_THAT(comms->RecvBool(&b), IsTrue());
    EXPECT_THAT(b, Eq(true));
    uint8_t b_int;
    std::memcpy(&b_int, &b, sizeof(b));
    EXPECT_THAT(b_int, Eq(1));
  };
  HandleCommunication(a, b);
}

// Benchmarks RecvProtoBuf across a range of payload sizes. A sender thread
// continuously transmits the proto so the loop measures RecvTLV + parsing.
//
// NOTE: this is a coupled producer/consumer benchmark. At small/medium payload
// sizes, a faster receiver can cause wall-time regressions when it starts
// blocking on the sender. Prefer instruction/cycle/allocation counts as
// reliable signals.
void BM_RecvProtoBuf(benchmark::State& state) {
  const int payload_size = state.range(0);

  int sv[2];
  CHECK_NE(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), -1);

  // `payload` uses `[ctype = CORD]` to exercise the Cord-based parse path.
  CommsTestMsg msg;
  msg.set_payload(std::string(payload_size, 'x'));

  std::atomic<bool> stop(false);
  sapi::Thread sender([&]() {
    Comms sender_comms(sv[1]);
    while (!stop.load(std::memory_order_relaxed)) {
      if (!sender_comms.SendProtoBuf(msg)) {
        break;
      }
    }
  });

  Comms receiver(sv[0]);
  CommsTestMsg recv_msg;
  for (auto s : state) {
    CHECK(receiver.RecvProtoBuf(&recv_msg));
    benchmark::DoNotOptimize(recv_msg);
  }

  // Signal the sender to stop and drain any in-flight message so it can exit.
  stop.store(true, std::memory_order_relaxed);
  receiver.Terminate();
  sender.Join();

  state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) *
                          payload_size);
  state.SetItemsProcessed(state.iterations());
}
// UseRealTime() is required because the sender runs in a background thread in
// the same process; process CPU time sums both sender and receiver threads and
// excludes socket blocking/wait time.
BENCHMARK(BM_RecvProtoBuf)
    ->RangeMultiplier(8)
    ->Range(1 << 6, 128 << 20)
    ->Arg(1024)
    ->Arg(2048)
    ->Arg(3072)
    ->UseRealTime();

// Benchmarks SendProtoBuf across a range of payload sizes. The proto is sent to
// /dev/null with no reader, so cpu time tracks wall time and peak memory
// reflects only the send path.
void BM_SendProtoBuf(benchmark::State& state) {
  const int payload_size = state.range(0);

  const int fd = open("/dev/null", O_WRONLY);
  CHECK_NE(fd, -1);
  Comms comms(fd);

  // `payload` uses `[ctype = CORD]` to exercise the Cord-based serialize path.
  CommsTestMsg msg;
  msg.set_payload(std::string(payload_size, 'x'));

  for (auto s : state) {
    CHECK(comms.SendProtoBuf(msg));
  }

  state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) *
                          payload_size);
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_SendProtoBuf)
    ->RangeMultiplier(8)
    ->Range(1 << 6, 128 << 20)
    ->Arg(1024)
    ->Arg(2048)
    ->Arg(3072);

TEST(ListeningCommsTest, AbstractSocket) {
  static constexpr absl::string_view kSocketName = "s2_test_comms";
  SAPI_ASSERT_OK_AND_ASSIGN(
      ListeningComms listening_comms,
      ListeningComms::Create(kSocketName, /*abstract_uds=*/true));
  sapi::Thread remote([]() {
    SAPI_ASSERT_OK_AND_ASSIGN(
        Comms comms,
        Comms::Connect(std::string(kSocketName), /*abstract_uds=*/true));
    comms.SendBool(true);
  });
  SAPI_ASSERT_OK_AND_ASSIGN(Comms comms, listening_comms.Accept());
  bool b;
  ASSERT_THAT(comms.RecvBool(&b), IsTrue());
  EXPECT_THAT(b, Eq(true));
  remote.Join();
}

TEST(ListeningCommsTest, OverlongSocketPathIsTruncated) {
  std::string socket_name =
      absl::StrCat("s2_test_comms_", std::string(200, 'A'));
  std::string truncated_socket_name =
      socket_name.substr(0, sizeof(sockaddr_un));
  SAPI_ASSERT_OK_AND_ASSIGN(
      ListeningComms listening_comms,
      ListeningComms::Create(socket_name, /*abstract_uds=*/true));
  sapi::Thread remote([&truncated_socket_name]() {
    SAPI_ASSERT_OK_AND_ASSIGN(
        Comms comms,
        Comms::Connect(truncated_socket_name, /*abstract_uds=*/true));
    comms.SendBool(true);
  });
  SAPI_ASSERT_OK_AND_ASSIGN(Comms comms, listening_comms.Accept());
  bool b;
  ASSERT_THAT(comms.RecvBool(&b), IsTrue());
  EXPECT_THAT(b, Eq(true));
  remote.Join();
}

TEST(ListeningCommsTest, NamedSocket) {
  static constexpr absl::string_view kSocketName = "s2_test_comms";
  SAPI_ASSERT_OK_AND_ASSIGN(std::string temp_dir,
                            sapi::CreateTempDir(sapi::file::JoinPath(
                                sapi::GetTestTempPath(), "comms_test")));
  std::string socket_path = sapi::file::JoinPath(temp_dir, kSocketName);
  SAPI_ASSERT_OK_AND_ASSIGN(
      ListeningComms listening_comms,
      ListeningComms::Create(socket_path, /*abstract_uds=*/false));
  EXPECT_THAT(access(socket_path.c_str(), F_OK), Eq(0));
  sapi::Thread remote([&socket_path]() {
    SAPI_ASSERT_OK_AND_ASSIGN(
        Comms comms, Comms::Connect(socket_path, /*abstract_uds=*/false));
    comms.SendBool(true);
  });
  SAPI_ASSERT_OK_AND_ASSIGN(Comms comms, listening_comms.Accept());
  bool b;
  ASSERT_THAT(comms.RecvBool(&b), IsTrue());
  EXPECT_THAT(b, Eq(true));
  remote.Join();
}

TEST(ListeningCommsTest, WrongSocketPath) {
  EXPECT_THAT(ListeningComms::Create("/", /*abstract_uds=*/false), Not(IsOk()));
}

TEST(ListeningCommsTest, ConnectionFailure) {
  EXPECT_THAT(Comms::Connect("/non_existent_socket", /*abstract_uds=*/false),
              StatusIs(absl::StatusCode::kNotFound));
}

}  // namespace
}  // namespace sandbox2
