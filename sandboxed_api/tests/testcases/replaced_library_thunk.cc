#include "sandboxed_api/tests/testcases/replaced_library_thunk.h"

#include <cstddef>
#include <cstdlib>

extern "C" {

int sum_buffs(OneOrTwoBuffs* buff) {
  int sum = 0;
  if (buff->kind < kTwo) {
    for (size_t i = 0; i < buff->one_buff.size; ++i) {
      sum += buff->one_buff.buff[i];
    }
    // Extra little boost for kOneA vs kOne.
    if (buff->kind == kOneA) {
      sum += 10;
    }
  } else {
    for (size_t i = 0; i < buff->two_buffs.size1; ++i) {
      sum += buff->two_buffs.buff1[i];
    }
    for (size_t i = 0; i < buff->two_buffs.size2; ++i) {
      sum += buff->two_buffs.buff2[i];
    }
  }
  return sum;
}

int* alloc_seq_buff(size_t count) {
  if (count == 0) {
    return nullptr;
  }
  int* out = static_cast<int*>(malloc(count * sizeof(int)));
  if (out == nullptr) {
    return nullptr;
  }
  for (size_t i = 0; i < count; ++i) {
    out[i] = static_cast<int>(i + 1);
  }
  return out;
}

void free_seq_buff(void* ptr) { free(ptr); }

}  // extern "C"
