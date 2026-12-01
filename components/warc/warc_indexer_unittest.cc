// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "components/warc/warc_indexer.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/files/file.h"
#include "base/files/file_path.h"
#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/json/json_reader.h"
#include "base/strings/strcat.h"
#include "base/strings/string_number_conversions.h"
#include "base/test/bind.h"
#include "base/time/time.h"
#include "base/values.h"
#include "components/warc/gzip_member_writer.h"
#include "components/warc/warc_record.h"
#include "crypto/hash.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace warc {
namespace {

std::vector<uint8_t> ToBytes(std::string_view s) {
  return std::vector<uint8_t>(s.begin(), s.end());
}

std::vector<uint8_t> AsMember(base::span<const uint8_t> data) {
  std::vector<uint8_t> out;
  GzipMemberWriter writer(
      base::BindLambdaForTesting([&](base::span<const uint8_t> chunk) {
        out.insert(out.end(), chunk.begin(), chunk.end());
        return true;
      }));
  EXPECT_TRUE(writer.Write(data));
  EXPECT_TRUE(writer.Finish());
  return out;
}

// Bytes that do not compress, so that a record holding them takes more than
// one read to get through.
std::string Incompressible(size_t size) {
  std::string text;
  uint32_t state = 12345;
  while (text.size() < size) {
    state = state * 1103515245 + 12345;
    text.push_back(static_cast<char>(state >> 16));
  }
  return text;
}

// Where a record went, as the test wrote it.
struct Written {
  uint64_t offset = 0;
  uint64_t length = 0;
  std::string digest;
};

class WarcIndexerTest : public testing::Test {
 protected:
  void SetUp() override { ASSERT_TRUE(temp_dir_.CreateUniqueTempDir()); }

  Written Add(RecordType type,
              std::string_view url,
              std::string_view head,
              std::string_view body,
              std::string_view concurrent_to = std::string_view(),
              std::string_view record_id = std::string_view()) {
    RecordHeader header;
    header.type = type;
    header.target_uri = std::string(url);
    header.date = date_;
    header.concurrent_to = std::string(concurrent_to);
    header.record_id = std::string(record_id);
    std::vector<uint8_t> block = ToBytes(base::StrCat({head, body}));
    const std::vector<uint8_t> member = AsMember(
        SerializeRecord(header, block, head.size(), DigestAlgorithm::kSha1));
    Written written{
        archive_.size(), member.size(),
        base::StrCat(
            {"sha256:", base::HexEncodeLower(crypto::hash::Sha256(member))})};
    archive_.insert(archive_.end(), member.begin(), member.end());
    return written;
  }

  void AddWarcinfo() {
    RecordHeader header;
    header.type = RecordType::kWarcinfo;
    header.date = date_;
    const std::vector<uint8_t> block =
        BuildWarcinfoBlock({{"software", "test"}});
    const std::vector<uint8_t> member = AsMember(
        SerializeRecord(header, block, block.size(), DigestAlgorithm::kSha1));
    archive_.insert(archive_.end(), member.begin(), member.end());
  }

  WarcIndex Index(size_t drop_last_bytes = 0) {
    const base::FilePath path = temp_dir_.GetPath().AppendASCII("a.warc.gz");
    EXPECT_TRUE(base::WriteFile(
        path, base::span(archive_).first(archive_.size() - drop_last_bytes)));
    base::File file(path, base::File::FLAG_OPEN | base::File::FLAG_READ);
    return IndexWarc(file, "a.warc.gz");
  }

  // A line's key, time, and fields.
  struct Line {
    std::string key;
    std::string timestamp;
    base::DictValue fields;
  };

  static Line Parse(const std::string& line) {
    const size_t first = line.find(' ');
    const size_t second = line.find(' ', first + 1);
    std::optional<base::DictValue> fields = base::JSONReader::ReadDict(
        line.substr(second + 1), base::JSON_PARSE_RFC);
    EXPECT_TRUE(fields) << line;
    return {line.substr(0, first), line.substr(first + 1, second - first - 1),
            fields ? std::move(*fields) : base::DictValue()};
  }

  base::ScopedTempDir temp_dir_;
  std::vector<uint8_t> archive_;
  // 2026-11-18T09:30:15Z.
  const base::Time date_ = base::Time::UnixEpoch() + base::Seconds(1794994215);
};

TEST_F(WarcIndexerTest, IndexesEachResponseWhereItLies) {
  AddWarcinfo();
  constexpr char kRequestId[] =
      "<urn:uuid:11111111-1111-1111-1111-111111111111>";
  Add(RecordType::kRequest, "https://www.example.org/a",
      "GET /a HTTP/1.1\r\nHost: www.example.org\r\n"
      "Referer: https://www.example.org/\r\n\r\n",
      "", "", kRequestId);
  // Larger than a read, so that the records after it are found only if the
  // reading carries on from where this one ends.
  const std::string body = Incompressible(300 * 1024);
  const Written page =
      Add(RecordType::kResponse, "https://www.example.org/a",
          "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n\r\n",
          body, kRequestId);
  const Written image =
      Add(RecordType::kResponse, "https://www.example.org/b.png",
          "HTTP/1.1 404 Not Found\r\nContent-Type: image/png\r\n\r\n", "x");

  WarcIndex index = Index();
  EXPECT_EQ(archive_.size(), index.complete_length);
  ASSERT_EQ(2u, index.lines.size());

  Line line = Parse(index.lines[0]);
  EXPECT_EQ("org,example)/a", line.key);
  EXPECT_EQ("20261118093015", line.timestamp);
  EXPECT_EQ("https://www.example.org/a", *line.fields.FindString("url"));
  EXPECT_EQ("text/html", *line.fields.FindString("mime"));
  EXPECT_EQ("200", *line.fields.FindString("status"));
  EXPECT_EQ(base::NumberToString(page.offset),
            *line.fields.FindString("offset"));
  EXPECT_EQ(base::NumberToString(page.length),
            *line.fields.FindString("length"));
  EXPECT_EQ("a.warc.gz", *line.fields.FindString("filename"));
  EXPECT_EQ(page.digest, *line.fields.FindString("recordDigest"));
  EXPECT_TRUE(line.fields.FindString("digest")->starts_with("sha1:"));
  // Taken from the request written beside it.
  EXPECT_EQ("https://www.example.org/", *line.fields.FindString("referrer"));
  EXPECT_FALSE(line.fields.Find("method"));

  line = Parse(index.lines[1]);
  EXPECT_EQ("org,example)/b.png", line.key);
  EXPECT_EQ("404", *line.fields.FindString("status"));
  EXPECT_EQ(base::NumberToString(image.offset),
            *line.fields.FindString("offset"));
  EXPECT_FALSE(line.fields.Find("referrer"));
}

// A URL alone does not tell one POST from another, so what was sent goes into
// the key, as cdxj-indexer puts it there.
TEST_F(WarcIndexerTest, APostIsKeyedByWhatItSent) {
  constexpr char kRequestId[] =
      "<urn:uuid:22222222-2222-2222-2222-222222222222>";
  Add(RecordType::kRequest, "https://example.org/api",
      "POST /api HTTP/1.1\r\nHost: example.org\r\n"
      "Content-Type: application/x-www-form-urlencoded\r\n\r\n",
      "q=x", "", kRequestId);
  Add(RecordType::kResponse, "https://example.org/api",
      "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n", "{}",
      kRequestId);

  WarcIndex index = Index();
  ASSERT_EQ(1u, index.lines.size());
  Line line = Parse(index.lines[0]);
  EXPECT_EQ("org,example)/api?__wb_method=post&q=x", line.key);
  EXPECT_EQ("POST", *line.fields.FindString("method"));
  EXPECT_EQ("q=x", *line.fields.FindString("requestBody"));
}

// A request is joined only to the response written with it: the same URL is
// not enough.
TEST_F(WarcIndexerTest, ARequestIsJoinedOnlyToItsOwnResponse) {
  Add(RecordType::kRequest, "https://example.org/api",
      "POST /api HTTP/1.1\r\nContent-Type: text/plain\r\n\r\n", "a", "",
      "<urn:uuid:33333333-3333-3333-3333-333333333333>");
  Add(RecordType::kResponse, "https://example.org/api",
      "HTTP/1.1 200 OK\r\n\r\n", "",
      "<urn:uuid:44444444-4444-4444-4444-444444444444>");

  WarcIndex index = Index();
  ASSERT_EQ(1u, index.lines.size());
  EXPECT_EQ("org,example)/api", Parse(index.lines[0]).key);
}

TEST_F(WarcIndexerTest, ARevisitIsIndexedAsOne) {
  RecordHeader header;
  header.type = RecordType::kRevisit;
  header.target_uri = "https://example.org/";
  header.date = date_;
  header.profile =
      "http://netpreserve.org/warc/1.1/revisit/identical-payload-digest";
  const std::vector<uint8_t> block =
      ToBytes("HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n\r\n");
  const std::vector<uint8_t> member = AsMember(
      SerializeRecord(header, block, block.size(), DigestAlgorithm::kSha1));
  archive_.insert(archive_.end(), member.begin(), member.end());

  WarcIndex index = Index();
  ASSERT_EQ(1u, index.lines.size());
  Line line = Parse(index.lines[0]);
  EXPECT_EQ("warc/revisit", *line.fields.FindString("mime"));
  EXPECT_EQ("200", *line.fields.FindString("status"));
}

// An archive cut off partway through a record -- a capture the browser never
// finished writing -- is indexed up to its last whole record, and says where
// that ends.
TEST_F(WarcIndexerTest, StopsAtTheLastWholeRecord) {
  const Written first = Add(RecordType::kResponse, "https://example.org/1",
                            "HTTP/1.1 200 OK\r\n\r\n", "one");
  Add(RecordType::kResponse, "https://example.org/2", "HTTP/1.1 200 OK\r\n\r\n",
      Incompressible(100 * 1024));

  WarcIndex index = Index(/*drop_last_bytes=*/10);
  EXPECT_EQ(first.offset + first.length, index.complete_length);
  ASSERT_EQ(1u, index.lines.size());
  EXPECT_EQ("org,example)/1", Parse(index.lines[0]).key);
}

TEST_F(WarcIndexerTest, BytesThatAreNotGzipEndTheIndex) {
  const Written first = Add(RecordType::kResponse, "https://example.org/1",
                            "HTTP/1.1 200 OK\r\n\r\n", "one");
  const std::string junk = "not a gzip member";
  archive_.insert(archive_.end(), junk.begin(), junk.end());

  WarcIndex index = Index();
  EXPECT_EQ(first.length, index.complete_length);
  EXPECT_EQ(1u, index.lines.size());
}

// The browser's writer gives a response with no body no payload digest. The
// index gives it the one cdxj-indexer works out: the SHA-1 of nothing.
TEST_F(WarcIndexerTest, AResponseWithNoBodyIsGivenItsDigest) {
  Add(RecordType::kResponse, "https://example.org/pixel",
      "HTTP/1.1 204 No Content\r\n\r\n", "");

  WarcIndex index = Index();
  ASSERT_EQ(1u, index.lines.size());
  EXPECT_EQ("sha1:3I42H3S6NNFQ2MSVX7XZKYAYSCX5QBYJ",
            *Parse(index.lines[0]).fields.FindString("digest"));
}

// A POST whose body adds nothing to its key still says so.
TEST_F(WarcIndexerTest, APostThatSentNothingHasAnEmptyBody) {
  constexpr char kRequestId[] =
      "<urn:uuid:55555555-5555-5555-5555-555555555555>";
  Add(RecordType::kRequest, "https://example.org/api",
      "POST /api HTTP/1.1\r\nContent-Type: multipart/form-data; "
      "boundary=x\r\n\r\n",
      "", "", kRequestId);
  Add(RecordType::kResponse, "https://example.org/api",
      "HTTP/1.1 200 OK\r\n\r\n", "", kRequestId);

  WarcIndex index = Index();
  ASSERT_EQ(1u, index.lines.size());
  Line line = Parse(index.lines[0]);
  EXPECT_EQ("org,example)/api?__wb_method=post", line.key);
  EXPECT_EQ("", *line.fields.FindString("requestBody"));
}

}  // namespace
}  // namespace warc
