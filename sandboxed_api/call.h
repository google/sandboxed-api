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

#ifndef SANDBOXED_API_CALL_H_
#define SANDBOXED_API_CALL_H_

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

#include "sandboxed_api/var_type.h"

namespace sapi {
namespace comms {

struct ReallocRequest {
  uintptr_t old_addr;
  size_t size;
};

// Types of TAGs used with Comms channel.
// Call:
constexpr uint32_t kMsgCall = 0x101;
constexpr uint32_t kMsgAllocate = 0x102;
constexpr uint32_t kMsgFree = 0x103;
constexpr uint32_t kMsgExit = 0x104;
constexpr uint32_t kMsgSymbol = 0x105;
constexpr uint32_t kMsgSendFd = 0x106;
constexpr uint32_t kMsgRecvFd = 0x107;
constexpr uint32_t kMsgClose = 0x108;
constexpr uint32_t kMsgReallocate = 0x109;
constexpr uint32_t kMsgStrlen = 0x10A;
constexpr uint32_t kMsgMarkMemoryInit = 0x10B;
constexpr uint32_t kMsgCallback = 0x10C;
constexpr uint32_t kMsgSpawnThread = 0x10D;
// Return:
constexpr uint32_t kMsgReturn = 0x201;
constexpr uint32_t kMsgCallbackRet = 0x202;

}  // namespace comms

// Error codes in the client code:
enum class Error : uintptr_t {
  kOk = 0,
  kDlOpen,
  kDlSym,
  kCall,
  kInvalidArgCount,
  kInvalidFunctionName,
  kInvalidArgType,
};

struct FuncCall {
  // Used with HandleCallMsg:
  enum {
    kFuncNameMax = 256,
    kArgsMax = 16,
  };

  // Per-argument bitmask flags for pointer arguments (`arg_flags[i]`).
  // Set when the host passed a `PtrBefore()` pointer and will not read the
  // pointee back after the call.
  static constexpr uint8_t kArgFlagReadOnly = 1 << 0;
  // Set when the host passed a `PtrAfter()` pointer for a `v::Proto` argument
  // (the sandboxee leaves the message cleared instead of parsing input bytes).
  static constexpr uint8_t kArgFlagWriteOnly = 1 << 1;

  // Function to be called.
  char func[kFuncNameMax];
  // Return type.
  v::Type ret_type;
  // Size of the return value (in bytes).
  size_t ret_size;
  // Number of input arguments.
  size_t argc;
  // Types of the input arguments.
  v::Type arg_type[kArgsMax];
  // Size (in bytes) of input arguments.
  size_t arg_size[kArgsMax];
  // Arguments to the call.
  union {
    uintptr_t arg_int;
    long double arg_float;
  } args[kArgsMax];
  // Auxiliary type:
  //  For pointers: type of the data it points to,
  //  For others: unspecified.
  v::Type aux_type[kArgsMax];
  // Size of the auxiliary data (e.g. a structure the pointer points to).
  size_t aux_size[kArgsMax];
  // Per-argument flags (bitmask of `kArgFlag*`).
  uint8_t arg_flags[kArgsMax];
};

// The host sends the whole `FuncCall` to the sandboxee with every call, and
// each argument slot adds 41 bytes on x86-64 and AArch64 (944 bytes in total
// for 16 slots). If a larger `kArgsMax` needs more than 1 KiB, send only the
// used argument slots instead.
static_assert(sizeof(FuncCall) <= 1024, "FuncCall is sent with every call");

struct FuncRet {
  static constexpr FuncRet FromError(Error error) {
    return FuncRet{.int_val = static_cast<uintptr_t>(error), .success = false};
  }

  template <typename T>
  static FuncRet FromValue(T val) {
    FuncRet ret = {.success = true};
    if constexpr (std::is_integral_v<T> || std::is_enum_v<T>) {
      ret.ret_type = v::Type::kInt;
    } else if constexpr (std::is_floating_point_v<T>) {
      ret.ret_type = v::Type::kFloat;
    } else if constexpr (std::is_pointer_v<T>) {
      ret.ret_type = v::Type::kPointer;
    }
    if constexpr (std::is_floating_point_v<T>) {
      static_assert(sizeof(T) <= sizeof(ret.float_val),
                    "float_val too small to represent type");
      std::memcpy(&ret.float_val, &val, sizeof(T));
    } else {
      static_assert(sizeof(T) <= sizeof(ret.int_val),
                    "int_val too small to represent type");
      std::memcpy(&ret.int_val, &val, sizeof(T));
    }
    return ret;
  }

  v::Type ret_type;  // Return type

  // Return value
  union {
    uintptr_t int_val;
    long double float_val;
  };

  bool success;  // Status of the operation: success/failure.
};

struct CallbackRequest {
  uint64_t index;
  // Argument slots that `trampolines.S` saves: [0..7] integer argument
  // registers, [8..15] floating-point argument registers, and [16..19] stack
  // arguments that the caller passed (zero if not passed).
  uint64_t args[20];
};

struct CallbackResponse {
  uint64_t ret;
};

}  // namespace sapi

#endif  // SANDBOXED_API_CALL_H_
