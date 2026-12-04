#ifndef SANDBOXED_API_TESTS_TESTCASES_REPLACED_LIBRARY_THUNK_H_
#define SANDBOXED_API_TESTS_TESTCASES_REPLACED_LIBRARY_THUNK_H_

#include <cstddef>

extern "C" {

enum Kind {
  kOne,
  kOneA,  // extra version of kOne to make the mapping of kind -> union member
          // more complicated. A real example is the WebP colorspace enum
          // where you group the various RGB-like colorspaces in one branch,
          // and the YUV-like colorspaces in another (still somewhat
          // simple in that there are only two union members, but there can
          // be more in other examples).
  kTwo,
};

struct OneBuff {
  int* buff;
  size_t size;
};

struct TwoBuffs {
  int* buff1;
  int* buff2;
  size_t size1;
  size_t size2;
};

struct OneOrTwoBuffs {
  enum Kind kind;
  union {
    OneBuff one_buff;
    TwoBuffs two_buffs;
  };
};

static inline void init_one_buff(OneOrTwoBuffs* buff, enum Kind kind, int* data,
                                 size_t size) {
  buff->kind = kind;
  buff->one_buff.buff = data;
  buff->one_buff.size = size;
}

inline void init_two_buffs(OneOrTwoBuffs* buff, int* data1, size_t size1,
                           int* data2, size_t size2) {
  buff->kind = kTwo;
  buff->two_buffs.buff1 = data1;
  buff->two_buffs.size1 = size1;
  buff->two_buffs.buff2 = data2;
  buff->two_buffs.size2 = size2;
}

int sum_buffs(OneOrTwoBuffs* buff);
int* alloc_seq_buff(size_t count);
void free_seq_buff(void* ptr);

// Intentionally unannotated and unused by `lwbox_thunk_sandbox.cc` to verify
// that declared-only mode skips unreferenced header declarations by default.
int unannotated_unused_thunk_header_api(int* raw_ptr);

}  // extern "C"

#endif  // SANDBOXED_API_TESTS_TESTCASES_REPLACED_LIBRARY_THUNK_H_
