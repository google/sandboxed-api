// Copyright 2025 Google LLC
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

// Sandbox annotations for replaced_library.h. All annotations of a sandboxed
// library must be in one annotation file.

#include <cstddef>
#include <string>

#include "sandboxed_api/annotations.h"
#include "sandboxed_api/tests/testcases/replaced_library.h"

int mylib_nullable_outparam(int i, int* out SANDBOX_OUT_PTR);

// Pass in a host pointer but the sandbox can't do much with it.
void mylib_take_host_opaque_ptr(void* ptr SANDBOX_HOST_OPAQUE_PTR);

void mylib_copy_ptr(std::string* str SANDBOX_INOUT_PTR);

void mylib_copy_raw(const char* src SANDBOX_IN_PTR SANDBOX_ELEM_SIZED_BY(size),
                    char* dst SANDBOX_OUT_PTR SANDBOX_ELEM_SIZED_BY(size),
                    size_t size);

size_t mylib_strlen(const char* str SANDBOX_IN_PTR SANDBOX_NULL_TERMINATED);

SANDBOX_OUT_PTR SANDBOX_NULL_TERMINATED SANDBOX_LIFETIME_GLOBAL const char*
mylib_get_const_c_str(int i);

SANDBOX_OUT_PTR SANDBOX_NULL_TERMINATED SANDBOX_LIFETIME_GLOBAL const char*
mylib_get_other_c_str(int i);

void mylib_get_inoutparam_c_str(
    const char** in_out SANDBOX_INOUT_PTR SANDBOX_NULL_TERMINATED
        SANDBOX_LIFETIME_GLOBAL);

void mylib_get_outparam_c_str(int i, const char** dst SANDBOX_OUT_PTR
                                         SANDBOX_NULL_TERMINATED
                                             SANDBOX_LIFETIME_GLOBAL);

void mylib_get_in_outparam_c_str(
    const char* src SANDBOX_IN_PTR SANDBOX_NULL_TERMINATED,
    const char** dst SANDBOX_OUT_PTR SANDBOX_NULL_TERMINATED
        SANDBOX_LIFETIME_GLOBAL,
    const char** dst2 SANDBOX_OUT_PTR SANDBOX_NULL_TERMINATED
        SANDBOX_LIFETIME_GLOBAL);

// memsets `dst` with `value` up to `size` bytes.
// Returns `dst` for convenience.
SANDBOX_ALIAS_PTR(dst)
char* mylib_fill_outbuffer_returning_alias(char* dst SANDBOX_OUT_PTR
                                               SANDBOX_BYTE_SIZED_BY(size),
                                           int value, size_t size);

// Initializes `s` with `value`. Returns `s` for convenience.
// If `value` is negative, then consider that an error and return nullptr.
// The return value is not always an alias of `s` (it could be null).
SANDBOX_ALIAS_PTR(s)
PrimitiveStruct* mylib_struct_returning_alias(
    PrimitiveStruct* s SANDBOX_OUT_PTR, int value);

// Returns `str` when `return_self` is true, otherwise returns nullptr.
SANDBOX_ALIAS_PTR(str)
const char* mylib_c_str_returning_alias(
    const char* str SANDBOX_IN_PTR SANDBOX_NULL_TERMINATED, bool return_self);

double mylib_in_prim_struct_pointer(const PrimitiveStruct* p SANDBOX_IN_PTR);

void mylib_out_prim_struct_pointer(PrimitiveStruct* p SANDBOX_OUT_PTR);

void mylib_inout_prim_struct_pointer(PrimitiveStruct* p SANDBOX_INOUT_PTR);

double mylib_in_prim_struct_array(const PrimitiveStruct* p SANDBOX_IN_PTR
                                      SANDBOX_ELEM_SIZED_BY(num),
                                  size_t num);

void mylib_out_prim_struct_array(
    PrimitiveStruct* p SANDBOX_OUT_PTR SANDBOX_ELEM_SIZED_BY(num), size_t num);

void mylib_inout_prim_struct_array(PrimitiveStruct* p SANDBOX_INOUT_PTR
                                       SANDBOX_ELEM_SIZED_BY(num),
                                   size_t num);

// This function has a SANDBOX_UNSUPPORTED annotation and should be ignored
// without causing errors, even though its parameter carries a sandbox
// annotation that the generator does not know about.
SANDBOX_UNSUPPORTED("This function is not supported for testing purposes.")
void mylib_func_with_todo(
    const char* arg
    [[clang::annotate("sandbox", "unimplemented_test")]] SANDBOX_IN_PTR);

SANDBOX_UNSUPPORTED("Unions are not supported")
void mylib_func_with_unsupported_arg(union mylib_union* arg);
