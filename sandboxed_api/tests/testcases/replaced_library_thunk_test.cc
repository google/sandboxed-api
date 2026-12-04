#include "sandboxed_api/tests/testcases/replaced_library_thunk.h"

#include <string>

#include "gtest/gtest.h"

namespace {

TEST(Test, UsesThunkForUnion) {
  OneOrTwoBuffs buff;
  // case kOne via static inline header helper
  EXPECT_EQ(alloc_seq_buff(0), nullptr);
  int* seq = alloc_seq_buff(5);
  ASSERT_NE(seq, nullptr);
  EXPECT_EQ(seq[0], 1);
  EXPECT_EQ(seq[4], 5);
  init_one_buff(&buff, kOne, seq, 5);
  EXPECT_EQ(sum_buffs(&buff), 15);

  // case kOneA
  buff.kind = kOneA;
  EXPECT_EQ(sum_buffs(&buff), 25);
  free_seq_buff(seq);

  // case kTwo via inline header helper
  int* first = new int[3]{1, 2, 3};
  int* second = new int[3]{4, 5, 6};
  init_two_buffs(&buff, first, 3, second, 3);
  EXPECT_EQ(sum_buffs(&buff), 21);
  delete[] first;
  delete[] second;
}

}  // namespace
