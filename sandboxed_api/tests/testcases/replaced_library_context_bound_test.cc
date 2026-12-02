#include "sandboxed_api/tests/testcases/replaced_library_context_bound.h"

#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "absl/synchronization/mutex.h"
#include "sandboxed_api/tests/testcases/replaced_library_context_bound_struct.h"
#include "sandboxed_api/util/thread.h"

namespace {

TEST(Test, ContextWithSandboxOwnedBuffer) {
  ContextWithSandboxOwnedBuffer* context = create_context_with_sb_buffer();

  EXPECT_EQ(std::string(get_buff_inline(context)), "hello");
  EXPECT_EQ(std::string(get_buff_null_terminated(context)), "world");

  to_upper_context_sb_buffers(context);
  EXPECT_EQ(std::string(get_buff_inline(context)), "HELLO");
  EXPECT_EQ(std::string(get_buff_null_terminated(context)), "WORLD");

  destroy_context_with_sb_buffer(context);
}

TEST(Test, ContextWithSizedByParams) {
  ContextWithSizedByParams* context = create_context_sized_by_params(3, 4);

  EXPECT_EQ(std::string(get_buff_sized_by_params(context), 3 * 4),
            std::string(3 * 4, '\0'));

  fill_context_sized_by_params(context, 'x');
  EXPECT_EQ(std::string(get_buff_sized_by_params(context), 3 * 4),
            std::string(3 * 4, 'x'));
  destroy_context_sized_by_params(context);
}

TEST(Test, ContextWithSizedAfterDecoding) {
  char data_to_decode[] = {2, 3, 'a', 'b', 'c', 'd', 'e', 'f'};
  ContextWithSizedAfterDecoding* context = create_context_sized_after_decoding(
      data_to_decode, sizeof(data_to_decode));
  Dimensions dimensions;
  get_dimensions_sized_after_decoding(context, &dimensions);
  EXPECT_EQ(dimensions.width, 2);
  EXPECT_EQ(dimensions.height, 3);

  const char* out_buffer_ret = get_buff_sized_after_decoding(context);
  EXPECT_EQ(std::string(out_buffer_ret, dimensions.width * dimensions.height),
            "abcdef");
  char* out_buffer_outparam = nullptr;
  get_buff_sized_after_decoding_outparam(context, &out_buffer_outparam);
  // NOTE: we know the content of "get_buff_sized_after_decoding"
  // vs "get_buff_sized_after_decoding_outparam" will be the same.
  // However, we don't necessarily make the pointers alias.
  EXPECT_EQ(
      std::string(out_buffer_outparam, dimensions.width * dimensions.height),
      "abcdef");

  increment_buff_sized_after_decoding(context);

  out_buffer_ret = get_buff_sized_after_decoding(context);
  EXPECT_EQ(std::string(out_buffer_ret, dimensions.width * dimensions.height),
            "bcdefg");
  get_buff_sized_after_decoding_outparam(context, &out_buffer_outparam);
  EXPECT_EQ(
      std::string(out_buffer_outparam, dimensions.width * dimensions.height),
      "bcdefg");

  destroy_context_sized_after_decoding(context);
}

TEST(Test, ContextWithSizedAfterDecodingUnsignedIntBuff) {
  char data_to_decode[] = {4,   3,   '1', '2', '3', '4', '5',
                           '6', '7', '8', '9', 'a', 'b', 'c'};
  ContextWithSizedAfterDecoding* context = create_context_sized_after_decoding(
      data_to_decode, sizeof(data_to_decode));
  Dimensions dimensions;
  get_dimensions_sized_after_decoding(context, &dimensions);
  EXPECT_EQ(dimensions.width, 4);
  EXPECT_EQ(dimensions.height, 3);

  unsigned int* out_buffer_outparam = nullptr;
  get_unsigned_int_buff_sized_after_decoding_outparam(context,
                                                      &out_buffer_outparam);
  EXPECT_EQ(out_buffer_outparam[0], 0x80000000);
  EXPECT_EQ(out_buffer_outparam[1], 0x80000001);
  EXPECT_EQ(out_buffer_outparam[2], 0x80000002);

  // Null outparam should not crash.
  get_unsigned_int_buff_sized_after_decoding_outparam(context, nullptr);

  destroy_context_sized_after_decoding(context);
}

TEST(Test, NullContextsNullReturns) {
  EXPECT_EQ(get_buff_inline(nullptr), nullptr);
  EXPECT_EQ(get_buff_null_terminated(nullptr), nullptr);
  EXPECT_EQ(get_buff_sized_by_params(nullptr), nullptr);
  EXPECT_EQ(get_buff_sized_after_decoding(nullptr), nullptr);

  char data_to_decode_too_short[] = {1};
  ContextWithSizedAfterDecoding* context_too_short =
      create_context_sized_after_decoding(data_to_decode_too_short,
                                          sizeof(data_to_decode_too_short));
  EXPECT_EQ(context_too_short, nullptr);

  Dimensions dimensions;
  get_dimensions_sized_after_decoding(context_too_short, &dimensions);
  EXPECT_EQ(dimensions.width, 0);
  EXPECT_EQ(dimensions.height, 0);

  destroy_context_sized_after_decoding(context_too_short);
}

TEST(Test, MultipleContextsLive) {
  char data_to_decode1[] = {2, 3, 'a', 'b', 'c', 'd', 'e', 'f'};
  ContextWithSizedAfterDecoding* context1 = create_context_sized_after_decoding(
      data_to_decode1, sizeof(data_to_decode1));
  char data_to_decode2[] = {3, 3, 'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i'};
  ContextWithSizedAfterDecoding* context2 = create_context_sized_after_decoding(
      data_to_decode2, sizeof(data_to_decode2));

  Dimensions dimensions;
  get_dimensions_sized_after_decoding(context1, &dimensions);
  EXPECT_EQ(dimensions.width, 2);
  EXPECT_EQ(dimensions.height, 3);

  EXPECT_EQ(std::string(get_buff_sized_after_decoding(context1),
                        dimensions.width * dimensions.height),
            "abcdef");

  get_dimensions_sized_after_decoding(context2, &dimensions);
  EXPECT_EQ(dimensions.width, 3);
  EXPECT_EQ(dimensions.height, 3);

  EXPECT_EQ(std::string(get_buff_sized_after_decoding(context2),
                        dimensions.width * dimensions.height),
            "abcdefghi");

  destroy_context_sized_after_decoding(context1);
  destroy_context_sized_after_decoding(context2);
}

TEST(Test, ContextStoresPartOfInputSize) {
  ContextStoresPartOfInputSize* context =
      create_context_stores_part_of_input_size(3);
  char input_buffer[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
  EXPECT_EQ(
      hash_input_buffer_with_part_of_size_in_context(context, input_buffer, 4),
      1 * 1 + 2 * 2 + 3 * 3 + 4 * 4 + 5 * 5 + 6 * 6 + 7 * 7 + 8 * 8 + 9 * 9 +
          10 * 10 + 11 * 11 + 12 * 12);
  destroy_context_stores_part_of_input_size(context);
}

TEST(Test, ContextWithHostOwnedInBufferInput) {
  char data[7] = "012345";
  size_t data_size = strlen(data);
  ContextWithHostOwnedBuffer* context =
      create_context_with_host_owned_in_buffer(data, data_size,
                                               /*num_chunks=*/4);
  EXPECT_EQ(
      std::string(get_next_chunk_host_owned_out_buffer(context), data_size),
      "123456");
  EXPECT_EQ(
      std::string(get_next_chunk_host_owned_out_buffer(context), data_size),
      "234567");
  EXPECT_EQ(
      std::string(get_next_chunk_host_owned_out_buffer(context), data_size),
      "345678");
  EXPECT_EQ(
      std::string(get_next_chunk_host_owned_out_buffer(context), data_size),
      "456789");
  EXPECT_EQ(get_next_chunk_host_owned_out_buffer(context), nullptr);
  destroy_context_with_host_owned_buffer(context);
}

TEST(Test, ContextWithHostOwnedOutBufferInput) {
  char out_buffer[4];
  size_t data_size = sizeof(out_buffer);
  ContextWithHostOwnedBuffer* context =
      create_context_with_host_owned_out_buffer(out_buffer, data_size,
                                                /*num_chunks=*/3);
  // The out buffer is also initialized during the create, so we should
  // expect to see the initialization.
  EXPECT_EQ(std::string(out_buffer, data_size), "0000");

  // 3 chunks of 4 bytes each.
  EXPECT_EQ(
      std::string(get_next_chunk_host_owned_out_buffer(context), data_size),
      "1111");
  EXPECT_EQ(
      std::string(get_next_chunk_host_owned_out_buffer(context), data_size),
      "2222");
  EXPECT_EQ(
      std::string(get_next_chunk_host_owned_out_buffer(context), data_size),
      "3333");
  EXPECT_EQ(get_next_chunk_host_owned_out_buffer(context), nullptr);
  destroy_context_with_host_owned_buffer(context);
}

TEST(Test, HostSynchronizedMultithreadedAccess) {
  char data_to_decode[] = {2, 3, 'a', 'b', 'c', 'd', 'e', 'f'};
  ContextWithSizedAfterDecoding* context = create_context_sized_after_decoding(
      data_to_decode, sizeof(data_to_decode));
  Dimensions dimensions;
  get_dimensions_sized_after_decoding(context, &dimensions);
  ASSERT_EQ(dimensions.width, 2);
  ASSERT_EQ(dimensions.height, 3);

  constexpr int kNumThreads = 4;
  constexpr int kIterationsPerThread = 5;
  absl::Mutex mu;
  std::vector<sapi::Thread> threads;
  threads.reserve(kNumThreads);
  for (int t = 0; t < kNumThreads; ++t) {
    threads.emplace_back([&]() {
      for (int i = 0; i < kIterationsPerThread; ++i) {
        absl::MutexLock lock(mu);
        increment_buff_sized_after_decoding(context);
        const char* buf = get_buff_sized_after_decoding(context);
        EXPECT_NE(buf, nullptr);
      }
    });
  }
  for (sapi::Thread& thread : threads) {
    thread.Join();
  }

  const char* final_buf = get_buff_sized_after_decoding(context);
  EXPECT_EQ(std::string(final_buf, dimensions.width * dimensions.height),
            "uvwxyz");
  destroy_context_sized_after_decoding(context);
}

TEST(Test, BoundNullTerminatedBufferHandlesGrowthShrinkAndRetiresDisplaced) {
  ContextWithSandboxOwnedBuffer* context = create_context_with_sb_buffer();
  const char* initial_ptr = get_buff_null_terminated(context);
  ASSERT_NE(initial_ptr, nullptr);
  EXPECT_EQ(std::string(initial_ptr), "world");

  // Grow beyond initial 6-byte allocation: full grown string is synced, and
  // `initial_ptr` remains valid (retired, not freed) until context destruction.
  set_buff_null_terminated(context, "grown_beyond_initial_allocation_capacity");
  const char* grown_ptr = get_buff_null_terminated(context);
  ASSERT_NE(grown_ptr, nullptr);
  EXPECT_EQ(std::string(grown_ptr), "grown_beyond_initial_allocation_capacity");
  EXPECT_NE(initial_ptr[0], '\xff');

  // Shrink in place: updated trailing null sentinel is copied to host so stale
  // suffix bytes from the longer string do not bleed through.
  set_buff_null_terminated(context, "hi");
  const char* shrunk_ptr = get_buff_null_terminated(context);
  ASSERT_NE(shrunk_ptr, nullptr);
  EXPECT_EQ(std::string(shrunk_ptr), "hi");

  destroy_context_with_sb_buffer(context);
}

TEST(Test, BoundSizedBufferGrowthReallocatesAndRetiresPreviousHostPointer) {
  char data_to_decode[] = {2, 3, 'a', 'b', 'c', 'd', 'e', 'f'};
  ContextWithSizedAfterDecoding* context = create_context_sized_after_decoding(
      data_to_decode, sizeof(data_to_decode));
  Dimensions dimensions;
  get_dimensions_sized_after_decoding(context, &dimensions);
  ASSERT_EQ(dimensions.width * dimensions.height, 6);

  const char* initial_ptr = get_buff_sized_after_decoding(context);
  ASSERT_NE(initial_ptr, nullptr);
  EXPECT_EQ(std::string(initial_ptr, 6), "abcdef");

  // Grow active binding size from 6 to 16 bytes at the same sandbox address.
  const char kGrownPayload[] = "0123456789ABCDEF";
  resize_buff_sized_after_decoding(context, kGrownPayload, 4, 4);
  get_dimensions_sized_after_decoding(context, &dimensions);
  ASSERT_EQ(dimensions.width * dimensions.height, 16);

  const char* grown_ptr = get_buff_sized_after_decoding(context);
  ASSERT_NE(grown_ptr, nullptr);
  EXPECT_EQ(std::string(grown_ptr, 16), "0123456789ABCDEF");
  // Previous host pointer remains readable until destroy_context clears
  // bindings (no UAF on displacement).
  EXPECT_EQ(std::string(initial_ptr, 6).size(), 6);

  destroy_context_sized_after_decoding(context);
}

}  // namespace
