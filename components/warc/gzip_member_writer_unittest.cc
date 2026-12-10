// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "components/warc/gzip_member_writer.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/functional/bind.h"
#include "base/strings/string_number_conversions.h"
#include "base/test/bind.h"
#include "components/warc/warc_test_util.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace warc {
namespace {

class GzipMemberWriterTest : public testing::Test {
 protected:
  // Collects compressed output, as the file sequence would write it out.
  GzipMemberWriter::SinkCallback Sink() {
    return base::BindRepeating(
        [](std::string* out, base::span<const uint8_t> data) {
          out->append(reinterpret_cast<const char*>(data.data()), data.size());
          return true;
        },
        &output_);
  }

  std::string output_;
};

TEST_F(GzipMemberWriterTest, ChunkedWritesProduceOneMember) {
  {
    GzipMemberWriter writer(Sink());
    // Split across calls, as a record streamed off disk arrives.
    for (std::string_view piece :
         {"WARC/1.1\r\n", "Content-Length: 5\r\n\r\n", "hello", "\r\n\r\n"}) {
      ASSERT_TRUE(writer.Write(base::as_byte_span(piece)));
    }
    ASSERT_TRUE(writer.Finish());
  }

  // However the writes were split, the result must be a single member holding
  // exactly their concatenation.
  const std::optional<std::vector<std::string>> members =
      InflateGzipMembers(output_);
  ASSERT_TRUE(members.has_value());
  ASSERT_EQ(1u, members->size());
  EXPECT_EQ("WARC/1.1\r\nContent-Length: 5\r\n\r\nhello\r\n\r\n",
            (*members)[0]);
}

TEST_F(GzipMemberWriterTest, SurvivesOutputLargerThanOneChunk) {
  // Incompressible enough that deflate has to fill the output buffer more than
  // once, which is the loop the streaming path depends on.
  std::string big;
  for (int i = 0; i < 120000; ++i) {
    big += base::NumberToString(i * 2654435761u % 1000000);
  }
  ASSERT_GT(big.size(), 256u * 1024);

  {
    GzipMemberWriter writer(Sink());
    ASSERT_TRUE(writer.Write(base::as_byte_span(big)));
    ASSERT_TRUE(writer.Finish());
  }

  const std::optional<std::vector<std::string>> members =
      InflateGzipMembers(output_);
  ASSERT_TRUE(members.has_value());
  ASSERT_EQ(1u, members->size());
  EXPECT_EQ(big, (*members)[0]);
}

TEST_F(GzipMemberWriterTest, EmptyMemberIsStillValid) {
  {
    GzipMemberWriter writer(Sink());
    ASSERT_TRUE(writer.Finish());
  }

  const std::optional<std::vector<std::string>> members =
      InflateGzipMembers(output_);
  ASSERT_TRUE(members.has_value());
  ASSERT_EQ(1u, members->size());
  EXPECT_EQ("", (*members)[0]);
}

TEST_F(GzipMemberWriterTest, BinaryContentRoundTrips) {
  std::string binary;
  for (int i = 0; i < 256; ++i) {
    binary.push_back(static_cast<char>(i));
  }

  {
    GzipMemberWriter writer(Sink());
    ASSERT_TRUE(writer.Write(base::as_byte_span(binary)));
    ASSERT_TRUE(writer.Finish());
  }

  const std::optional<std::vector<std::string>> members =
      InflateGzipMembers(output_);
  ASSERT_TRUE(members.has_value());
  EXPECT_EQ(binary, (*members)[0]);
}

TEST_F(GzipMemberWriterTest, SinkFailureStopsTheMember) {
  int calls = 0;
  GzipMemberWriter writer(
      base::BindLambdaForTesting([&calls](base::span<const uint8_t>) {
        ++calls;
        return false;
      }));

  // Enough data that deflate produces output, so the sink is actually reached.
  const std::string data(512 * 1024, 'z');
  EXPECT_FALSE(writer.Write(base::as_byte_span(data)));
  EXPECT_FALSE(writer.Finish());
  // Once the sink refuses, nothing further is offered to it.
  EXPECT_EQ(1, calls);
}

// Bytes that deflate can't shrink, as video's can't. Deterministic, so a
// failure can be run again.
std::string Incompressible(size_t size) {
  std::string bytes(size, '\0');
  uint64_t x = 0x9E3779B97F4A7C15u;
  for (char& c : bytes) {
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    c = static_cast<char>(x >> 56);
  }
  return bytes;
}

// Writes `data` whole, as a record held in memory is written, or in 64 KiB
// pieces, as a spilled body is streamed.
void WriteMember(GzipMemberWriter& writer,
                 const std::string& data,
                 bool in_pieces) {
  if (!in_pieces) {
    ASSERT_TRUE(writer.Write(base::as_byte_span(data)));
    return;
  }
  for (size_t at = 0; at < data.size(); at += 64 * 1024) {
    ASSERT_TRUE(writer.Write(base::as_byte_span(data).subspan(
        at, std::min<size_t>(64 * 1024, data.size() - at))));
  }
}

TEST_F(GzipMemberWriterTest, StoresWhatDoesNotCompress) {
  // A first megabyte that doesn't compress, then three that would compress
  // to almost nothing: the member is ~4 MB only if they were stored.
  const std::string data =
      Incompressible(1024 * 1024) + std::string(3 * 1024 * 1024, 'z');
  for (bool in_pieces : {false, true}) {
    SCOPED_TRACE(in_pieces ? "in pieces" : "whole");
    output_.clear();
    {
      GzipMemberWriter writer(Sink());
      WriteMember(writer, data, in_pieces);
      ASSERT_TRUE(writer.Finish());
    }
    EXPECT_GT(output_.size(), data.size() * 99 / 100);
    const std::optional<std::vector<std::string>> members =
        InflateGzipMembers(output_);
    ASSERT_TRUE(members.has_value());
    ASSERT_EQ(1u, members->size());
    EXPECT_EQ(data, (*members)[0]);
  }
}

TEST_F(GzipMemberWriterTest, DeflatesWhatCompresses) {
  // Text-like: the first megabyte deflates well, so the rest is deflated too.
  std::string text;
  for (int i = 0; text.size() < 1024 * 1024; ++i) {
    text += "<p>Story " + base::NumberToString(i) + " of the day</p>\n";
  }
  const std::string data = text + std::string(3 * 1024 * 1024, 'z');
  for (bool in_pieces : {false, true}) {
    SCOPED_TRACE(in_pieces ? "in pieces" : "whole");
    output_.clear();
    {
      GzipMemberWriter writer(Sink());
      WriteMember(writer, data, in_pieces);
      ASSERT_TRUE(writer.Finish());
    }
    EXPECT_LT(output_.size(), text.size() / 2);
    const std::optional<std::vector<std::string>> members =
        InflateGzipMembers(output_);
    ASSERT_TRUE(members.has_value());
    ASSERT_EQ(1u, members->size());
    EXPECT_EQ(data, (*members)[0]);
  }
}

TEST_F(GzipMemberWriterTest, IncompressibleMembersRoundTrip) {
  // Sizes either side of the sample, including one ending exactly on it.
  for (size_t size : {size_t{1024 * 1024 - 1}, size_t{1024 * 1024},
                      size_t{1024 * 1024 + 1}, size_t{5 * 1024 * 1024 + 7}}) {
    const std::string data = Incompressible(size);
    for (bool in_pieces : {false, true}) {
      SCOPED_TRACE(base::NumberToString(size) +
                   (in_pieces ? " in pieces" : " whole"));
      output_.clear();
      {
        GzipMemberWriter writer(Sink());
        WriteMember(writer, data, in_pieces);
        ASSERT_TRUE(writer.Finish());
      }
      const std::optional<std::vector<std::string>> members =
          InflateGzipMembers(output_);
      ASSERT_TRUE(members.has_value());
      ASSERT_EQ(1u, members->size());
      EXPECT_EQ(data, (*members)[0]);
    }
  }
}

}  // namespace
}  // namespace warc
