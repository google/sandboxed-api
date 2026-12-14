#include "sandboxed_api/tests/testcases/replaced_library_struct_sync.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "absl/base/attributes.h"
#include "absl/log/check.h"

int kMixedStructSandboxData = 0x12345678;

void InitMixedStruct(MixedStruct* mixed) {
  mixed->host_data = 123;
  mixed->sandbox_opaque_data = &kMixedStructSandboxData;
}

int MungeMixedStruct(MixedStruct* mixed) {
  int result =
      mixed->host_data + *static_cast<int*>(mixed->sandbox_opaque_data);
  mixed->host_data = result;
  return result;
}

int RepeatStream(InOutStream* stream) {
  if (stream == nullptr) {
    return -1;
  }
  if (stream->prev_count == nullptr) {
    stream->prev_count = static_cast<int*>(malloc(sizeof(int)));
    *stream->prev_count = 0;
  }
  CHECK(*stream->prev_count == 0 ||
        *stream->prev_count == (stream->count->count - 1));
  *stream->prev_count = stream->count->count;
  stream->count->count++;

  size_t out_pos = 0;
  for (size_t i = 0; i < stream->in_size; ++i) {
    for (int j = 0; j < 2; ++j) {
      if (out_pos >= stream->out_size) {
        stream->did_truncate_out = true;
        fprintf(stderr, "truncated: %s\n", stream->trunc_error_msg);
        return 0;
      }
      stream->output[out_pos++] = stream->input[i];
    }
  }
  return 0;
}

void ClearStream(InOutStream* stream) {
  free(stream->prev_count);
  stream->prev_count = nullptr;
  stream->did_truncate_out = false;
}

void InitShallowStreamDefaults(InOutStream* stream) {
  stream->input = nullptr;
  stream->in_size = 0;
  stream->output = nullptr;
  stream->out_size = 64;
  stream->trunc_error_msg = nullptr;
  stream->did_truncate_out = false;
  stream->count = nullptr;
  stream->prev_count = nullptr;
}

Image* CreateImage(const Span* span, size_t width, size_t height) {
  if (span == nullptr || span->data == nullptr) {
    return nullptr;
  }
  if (span->len != width * height) {
    return nullptr;
  }
  Image* image = static_cast<Image*>(malloc(sizeof(Image)));
  image->data = span->data;
  image->width = width;
  image->height = height;
  return image;
}

const uint8_t* GetRow(Image* image, size_t row) {
  if (row >= image->height) {
    return nullptr;
  }
  return &image->data[row * image->width];
}

void DeleteImage(Image* image) {
  image->data = nullptr;
  free(image);
}

namespace {

// Private to the sandboxee: never declared in the header, so the host cannot
// name it, let alone call it.
int DoubleTransform(int value) { return value * 2; }

}  // namespace

void InitCallbackHolder(CallbackHolder* holder, int scale) {
  holder->transform = &DoubleTransform;
  holder->scale = scale;
}

ABSL_ATTRIBUTE_NO_SANITIZE_CFI int ApplyCallbackHolder(
    const CallbackHolder* holder, int value) {
  if (holder->transform == nullptr) {
    return -1;
  }
  return holder->transform(value) * holder->scale;
}

int kOutReaderHandle = 0;

uintptr_t FillOutReader(OutReader* reader, int fail) {
  if (!fail) {
    for (size_t i = 0; i < reader->len; ++i) {
      reader->buf[i] = static_cast<uint8_t>(i + 1);
    }
    reader->handle = &kOutReaderHandle;
  }
  return reinterpret_cast<uintptr_t>(reader);
}
