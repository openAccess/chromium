// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "components/warc/content_coding.h"

#include <string>
#include <string_view>

#include "base/containers/span.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "third_party/brotli/src/c/include/brotli/encode.h"
#include "third_party/zlib/google/compression_utils.h"
#include "third_party/zstd/src/lib/zstd.h"

namespace warc {
namespace {

std::string AsGzip(std::string_view data) {
  std::string out;
  EXPECT_TRUE(compression::GzipCompress(data, &out));
  return out;
}

std::string AsBrotli(std::string_view data) {
  std::string out(BrotliEncoderMaxCompressedSize(data.size()), '\0');
  size_t size = out.size();
  EXPECT_TRUE(BrotliEncoderCompress(
      BROTLI_DEFAULT_QUALITY, BROTLI_DEFAULT_WINDOW, BROTLI_MODE_TEXT,
      data.size(), reinterpret_cast<const uint8_t*>(data.data()), &size,
      reinterpret_cast<uint8_t*>(out.data())));
  out.resize(size);
  return out;
}

std::string AsZstd(std::string_view data) {
  std::string out(ZSTD_compressBound(data.size()), '\0');
  const size_t size =
      ZSTD_compress(out.data(), out.size(), data.data(), data.size(), 3);
  EXPECT_FALSE(ZSTD_isError(size));
  out.resize(size);
  return out;
}

// More than one buffer of a decoder's, so that decoding it takes several.
std::string Page() {
  std::string page;
  for (int i = 0; page.size() < 300 * 1024; ++i) {
    page += "<p>line " + std::to_string(i) + " of a page</p>\n";
  }
  return page;
}

std::optional<std::string> Decode(std::string_view coding,
                                  std::string_view body) {
  return DecodeContentCoding(coding, base::as_byte_span(body));
}

TEST(ContentCodingTest, DecodesWhatABrowserAsksFor) {
  const std::string page = Page();
  EXPECT_EQ(page, Decode("gzip", AsGzip(page)));
  EXPECT_EQ(page, Decode("x-gzip", AsGzip(page)));
  EXPECT_EQ(page, Decode("br", AsBrotli(page)));
  EXPECT_EQ(page, Decode("BR", AsBrotli(page)));
  EXPECT_EQ(page, Decode("zstd", AsZstd(page)));
}

TEST(ContentCodingTest, TakesNoCodingAsTheBodyItself) {
  EXPECT_EQ("plain", Decode("", "plain"));
  EXPECT_EQ("plain", Decode("identity", "plain"));
}

TEST(ContentCodingTest, AnEmptyBodyIsEmptyInAnyCoding) {
  EXPECT_EQ("", Decode("br", ""));
  EXPECT_EQ("", Decode("gzip", ""));
}

TEST(ContentCodingTest, RefusesWhatItCannotDecode) {
  EXPECT_EQ(std::nullopt, Decode("compress", "anything"));
  const std::string brotli = AsBrotli(Page());
  EXPECT_EQ(std::nullopt, Decode("br", std::string_view(brotli).substr(
                                           0, brotli.size() / 2)));
  const std::string zstd = AsZstd(Page());
  EXPECT_EQ(std::nullopt,
            Decode("zstd", std::string_view(zstd).substr(0, zstd.size() / 2)));
  EXPECT_EQ(std::nullopt, Decode("gzip", "not gzip"));
}

}  // namespace
}  // namespace warc
