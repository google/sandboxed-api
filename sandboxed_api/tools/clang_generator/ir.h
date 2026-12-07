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

#ifndef SANDBOXED_API_TOOLS_CLANG_GENERATOR_IR_H_
#define SANDBOXED_API_TOOLS_CLANG_GENERATOR_IR_H_

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/status/status.h"
#include "absl/strings/ascii.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/strings/strip.h"
#include "sandboxed_api/tools/clang_generator/annotations.h"

namespace sapi {
namespace ir {

// High-level semantic classification of a C/C++ argument or return type.
enum class TypeKind {
  kVoid,
  kScalar,
  // Any C++ standard string type (std::string, std::string&,
  // std::string_view). The exact spelling is carried by
  // CppStringParam::Form rather than being duplicated here.
  kString,
  kPointer,   // Raw pointer (T*) or array
  kCallback,  // Function pointer or C++ functor
  kStruct,    // Record / struct type
};

// Structured type metadata extracted from Clang AST.
struct TypeInfo {
  TypeKind kind = TypeKind::kVoid;
  std::string canonical_name;  // Full C++ type string (e.g. "const char*")
  bool is_const = false;

  // Recursive pointee metadata for multi-level indirection (e.g., T**).
  // Note: We use std::shared_ptr instead of std::unique_ptr so that TypeInfo
  // remains a copyable aggregate type in C++20, allowing both designated
  // initializers (`{.kind = ...}`) and std::initializer_list vector syntax.
  std::shared_ptr<TypeInfo> pointee = nullptr;

  // Total indirection depth (0 for T, 1 for T*, 2 for T**, etc.)
  size_t indirection_depth() const {
    return pointee != nullptr ? 1 + pointee->indirection_depth() : 0;
  }

  // Returns the root element type at the base of any indirection chain.
  const TypeInfo* base_type() const {
    return pointee != nullptr ? pointee->base_type() : this;
  }

  // Query helpers for the immediate pointee
  std::string pointee_type_name() const {
    return pointee != nullptr ? pointee->canonical_name : "";
  }

  bool is_pointer() const { return kind == TypeKind::kPointer; }

  bool is_pointee_arithmetic() const {
    return pointee != nullptr && pointee->kind == TypeKind::kScalar;
  }

  bool is_pointee_record() const {
    return pointee != nullptr && pointee->kind == TypeKind::kStruct;
  }

  bool is_pointee_pointer() const {
    return pointee != nullptr && pointee->is_pointer();
  }

  bool is_pointee_void() const {
    return pointee != nullptr && pointee->kind == TypeKind::kVoid;
  }

  // True if the pointee is `std::string` specifically. TypeKind::kString also
  // covers `std::string&` and `std::string_view`, whose normalized canonical
  // names differ, so the kind alone is not sufficient to distinguish them.
  bool is_pointee_string() const {
    return pointee != nullptr && pointee->kind == TypeKind::kString &&
           pointee->canonical_name == "std::string";
  }

  // Returns a mutable local-variable spelling for this type: strips a trailing
  // top-level `const` from pointer types (preserving pointee constness, e.g.
  // `"const char *const"` -> `"const char *"`), or strips a leading `"const "`
  // from non-pointer types.
  std::string value_type_name() const {
    absl::string_view name = canonical_name;
    if (is_pointer()) {
      if (is_const && absl::ConsumeSuffix(&name, "const")) {
        name = absl::StripTrailingAsciiWhitespace(name);
      }
      return std::string(name);
    }
    return std::string(absl::StripPrefix(name, "const "));
  }

  // Returns the pointee type name without leading 'const ' qualifier.
  // Note: Clang canonical type names format const-qualified pointees with a
  // leading "const " prefix.
  std::string unqualified_pointee_type_name() const {
    if (pointee == nullptr) return "";
    return std::string(absl::StripPrefix(pointee->canonical_name, "const "));
  }

  // Returns the pointee type suitable for declaring a mutable local variable of
  // the pointee's value type. For pointer pointees (e.g. `const char* const*`),
  // strips only a trailing top-level `const` on the inner pointer while
  // preserving pointee constness (`const char *`).
  std::string pointee_value_type_name() const {
    return pointee != nullptr ? pointee->value_type_name() : "";
  }
};

// Structured representation of how a buffer's bounds/size are computed. Each
// alternative carries exactly the data that way of sizing a buffer needs, so
// there is no way to express e.g. a null-terminated buffer that also has a
// capacity expression.
namespace bounds {

// Unsized pointer / pointer to single element.
struct Singleton {};

// C-style null-terminated string (SANDBOX_NULL_TERMINATED).
struct NullTerminated {};

// Sized by number of elements (SANDBOX_ELEM_SIZED_BY).
struct ElemCount {
  std::string size_expr;  // C++ expression computing the element count
};

// Sized by number of bytes (SANDBOX_BYTE_SIZED_BY).
struct ByteCount {
  std::string size_expr;  // C++ expression computing the byte count
};

// Element count returned in an outparam (SANDBOX_ELEM_SIZED_BY_OUTPARAM).
struct ElemSizedByOutparam {
  std::string outparam_name;  // Sibling outparam, without the leading '*'
  std::string capacity_expr;  // Maximum capacity the host allocated
};

// Byte count returned in an outparam (SANDBOX_BYTE_SIZED_BY_OUTPARAM).
struct ByteSizedByOutparam {
  std::string outparam_name;  // Sibling outparam, without the leading '*'
  std::string capacity_expr;  // Maximum capacity the host allocated
};

// Size stored in the runtime context map (SANDBOX_BYTE_SIZED_BY_BINDING or
// SANDBOX_ELEM_SIZED_BY_BINDING).
struct SizedByBinding {
  std::string context_expr;  // Expression naming the context object
  std::string binding_name;  // Key the size is stored under
  bool is_elem_sized = false;
};

}  // namespace bounds

using BufferBounds =
    std::variant<bounds::Singleton, bounds::NullTerminated, bounds::ElemCount,
                 bounds::ByteCount, bounds::ElemSizedByOutparam,
                 bounds::ByteSizedByOutparam, bounds::SizedByBinding>;

// Structured representation of parameter lifetime policies. Each alternative
// carries only the data that policy needs, so an alias policy cannot exist
// without the name of the parameter it aliases.
namespace lifetime {

// Memory lives only for the duration of the Call().
struct ScopedCall {};

// Memory lives indefinitely in the sandbox (SANDBOX_LIFETIME_GLOBAL).
struct SandboxGlobal {};

// Memory is heap-allocated by the sandboxee and copied into a host malloc()
// buffer, freeing the sandboxee allocation immediately after the call
// (SANDBOX_LIFETIME_MALLOC).
struct Malloc {};

// Pointer aliases a host pointer parameter (SANDBOX_ALIAS_PTR).
struct AliasHostPtr {
  std::string host_param_name;
};

// Pointer aliases a callback's return value (SANDBOX_ALIAS_CALLBACK_RETURN).
struct AliasCallbackReturn {
  std::string callback_param_name;
};

}  // namespace lifetime

using LifetimePolicy =
    std::variant<lifetime::ScopedCall, lifetime::SandboxGlobal,
                 lifetime::Malloc, lifetime::AliasHostPtr,
                 lifetime::AliasCallbackReturn>;

// Synchronized member field within a struct pointer argument
// (SANDBOX_STRUCT_SYNC).
struct StructMemberSync {
  std::string member_name;    // Terminal field name (e.g., "bar")
  std::string parent_prefix;  // Prefix before terminal (e.g., "foo->")
  PointerDir direction = PointerDir::kIn;
  BufferBounds bounds;
  ContextBoundAnnotations context_bound;
  LifetimePolicy lifetime = lifetime::ScopedCall{};
  // True if the member points to structs that have `SANDBOX_OPAQUE_PTR` fields
  // (also in nested records or C++ bases). An `out_ptr` member buffer then
  // starts zeroed in the sandbox, like an `out_ptr` buffer argument.
  bool has_sandbox_opaque_fields = false;

  // Full member access path (e.g., "foo->bar").
  std::string access_path() const {
    return absl::StrCat(parent_prefix, member_name);
  }
};

// SAPI parameter category payloads:

// Void parameter (used for void function return types).
struct VoidParam {};

// Scalar parameter (arithmetic, enum, or record passed by value).
struct ScalarParam {};

struct Parameter;

// Buffer pointer parameter (contiguous elements or bytes in memory).
// Null-terminated arrays are buffers whose `bounds` holds
// `bounds::NullTerminated`.
// When `pointee` is non-null, this parameter is a multi-level pointer
// (`T**`, `T***`, etc.) whose dereferenced level (`*p` or `p[i]`) is
// described by `*pointee`.
struct BufferParam {
  PointerDir direction = PointerDir::kIn;
  BufferBounds bounds;
  LifetimePolicy lifetime;
  ContextBoundAnnotations context_bound;
  bool uninitialized = false;
  // True if the pointee is a struct, or an array of structs, that has
  // `SANDBOX_OPAQUE_PTR` fields (also in nested records or C++ bases). An
  // `out_ptr` buffer then starts zeroed in the sandbox, also behind a
  // multi-level pointer, so that an early return of the sandboxee gives null
  // opaque pointers to the host instead of uninitialized sandbox memory.
  bool has_sandbox_opaque_fields = false;
  std::shared_ptr<Parameter> pointee = nullptr;
};

// C++ string parameter (std::string, std::string_view, std::string*).
struct CppStringParam {
  enum class Form {
    kValue,      // std::string
    kReference,  // std::string& / const std::string&
    kPointer,    // std::string*
    kView,       // std::string_view
  };
  Form form = Form::kValue;
  PointerDir direction = PointerDir::kIn;
  bool is_const = false;
};

// Opaque pointer handle parameter (kSandboxOpaque or kHostOpaque token).
struct OpaquePointerParam {
  PointerDir direction = PointerDir::kSandboxOpaque;
  LifetimePolicy lifetime;
  ContextBoundAnnotations context_bound;
  std::optional<size_t> host_opaque_handle;
};

// Synchronized callback function-pointer field within a struct pointer
// argument (a callback typedef field in SANDBOX_ANNOTATE_STRUCT).
struct StructCallbackField {
  std::string member_name;   // Field name (e.g., "cb")
  std::string typedef_name;  // Callback typedef name
};

// Struct pointer parameter with synchronized member fields.
struct StructSyncParam {
  PointerDir direction = PointerDir::kIn;
  std::vector<StructMemberSync> members;
  std::vector<StructCallbackField> callbacks;
  // Relative member paths (e.g., "input", "nested.ptr") of unsynced non-opaque
  // pointer, function-pointer, or member-pointer fields that must be scrubbed
  // to nullptr across the sandbox boundary and restored on INOUT calls.
  std::vector<std::string> unsynced_pointer_paths;
  // True if the struct has `SANDBOX_OPAQUE_PTR` fields (also in nested records
  // or C++ bases). An `out_ptr` struct then starts zeroed in the sandbox
  // (`PtrBoth()`), like a struct with callback or `lifetime_malloc` members.
  bool has_sandbox_opaque_fields = false;
  // Relative member paths of the `SANDBOX_OPAQUE_PTR` fields that generated
  // code can name (public, not const, and not in an array, a union, or an
  // unnameable base). An `out_ptr` struct with caller-allocated member buffers
  // starts as a copy of the caller's struct and zeroes these fields, so that
  // their caller values do not reach the sandboxee.
  std::vector<std::string> sandbox_opaque_paths;
  bool is_shallow = false;
  BufferBounds array_bounds = bounds::Singleton{};
  ContextBoundAnnotations context_bound;
};

// Function pointer or functor callback parameter.
struct CallbackParam {
  std::vector<Parameter> callback_parameters;
  std::shared_ptr<Parameter> return_value;
  std::optional<std::string> functor_template_name;
  std::optional<std::string> typedef_name;
  bool is_callback_return_aliased = false;
  bool uninitialized = false;
  bool idempotent = false;
};

// A callback the sandbox implements, crossing outwards. Today that means a
// library function handing back one of its own functions.
//
// Unlike `CallbackParam` this records nothing but the callback typedef. What
// the callback does with its arguments is a property of the callback rather
// than of this one use of it, the callback typedef is where that is written,
// and the invoker generated for that typedef has already been built from it.
// All that is left at the crossing is to say which callback typedef, so that
// the right pool of host thunks is used.
struct SandboxeeCallbackParam {
  std::string typedef_name;
};

// Strongly-typed sum type payload representing all valid parameter kinds.
using ParameterPayload =
    std::variant<VoidParam, ScalarParam, BufferParam, CppStringParam,
                 OpaquePointerParam, StructSyncParam, CallbackParam,
                 SandboxeeCallbackParam>;

// Declarative Intermediate Representation of a function parameter or return
// value.
struct Parameter {
  std::string name;
  TypeInfo type;
  bool is_return_value = false;
  ParameterPayload payload;

  // Ergonomic sum-type query and cast helpers:
  template <typename T>
  const T* As() const {
    return std::get_if<T>(&payload);
  }

  template <typename T>
  T* As() {
    return std::get_if<T>(&payload);
  }

  template <typename T>
  bool Is() const {
    return std::holds_alternative<T>(payload);
  }

  // Convenience predicates:
  std::optional<PointerDir> direction() const;
  bool IsInput() const;
  bool IsOutput() const;
  bool IsInOut() const;
  bool IsOpaque() const;
  bool uninitialized() const;
  bool should_clear_bindings() const;
};

// Custom thunk code override attached to a function.
struct ThunkOverride {
  std::string function_name;
  std::string body;
  std::string declaration;
};

// The parameter an invoker takes its target sandboxee function in. It carries
// the generator's prefix because it shares a parameter list with the callback
// typedef's own parameters, whose names the typedef's author chooses.
inline constexpr absl::string_view kInvokerTargetParam = "sapi_target";

// The symbol the indirect caller for `typedef_name` is generated under. Typedef
// names already have to be distinct from each other and from the library's
// own function names, which is what makes this unambiguous.
inline std::string InvokerName(absl::string_view typedef_name) {
  return absl::StrCat("sapi_invoke_", typedef_name);
}

// Declarative Intermediate Representation of an entire library function.
struct Function {
  std::string name;
  std::optional<Parameter> return_value;
  std::vector<Parameter> parameters;

  std::optional<ThunkOverride> host_thunk;
  std::optional<ThunkOverride> sandboxee_thunk;

  ContextBoundAnnotations context_bound;

  // Set when this is not one of the library's functions but a generated
  // indirect caller for the named callback typedef: parameter 0 holds the
  // address of a sandboxee function with the typedef's signature, and the
  // rest are the typedef's own parameters.
  //
  // Everything the host does either side of the call is the same as for a
  // library function, which is why an invoker is represented as one. The two
  // differences are both on the sandboxee side: there is no library symbol to
  // declare, and the wrapper calls through the address rather than by name.
  std::optional<std::string> invoker_for_typedef;
  bool is_idempotent_typedef = false;

  // Finds a parameter by name (returns nullptr if not found).
  const Parameter* FindParameter(absl::string_view param_name) const;
  Parameter* FindParameter(absl::string_view param_name);
};

// Declarative Intermediate Representation of a complete sandboxed library API.
struct Library {
  std::string name;
  std::vector<Function> functions;
  absl::flat_hash_map<std::string, RecordAnnotations> record_annotations;
  // Callback typedefs parsed from callback `typedef` declarations, keyed by
  // typedef name and populated in source order to enforce declare-before-use.
  absl::flat_hash_map<std::string, CallbackTypedef> callback_typedefs;
  // Pointee contracts parsed from pointer `typedef` declarations, keyed by
  // typedef name and populated in source order to enforce declare-before-use.
  absl::flat_hash_map<std::string, PointeeContract> pointee_contracts;
  std::vector<std::string> host_state_vars;
  std::optional<std::string> host_code;
  std::optional<std::string> sandboxee_code;

  // Finds a function by name (returns nullptr if not found).
  const Function* FindFunction(absl::string_view func_name) const;
  Function* FindFunction(absl::string_view func_name);
};

// Validates semantic invariants on the IR library and links inter-parameter
// references: verifies that ELEM_SIZED_BY references valid sibling parameters,
// links alias_callback_return parameters, and links callback parameters
// carrying alias_ptr annotations to the enclosing function's host opaque
// parameter.
absl::Status ValidateAndLinkLibraryIR(Library& library);

}  // namespace ir
}  // namespace sapi

#endif  // SANDBOXED_API_TOOLS_CLANG_GENERATOR_IR_H_
