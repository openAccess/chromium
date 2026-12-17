// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "components/warc/content_coding.h"

#include <array>
#include <memory>

#include "base/strings/string_util.h"
#include "base/strings/string_view_util.h"
#include "third_party/brotli/src/c/include/brotli/decode.h"
#include "third_party/zlib/google/compression_utils.h"
#include "third_party/zstd/src/lib/zstd.h"

namespace warc {

namespace {

bool DecodeGzip(base::span<const uint8_t> body, std::string& decoded) {
  return compression::GzipUncompress(base::as_string_view(body), &decoded);
}

bool DecodeBrotli(base::span<const uint8_t> body, std::string& decoded) {
  std::unique_ptr<BrotliDecoderState, decltype(&BrotliDecoderDestroyInstance)>
      state(BrotliDecoderCreateInstance(nullptr, nullptr, nullptr),
            &BrotliDecoderDestroyInstance);
  if (!state) {
    return false;
  }
  size_t available_in = body.size();
  const uint8_t* next_in = body.data();
  BrotliDecoderResult result;
  do {
    // With no output buffer of its own the decoder keeps what it has made,
    // and hands it over here.
    size_t available_out = 0;
    result = BrotliDecoderDecompressStream(state.get(), &available_in, &next_in,
                                           &available_out, nullptr, nullptr);
    size_t size = 0;
    const uint8_t* output = BrotliDecoderTakeOutput(state.get(), &size);
    decoded.append(reinterpret_cast<const char*>(output), size);
  } while (result == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT);
  // NEEDS_MORE_INPUT means the stored body stops short of the end of the
  // stream, which is a truncated capture rather than a page.
  return result == BROTLI_DECODER_RESULT_SUCCESS;
}

bool DecodeZstd(base::span<const uint8_t> body, std::string& decoded) {
  std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> context(
      ZSTD_createDCtx(), &ZSTD_freeDCtx);
  if (!context) {
    return false;
  }
  ZSTD_inBuffer input = {body.data(), body.size(), 0};
  std::array<char, 64 * 1024> buffer;
  ZSTD_outBuffer output;
  size_t result;
  do {
    output = {buffer.data(), buffer.size(), 0};
    result = ZSTD_decompressStream(context.get(), &output, &input);
    if (ZSTD_isError(result)) {
      return false;
    }
    decoded.append(buffer.data(), output.pos);
    // A full buffer may mean more is waiting inside the decoder even once the
    // input is all read.
  } while (input.pos < input.size || output.pos == output.size);
  // Anything but 0 is the decoder still mid-frame: a truncated capture.
  return result == 0;
}

}  // namespace

std::optional<std::string> DecodeContentCoding(std::string_view coding,
                                               base::span<const uint8_t> body) {
  if (coding.empty() || base::EqualsCaseInsensitiveASCII(coding, "identity")) {
    return std::string(base::as_string_view(body));
  }

  bool (*decode)(base::span<const uint8_t>, std::string&) = nullptr;
  if (base::EqualsCaseInsensitiveASCII(coding, "gzip") ||
      base::EqualsCaseInsensitiveASCII(coding, "x-gzip")) {
    decode = &DecodeGzip;
  } else if (base::EqualsCaseInsensitiveASCII(coding, "br")) {
    decode = &DecodeBrotli;
  } else if (base::EqualsCaseInsensitiveASCII(coding, "zstd")) {
    decode = &DecodeZstd;
  } else {
    return std::nullopt;
  }

  // A response with no body -- a redirect, a 204 -- may still name the coding
  // its body would have had. There is nothing to decode, and to every decoder
  // nothing is a stream cut short.
  std::string decoded;
  if (!body.empty() && !decode(body, decoded)) {
    return std::nullopt;
  }
  return decoded;
}

}  // namespace warc
