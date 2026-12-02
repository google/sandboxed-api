#ifndef SANDBOXED_API_TESTS_TESTCASES_REPLACED_LIBRARY_CONTEXT_BOUND_H_
#define SANDBOXED_API_TESTS_TESTCASES_REPLACED_LIBRARY_CONTEXT_BOUND_H_

#include <cstddef>

#include "sandboxed_api/tests/testcases/replaced_library_context_bound_struct.h"

extern "C" {

////////////////////////////////////////////////////////////////////////////////
// Constant-sized and Null-terminated buffers.

// Creates a context with sandbox owned buffers.
ContextWithSandboxOwnedBuffer* create_context_with_sb_buffer();

// Modifies the sandbox-owned buffers in the context (upper case ascii,
// assuming they hold lower case ascii before).
void to_upper_context_sb_buffers(ContextWithSandboxOwnedBuffer* context);

// Returns the inline buffer from the context.
// The returned pointer is valid until `destroy_context_with_sb_buffer.
const char* get_buff_inline(ContextWithSandboxOwnedBuffer* context);

// Returns the null-terminated buffer from the context.
// The returned pointer is valid until `destroy_context_with_sb_buffer.
const char* get_buff_null_terminated(ContextWithSandboxOwnedBuffer* context);

// Updates the null-terminated buffer in place (up to 63 chars).
void set_buff_null_terminated(ContextWithSandboxOwnedBuffer* context,
                              const char* new_str);

// Destroys the context and frees the sandbox owned buffers.
void destroy_context_with_sb_buffer(ContextWithSandboxOwnedBuffer* context);

////////////////////////////////////////////////////////////////////////////////
// Buffer sized by params during "create".

ContextWithSizedByParams* create_context_sized_by_params(size_t width,
                                                         size_t height);

void fill_context_sized_by_params(ContextWithSizedByParams* context,
                                  char value);

const char* get_buff_sized_by_params(ContextWithSizedByParams* context);

void destroy_context_sized_by_params(ContextWithSizedByParams* context);

////////////////////////////////////////////////////////////////////////////////
// Buffer sized after the "create" runs (e.g., decodes part of image).
// The host can get the dimensions after "create", and we hook into that getter.

ContextWithSizedAfterDecoding* create_context_sized_after_decoding(
    const char* data_to_decode, size_t data_size);

void get_dimensions_sized_after_decoding(ContextWithSizedAfterDecoding* context,
                                         Dimensions* dimensions);

void increment_buff_sized_after_decoding(
    ContextWithSizedAfterDecoding* context);

void resize_buff_sized_after_decoding(ContextWithSizedAfterDecoding* context,
                                      const char* new_data, size_t new_width,
                                      size_t new_height);

const char* get_buff_sized_after_decoding(
    ContextWithSizedAfterDecoding* context);

void get_buff_sized_after_decoding_outparam(
    ContextWithSizedAfterDecoding* context, char** out_buffer);

void get_unsigned_int_buff_sized_after_decoding_outparam(
    ContextWithSizedAfterDecoding* context, unsigned int** out_buffer);

void destroy_context_sized_after_decoding(
    ContextWithSizedAfterDecoding* context);

////////////////////////////////////////////////////////////////////////////////
// Context stores part of input buffer size. Otherwise, the input buffer only
// needs to live until the end of the function call (we don't need to bind
// its lifetime to the context).

ContextStoresPartOfInputSize* create_context_stores_part_of_input_size(
    size_t num_channels);

size_t hash_input_buffer_with_part_of_size_in_context(
    ContextStoresPartOfInputSize* context, const char* input_buffer,
    size_t num_samples);

void destroy_context_stores_part_of_input_size(
    ContextStoresPartOfInputSize* context);

////////////////////////////////////////////////////////////////////////////////
// Buffer owned by host that is retained and bound to context.

// Use the incoming data as the initial value.
ContextWithHostOwnedBuffer* create_context_with_host_owned_in_buffer(
    char* data, size_t data_capacity, size_t num_chunks);

// Overwrite the incoming data with some new initial value.
ContextWithHostOwnedBuffer* create_context_with_host_owned_out_buffer(
    char* data, size_t data_capacity, size_t num_chunks);

char* get_next_chunk_host_owned_out_buffer(ContextWithHostOwnedBuffer* context);

void destroy_context_with_host_owned_buffer(
    ContextWithHostOwnedBuffer* context);

}  // extern "C"

#endif  // SANDBOXED_API_TESTS_TESTCASES_REPLACED_LIBRARY_CONTEXT_BOUND_H_
