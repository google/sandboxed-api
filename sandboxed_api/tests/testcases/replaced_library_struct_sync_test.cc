#include "sandboxed_api/tests/testcases/replaced_library_struct_sync.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "gtest/gtest.h"

namespace {

TEST(StructSyncTest, MungeMixedStruct) {
  MixedStruct mixed;
  InitMixedStruct(&mixed);

  EXPECT_EQ(MungeMixedStruct(&mixed), 123 + 0x12345678);

  EXPECT_EQ(MungeMixedStruct(&mixed), 123 + (2 * 0x12345678));
}

TEST(StructSyncTest, RepeatStream) {
  InOutStream stream;
  memset(&stream, 0, sizeof(stream));
  uint8_t input[3] = {'A', 'B', 'C'};
  stream.input = input;
  stream.in_size = 3;
  uint8_t output[6];
  stream.output = output;
  stream.out_size = 6;
  stream.trunc_error_msg = "truncated output!";
  stream.did_truncate_out = false;
  Count count = {0};
  stream.count = &count;
  stream.prev_count = nullptr;

  EXPECT_EQ(RepeatStream(&stream), 0);

  EXPECT_EQ(stream.in_size, 3);
  EXPECT_EQ(stream.out_size, 6);
  EXPECT_EQ(output[0], 'A');
  EXPECT_EQ(output[1], 'A');
  EXPECT_EQ(output[2], 'B');
  EXPECT_EQ(output[3], 'B');
  EXPECT_EQ(output[4], 'C');
  EXPECT_EQ(output[5], 'C');
  EXPECT_FALSE(stream.did_truncate_out);
  EXPECT_EQ(stream.count->count, 1);

  // Test truncation
  uint8_t output2[5];
  stream.output = output2;
  stream.out_size = 5;
  stream.did_truncate_out = false;

  EXPECT_EQ(RepeatStream(&stream), 0);

  EXPECT_EQ(stream.in_size, 3);
  EXPECT_EQ(stream.out_size, 5);
  EXPECT_EQ(output2[0], 'A');
  EXPECT_EQ(output2[1], 'A');
  EXPECT_EQ(output2[2], 'B');
  EXPECT_EQ(output2[3], 'B');
  EXPECT_EQ(output2[4], 'C');
  EXPECT_TRUE(stream.did_truncate_out);
  EXPECT_EQ(stream.count->count, 2);

  const char* saved_trunc_msg = stream.trunc_error_msg;
  ClearStream(&stream);
  EXPECT_EQ(stream.prev_count, nullptr);
  EXPECT_FALSE(stream.did_truncate_out);
  EXPECT_EQ(stream.input, input);
  EXPECT_EQ(stream.output, output2);
  EXPECT_EQ(stream.trunc_error_msg, saved_trunc_msg);
  EXPECT_EQ(stream.count, &count);
}

TEST(StructSyncTest, ShallowOutStructSyncZerosUnsyncedHostPointers) {
  uint8_t dummy_in = 1;
  uint8_t dummy_out = 2;
  Count dummy_count = {7};
  InOutStream stream;
  stream.input = &dummy_in;
  stream.in_size = 99;
  stream.output = &dummy_out;
  stream.out_size = 99;
  stream.trunc_error_msg = "stale";
  stream.did_truncate_out = true;
  stream.count = &dummy_count;
  stream.prev_count = nullptr;

  InitShallowStreamDefaults(&stream);
  EXPECT_EQ(stream.in_size, 0);
  EXPECT_EQ(stream.out_size, 64);
  EXPECT_FALSE(stream.did_truncate_out);
  EXPECT_EQ(stream.input, nullptr);
  EXPECT_EQ(stream.output, nullptr);
  EXPECT_EQ(stream.trunc_error_msg, nullptr);
  EXPECT_EQ(stream.count, nullptr);
  EXPECT_EQ(stream.prev_count, nullptr);
}

TEST(StructSyncTest, CreateImage) {
  const size_t width = 3;
  const size_t height = 3;
  const size_t len = width * height;
  unsigned char data[9] = {// dark
                           2, 1, 0,
                           // medium
                           127, 126, 125,
                           // light
                           255, 254, 253};
  Span span = {data, len};
  Image* image = CreateImage(&span, width, height);
  EXPECT_NE(image, nullptr);

  for (size_t row = 0; row < height; ++row) {
    const unsigned char* row_data = GetRow(image, row);
    for (size_t col = 0; col < width; ++col) {
      EXPECT_EQ(row_data[col], data[row * width + col]);
    }
  }

  DeleteImage(image);
}

TEST(StructSyncTest, NullSyncAccessPath) {
  EXPECT_EQ(RepeatStream(nullptr), -1);

  EXPECT_EQ(CreateImage(nullptr, 3, 3), nullptr);

  Span span = {nullptr, 0};
  EXPECT_EQ(CreateImage(&span, 3, 3), nullptr);
}

// The sandboxee installs a function pointer into a struct field, the host can
// call it directly through the bound host thunk, and the host can hand the
// struct back across the boundary or replace the field with a host function.
TEST(StructSyncTest, CallbackFieldRoundTripsThroughHost) {
  CallbackHolder holder;
  memset(&holder, 0, sizeof(holder));

  InitCallbackHolder(&holder, 3);

  ASSERT_NE(holder.transform, nullptr);
  EXPECT_EQ(holder.scale, 3);

  // The host can call the sandboxee-populated callback directly.
  EXPECT_EQ(holder.transform(5), 10);

  // (5 * 2) * 3
  EXPECT_EQ(ApplyCallbackHolder(&holder, 5), 30);

  // Still valid on a second call: the field survives repeated round trips.
  EXPECT_EQ(ApplyCallbackHolder(&holder, 7), 42);

  // And the host can replace the field with one of its own functions.
  holder.transform = [](int value) { return value + 10; };
  EXPECT_EQ(ApplyCallbackHolder(&holder, 5), 45);
}

// A holder the sandboxee never initialized. The null travels across intact,
// so the sandboxee takes its own null branch.
TEST(StructSyncTest, CallbackFieldNull) {
  CallbackHolder holder;
  memset(&holder, 0, sizeof(holder));

  EXPECT_EQ(ApplyCallbackHolder(&holder, 5), -1);
}

// The caller value of the opaque `handle` of an output struct with a
// caller-allocated buffer does not reach the sandboxee. Thus, a callee that
// returns early gives back a null handle under the sandbox.
TEST(StructSyncTest, OutStructWithCallerBufferZeroesOpaqueField) {
  uint8_t buf[4] = {};
  void* const stale_handle = reinterpret_cast<void*>(0x1234);
  OutReader reader = {.buf = buf, .len = sizeof(buf), .handle = stale_handle};
  const bool sandboxed = FillOutReader(&reader, /*fail=*/1) !=
                         reinterpret_cast<uintptr_t>(&reader);
  EXPECT_EQ(reader.buf, buf);
  EXPECT_EQ(reader.len, sizeof(buf));
  EXPECT_EQ(reader.handle, sandboxed ? nullptr : stale_handle);

  FillOutReader(&reader, /*fail=*/0);
  EXPECT_EQ(reader.buf, buf);
  EXPECT_EQ(buf[0], 1);
  EXPECT_EQ(buf[3], 4);
  EXPECT_NE(reader.handle, nullptr);
  EXPECT_NE(reader.handle, stale_handle);
}

}  // namespace
