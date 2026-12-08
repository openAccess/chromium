// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "components/warc/wacz_collection.h"

#include <array>
#include <string>
#include <string_view>
#include <vector>

#include "base/files/file.h"
#include "base/files/file_path.h"
#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/functional/bind.h"
#include "base/strings/strcat.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/stringprintf.h"
#include "base/test/bind.h"
#include "components/warc/gzip_member_writer.h"
#include "components/warc/request_key.h"
#include "components/warc/surt.h"
#include "components/warc/warc_record.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "third_party/brotli/src/c/include/brotli/encode.h"
#include "third_party/zlib/google/zip.h"
#include "third_party/zstd/src/lib/zstd.h"
#include "url/gurl.h"

namespace warc {
namespace {

std::vector<uint8_t> ToBytes(std::string_view s) {
  return std::vector<uint8_t>(s.begin(), s.end());
}

std::string ToString(const std::vector<uint8_t>& bytes) {
  return std::string(bytes.begin(), bytes.end());
}

// Deflates `data` into one gzip member, as a ".warc.gz" holds each record.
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

// A page larger than any one buffer a decoder fills, so that decoding it takes
// more than one round.
std::string LargePage() {
  std::string page = "<html>";
  for (int i = 0; page.size() < 300 * 1024; ++i) {
    page += base::StrCat({"<p>paragraph ", base::NumberToString(i), "</p>"});
  }
  return page + "</html>";
}

// Builds a container the way the tooling does: records written by this code's
// own writer, an index over them keyed by this code's own SURT, and the whole
// lot zipped with the archives stored. A lookup that works here has gone
// through the entire path rather than a mock of it.
class WaczCollectionTest : public testing::Test {
 protected:
  void SetUp() override { ASSERT_TRUE(temp_dir_.CreateUniqueTempDir()); }

  // Adds a response for `url`, captured at `timestamp`. `head` begins with a
  // status line, whose code the index carries as the tooling's does.
  //
  // `digest`, when given, is the payload's digest as the index gives it, which
  // is what a revisit is matched to its payload by.
  void AddResponse(std::string_view url,
                   std::string_view timestamp,
                   std::string_view head,
                   std::string_view body,
                   std::string_view digest = "") {
    RecordHeader header;
    header.type = RecordType::kResponse;
    header.target_uri = std::string(url);

    std::vector<uint8_t> block = ToBytes(head);
    const std::vector<uint8_t> body_bytes = ToBytes(body);
    block.insert(block.end(), body_bytes.begin(), body_bytes.end());

    AddMember(url, timestamp, head.substr(9, 3), "", digest,
              AsMember(SerializeRecord(header, block, head.size(),
                                       DigestAlgorithm::kSha1)));
    pages_ += base::StrCat({"{\"url\": \"", url, "\", \"ts\": \"", timestamp,
                            "\", \"title\": \"Page ", url, "\"}\n"});
  }

  // Adds a revisit of `url`, captured at `timestamp`: `head`, a status line
  // and headers with no body, as a capture that found the payload already
  // held writes them -- with the blank line that ends them, or, as some
  // writers leave it, without. `refers_to` is the WARC fields saying where --
  // each ending in CRLF -- and `digest` the payload's, which the index carries
  // too.
  void AddRevisit(std::string_view url,
                  std::string_view timestamp,
                  std::string_view head,
                  std::string_view digest,
                  std::string_view refers_to) {
    const std::string record = base::StrCat(
        {"WARC/1.1\r\n"
         "WARC-Type: revisit\r\n"
         "WARC-Record-ID: <urn:uuid:7f4b2f8e-0d1c-4c55-9a1e-3b3f5d0c2a11>\r\n"
         "WARC-Date: 2026-01-01T12:00:00Z\r\n"
         "WARC-Target-URI: ",
         url,
         "\r\n"
         "WARC-Profile: "
         "http://netpreserve.org/warc/1.1/revisit/identical-payload-digest\r\n"
         "WARC-Payload-Digest: ",
         digest, "\r\n", refers_to,
         "Content-Type: application/http; msgtype=response\r\n"
         "Content-Length: ",
         base::NumberToString(head.size()), "\r\n\r\n", head, "\r\n\r\n"});
    AddMember(url, timestamp, head.substr(9, 3), "warc/revisit", digest,
              AsMember(ToBytes(record)));
  }

  // Appends a gzip member holding one record, and its line in the index.
  void AddMember(std::string_view url,
                 std::string_view timestamp,
                 std::string_view status,
                 std::string_view mime,
                 std::string_view digest,
                 const std::vector<uint8_t>& member) {
    // The index records where the member sits, which is only knowable while
    // the archive is being assembled.
    index_ += base::StrCat(
        {ToSurt(GURL(std::string(url))), " ", timestamp, " {\"url\": \"", url,
         "\", \"status\": \"", status, "\", \"length\": \"",
         base::NumberToString(member.size()), "\", \"offset\": \"",
         base::NumberToString(archive_.size()), "\", ",
         mime.empty() ? "" : base::StrCat({"\"mime\": \"", mime, "\", "}),
         digest.empty() ? "" : base::StrCat({"\"digest\": \"", digest, "\", "}),
         "\"filename\": \"test.warc.gz\"}\n"});
    archive_.insert(archive_.end(), member.begin(), member.end());
  }

  std::optional<WaczCollection> Build(bool with_index = true) {
    return WaczCollection::Open(base::File(
        Write(with_index), base::File::FLAG_OPEN | base::File::FLAG_READ));
  }

  // Writes the container and returns where it lies, for the callers that want
  // the file rather than a collection opened over it.
  base::FilePath Write(bool with_index = true) {
    const base::FilePath content = temp_dir_.GetPath().AppendASCII("content");
    const base::FilePath archive_dir = content.AppendASCII("archive");
    EXPECT_TRUE(base::CreateDirectory(archive_dir));
    EXPECT_TRUE(base::WriteFile(archive_dir.AppendASCII("test.warc.gz"),
                                base::span(archive_)));

    if (with_index) {
      const base::FilePath indexes = content.AppendASCII("indexes");
      EXPECT_TRUE(base::CreateDirectory(indexes));
      EXPECT_TRUE(base::WriteFile(indexes.AppendASCII("index.cdx.gz"),
                                  base::span(AsMember(ToBytes(index_)))));
    }

    const base::FilePath pages = content.AppendASCII("pages");
    EXPECT_TRUE(base::CreateDirectory(pages));
    EXPECT_TRUE(base::WriteFile(pages.AppendASCII("pages.jsonl"),
                                base::StrCat({kPagesHeaderLine, pages_})));

    const base::FilePath path = temp_dir_.GetPath().AppendASCII("c.wacz");
    EXPECT_TRUE(zip::Zip(content, path, /*include_hidden_files=*/false));
    return path;
  }

  static constexpr char kPagesHeaderLine[] =
      "{\"format\": \"json-pages-1.0\", \"id\": \"pages\"}\n";

  base::ScopedTempDir temp_dir_;
  std::vector<uint8_t> archive_;
  std::string index_;
  std::string pages_;
};

TEST_F(WaczCollectionTest, ServesAStoredResponse) {
  AddResponse("https://example.org/page", "20260101120000",
              "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n\r\n",
              "<html>archived</html>");

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());

  std::optional<ArchivedResponse> response =
      collection->Lookup(GURL("https://example.org/page"), "20260101120000");
  ASSERT_TRUE(response.has_value());

  EXPECT_EQ(200, response->headers->response_code());
  EXPECT_EQ("text/html", response->headers->GetNormalizedHeader("Content-Type"));
  EXPECT_EQ("<html>archived</html>", ToString(response->body));
  EXPECT_EQ("20260101120000", response->timestamp);
}

TEST_F(WaczCollectionTest, ABodyStoredEncodedComesBackDecoded) {
  // A capture keeps what arrived on the wire, which is why the digests mean
  // anything. Serving it is another matter: replay does not go through the
  // network service, so nothing between here and the page decodes a response.
  // Handed over as stored, a gzipped page arrives at the renderer as gzip and
  // is rendered as the binary it is -- which is exactly what the first replay
  // of a real site did.
  const std::vector<uint8_t> gzipped = AsMember(ToBytes("<html>gzipped</html>"));
  AddResponse("https://example.org/z", "20260101120000",
              "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n"
              "Content-Encoding: gzip\r\n\r\n",
              std::string_view(reinterpret_cast<const char*>(gzipped.data()),
                               gzipped.size()));

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());
  std::optional<ArchivedResponse> response =
      collection->Lookup(GURL("https://example.org/z"), "20260101120000");
  ASSERT_TRUE(response.has_value());

  EXPECT_EQ("<html>gzipped</html>", ToString(response->body));
  // And the headers describe what is now being sent, rather than what was
  // stored -- left alone they would have the page decode what is decoded.
  EXPECT_FALSE(response->headers->HasHeader("Content-Encoding"));
  EXPECT_EQ("20", response->headers->GetNormalizedHeader("Content-Length"));
}

TEST_F(WaczCollectionTest, ABodyStoredAsBrotliComesBackDecoded) {
  // Much of what a large site serves goes out as brotli rather than gzip.
  const std::string page = LargePage();
  AddResponse("https://example.org/br", "20260101120000",
              "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n"
              "Content-Encoding: br\r\n\r\n",
              AsBrotli(page));

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());
  std::optional<ArchivedResponse> response =
      collection->Lookup(GURL("https://example.org/br"), "20260101120000");
  ASSERT_TRUE(response.has_value());

  EXPECT_EQ(page, ToString(response->body));
  EXPECT_FALSE(response->headers->HasHeader("Content-Encoding"));
  EXPECT_EQ(base::NumberToString(page.size()),
            response->headers->GetNormalizedHeader("Content-Length"));
}

TEST_F(WaczCollectionTest, ABodyStoredAsZstdComesBackDecoded) {
  const std::string page = LargePage();
  AddResponse("https://example.org/zstd", "20260101120000",
              "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n"
              "Content-Encoding: zstd\r\n\r\n",
              AsZstd(page));

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());
  std::optional<ArchivedResponse> response =
      collection->Lookup(GURL("https://example.org/zstd"), "20260101120000");
  ASSERT_TRUE(response.has_value());

  EXPECT_EQ(page, ToString(response->body));
  EXPECT_FALSE(response->headers->HasHeader("Content-Encoding"));
  EXPECT_EQ(base::NumberToString(page.size()),
            response->headers->GetNormalizedHeader("Content-Length"));
}

TEST_F(WaczCollectionTest, ATruncatedBodyIsNotServed) {
  // A capture cut off mid-body decodes as far as it goes and then stops; what
  // it decodes to is not the page.
  const std::string brotli = AsBrotli(LargePage());
  const std::string zstd = AsZstd(LargePage());
  AddResponse("https://example.org/br", "20260101120000",
              "HTTP/1.1 200 OK\r\nContent-Encoding: br\r\n\r\n",
              std::string_view(brotli).substr(0, brotli.size() / 2));
  AddResponse("https://example.org/zstd", "20260101120000",
              "HTTP/1.1 200 OK\r\nContent-Encoding: zstd\r\n\r\n",
              std::string_view(zstd).substr(0, zstd.size() / 2));

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());
  EXPECT_FALSE(
      collection->Lookup(GURL("https://example.org/br"), "20260101120000")
          .has_value());
  EXPECT_FALSE(
      collection->Lookup(GURL("https://example.org/zstd"), "20260101120000")
          .has_value());
}

TEST_F(WaczCollectionTest, AnEncodedResponseWithNoBodyIsServed) {
  // A redirect names the coding its body would have had, and has none: an
  // empty stream to every decoder, and still the redirect the page followed.
  AddResponse("https://example.org/moved", "20260101120000",
              "HTTP/1.1 301 Moved Permanently\r\n"
              "Location: https://example.org/\r\n"
              "Content-Encoding: br\r\n\r\n",
              "");

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());
  std::optional<ArchivedResponse> response =
      collection->Lookup(GURL("https://example.org/moved"), "20260101120000");
  ASSERT_TRUE(response.has_value());
  EXPECT_EQ(301, response->headers->response_code());
  EXPECT_TRUE(response->body.empty());
  EXPECT_FALSE(response->headers->HasHeader("Content-Encoding"));
}

TEST_F(WaczCollectionTest, ABodyInAnEncodingWeCannotDecodeIsNotServed) {
  // Better nothing than bytes the page will misread as content.
  AddResponse("https://example.org/lzw", "20260101120000",
              "HTTP/1.1 200 OK\r\nContent-Encoding: compress\r\n\r\n",
              "not really compressed");

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());
  EXPECT_FALSE(
      collection->Lookup(GURL("https://example.org/lzw"), "20260101120000")
          .has_value());
}

TEST_F(WaczCollectionTest, AUrlSharingItsKeyIsAnsweredWithItsOwnCapture) {
  // SURT files both under "org,example)/", and the site sent the browser from
  // one to the other in the same second. Each must get its own answer: the
  // redirect for the second would send the page back to it without end.
  AddResponse("https://example.org/", "20260101120000",
              "HTTP/1.1 301 Moved Permanently\r\n"
              "Location: https://www.example.org/\r\n\r\n",
              "");
  AddResponse("https://www.example.org/", "20260101120000",
              "HTTP/1.1 200 OK\r\n\r\n", "the page");

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());
  std::optional<ArchivedResponse> page =
      collection->Lookup(GURL("https://www.example.org/"), "20260101120000");
  ASSERT_TRUE(page.has_value());
  EXPECT_EQ(200, page->headers->response_code());
  EXPECT_EQ("the page", ToString(page->body));

  std::optional<ArchivedResponse> redirect =
      collection->Lookup(GURL("https://example.org/"), "20260101120000");
  ASSERT_TRUE(redirect.has_value());
  EXPECT_EQ(301, redirect->headers->response_code());
}

TEST_F(WaczCollectionTest, FindsARecordHoweverTheUrlIsWritten) {
  AddResponse("https://example.org/a?b=2&a=1", "20260101120000",
              "HTTP/1.1 200 OK\r\n\r\n", "body");

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());

  // The same request, spelled differently. Without the transform in the
  // lookup path each of these would miss a record the archive holds.
  for (const char* url : {
           "https://example.org/a?b=2&a=1",
           "https://example.org/a?a=1&b=2",
           "http://www.example.org/a?A=1&B=2",
           "https://example.org:443/a/?b=2&a=1#frag",
       }) {
    SCOPED_TRACE(url);
    std::optional<ArchivedResponse> response =
        collection->Lookup(GURL(url), "20260101120000");
    ASSERT_TRUE(response.has_value());
    EXPECT_EQ("body", ToString(response->body));
  }
}

TEST_F(WaczCollectionTest, ServesTheCaptureNearestTheMomentAsked) {
  AddResponse("https://example.org/p", "20260101000000",
              "HTTP/1.1 200 OK\r\n\r\n", "january");
  AddResponse("https://example.org/p", "20260601000000",
              "HTTP/1.1 200 OK\r\n\r\n", "june");

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());

  EXPECT_EQ("january", ToString(collection
                                    ->Lookup(GURL("https://example.org/p"),
                                             "20260201000000")
                                    ->body));
  EXPECT_EQ("june", ToString(collection
                                 ->Lookup(GURL("https://example.org/p"),
                                          "20260501000000")
                                 ->body));
}

TEST_F(WaczCollectionTest, WhatIsNotArchivedIsNotServed) {
  AddResponse("https://example.org/have", "20260101120000",
              "HTTP/1.1 200 OK\r\n\r\n", "body");

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());

  // A miss is a miss. There is nothing here to fall back to, which is the
  // point: a page that reaches for something the archive lacks has to be
  // seen to be missing it, not quietly given the live web instead.
  EXPECT_FALSE(collection
                   ->Lookup(GURL("https://example.org/have-not"),
                            "20260101120000")
                   .has_value());
  EXPECT_FALSE(
      collection->Lookup(GURL("https://other.example/"), "20260101120000")
          .has_value());
  EXPECT_FALSE(collection->Lookup(GURL("about:blank"), "20260101120000")
                   .has_value());
}

TEST_F(WaczCollectionTest, ReadsThePagesTheCaptureVisited) {
  AddResponse("https://example.org/one", "20260101120000",
              "HTTP/1.1 200 OK\r\n\r\n", "1");
  AddResponse("https://example.org/two", "20260101120001",
              "HTTP/1.1 200 OK\r\n\r\n", "2");

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());

  // Replay has to start somewhere, and this is the only record of which of
  // the archive's URLs were pages rather than what hung off them.
  ASSERT_EQ(2u, collection->pages().size());
  EXPECT_EQ("https://example.org/one", collection->pages()[0].url);
  EXPECT_EQ("20260101120000", collection->pages()[0].timestamp);
  EXPECT_EQ("Page https://example.org/one", collection->pages()[0].title);
  // The line declaring the format is not a page.
  EXPECT_EQ("https://example.org/two", collection->pages()[1].url);
}

// A capture lists every page the browser landed on, including the moment a
// site turned it away -- a bot check answering 401, which reloads the same URL
// once satisfied. Replayed, that reload gets the same 401, so a visit has to
// begin at the page the site let the browser in to.
TEST_F(WaczCollectionTest, AVisitLandsWhereTheSiteLetTheBrowserIn) {
  AddResponse("https://example.org/", "20260101120000",
              "HTTP/1.1 401 Unauthorized\r\n\r\n", "checking your device");
  AddResponse("https://example.org/", "20260101120003",
              "HTTP/1.1 200 OK\r\n\r\n", "front page");
  AddResponse("https://example.org/", "20260101120030",
              "HTTP/1.1 200 OK\r\n\r\n", "front page again");

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());

  EXPECT_EQ("20260101120003",
            collection->LandingMoment(GURL("https://example.org/")));
}

// A page the site only ever refused is still the page that was captured, and
// the first of them is still where the capture was there.
TEST_F(WaczCollectionTest, AVisitTheSiteNeverLetInLandsAtItsFirstPage) {
  AddResponse("https://example.org/gone", "20260101120000",
              "HTTP/1.1 404 Not Found\r\n\r\n", "not here");
  AddResponse("https://example.org/gone", "20260101120005",
              "HTTP/1.1 404 Not Found\r\n\r\n", "still not here");

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());

  EXPECT_EQ("20260101120000",
            collection->LandingMoment(GURL("https://example.org/gone")));
}

TEST_F(WaczCollectionTest, AVisitToNoListedPageHasNoMoment) {
  AddResponse("https://example.org/", "20260101120000",
              "HTTP/1.1 200 OK\r\n\r\n", "front page");

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());

  EXPECT_EQ("", collection->LandingMoment(GURL("https://other.example/")));
}

// A bot check's reload, replayed, asks again at the moment it was refused.
// Given the refusal again it would reload without end, so it is given the page
// the site let the browser into, though that came later.
TEST_F(WaczCollectionTest, APageIsAnsweredWhereTheSiteLetTheBrowserIn) {
  const std::vector<std::string> refusals = {
      "401 Unauthorized", "403 Forbidden", "429 Too Many Requests"};
  for (const std::string& refusal : refusals) {
    const std::string url = "https://example.org/" + refusal.substr(0, 3);
    AddResponse(url, "20260101120020",
                base::StrCat({"HTTP/1.1 ", refusal, "\r\n\r\n"}),
                "checking your device");
    AddResponse(url, "20260101120023", "HTTP/1.1 200 OK\r\n\r\n", "front page");
  }

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());
  for (const std::string& refusal : refusals) {
    SCOPED_TRACE(refusal);
    std::optional<ArchivedResponse> page = collection->Lookup(
        GURL("https://example.org/" + refusal.substr(0, 3)), "20260101120001");
    ASSERT_TRUE(page.has_value());
    EXPECT_EQ(200, page->headers->response_code());
    EXPECT_EQ("front page", ToString(page->body));
  }
}

// So is a page asked for in words of its own -- here a clock reading -- which
// is answered by a capture differing only in those.
TEST_F(WaczCollectionTest,
       APageAskedAnewIsAnsweredWhereTheSiteLetTheBrowserIn) {
  AddResponse("https://example.org/?t=1767268820", "20260101120020",
              "HTTP/1.1 401 Unauthorized\r\n\r\n", "checking your device");
  AddResponse("https://example.org/?t=1767268823", "20260101120023",
              "HTTP/1.1 200 OK\r\n\r\n", "front page");

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());
  std::optional<ArchivedResponse> page = collection->Lookup(
      GURL("https://example.org/?t=1767268801"), "20260101120001");
  ASSERT_TRUE(page.has_value());
  EXPECT_EQ("front page", ToString(page->body));
}

// A page the site only ever refused is still what the capture holds of it.
TEST_F(WaczCollectionTest, APageTheSiteOnlyRefusedIsServedAsRefused) {
  AddResponse("https://example.org/", "20260101120020",
              "HTTP/1.1 403 Forbidden\r\n\r\n", "go away");

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());
  std::optional<ArchivedResponse> page =
      collection->Lookup(GURL("https://example.org/"), "20260101120001");
  ASSERT_TRUE(page.has_value());
  EXPECT_EQ(403, page->headers->response_code());
}

// Only a refusal gives way. A page that was not there yet is what the site said
// of it at that moment.
TEST_F(WaczCollectionTest, APageThatWasNotThereIsServedAsNotThere) {
  AddResponse("https://example.org/story", "20260101120020",
              "HTTP/1.1 404 Not Found\r\n\r\n", "not yet");
  AddResponse("https://example.org/story", "20260101120023",
              "HTTP/1.1 200 OK\r\n\r\n", "published");

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());
  std::optional<ArchivedResponse> page =
      collection->Lookup(GURL("https://example.org/story"), "20260101120001");
  ASSERT_TRUE(page.has_value());
  EXPECT_EQ("not yet", ToString(page->body));
}

// What a page fetches is answered as it was told, refusal and all: a 401 from
// an API before signing in is what the page went on from.
TEST_F(WaczCollectionTest, WhatAPageFetchesIsAnsweredAsItWasTold) {
  AddResponse("https://example.org/api/me", "20260101120020",
              "HTTP/1.1 401 Unauthorized\r\n\r\n", "{}");
  AddResponse("https://example.org/api/me", "20260101120023",
              "HTTP/1.1 200 OK\r\n\r\n", "{\"name\": \"someone\"}");

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());
  ReplayRequest request;
  request.url = GURL("https://example.org/api/me");
  request.accept_closest = true;
  std::optional<ArchivedResponse> response =
      collection->Lookup(request, "20260101120001");
  ASSERT_TRUE(response.has_value());
  EXPECT_EQ(401, response->headers->response_code());
}

// The page's own URL still comes first. Another URL filed under its key is as
// a rule a redirect to it, and answering a refused page with that sends it
// back to be refused: the same loop by another way.
TEST_F(WaczCollectionTest, ARefusedPageIsNotAnsweredWithARedirectToItself) {
  AddResponse("https://example.org/", "20260101120020",
              "HTTP/1.1 301 Moved Permanently\r\n"
              "Location: https://www.example.org/\r\n\r\n",
              "");
  AddResponse("https://www.example.org/", "20260101120020",
              "HTTP/1.1 401 Unauthorized\r\n\r\n", "checking your device");

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());
  std::optional<ArchivedResponse> page =
      collection->Lookup(GURL("https://www.example.org/"), "20260101120020");
  ASSERT_TRUE(page.has_value());
  EXPECT_EQ(401, page->headers->response_code());
}

// Asking what an archive holds is a smaller question than being ready to
// answer for it: a browser has to know which URL to land on before it opens
// the archive to serve, and reading the whole index to find that out would be
// work done for nothing.
TEST_F(WaczCollectionTest, ReadsThePageListWithoutOpeningACollection) {
  AddResponse("https://example.org/one", "20260101120000",
              "HTTP/1.1 200 OK\r\n\r\n", "1");
  AddResponse("https://example.org/two", "20260101120001",
              "HTTP/1.1 200 OK\r\n\r\n", "2");

  const std::vector<PageEntry> pages = ReadPageList(
      base::File(Write(), base::File::FLAG_OPEN | base::File::FLAG_READ));

  ASSERT_EQ(2u, pages.size());
  EXPECT_EQ("https://example.org/one", pages[0].url);
  EXPECT_EQ("20260101120000", pages[0].timestamp);
  EXPECT_EQ("https://example.org/two", pages[1].url);
}

// An index is what a collection cannot do without; a page list is read
// straight out of the container and does not care whether one is there.
TEST_F(WaczCollectionTest, ReadsThePageListOfAContainerWithNoIndex) {
  AddResponse("https://example.org/one", "20260101120000",
              "HTTP/1.1 200 OK\r\n\r\n", "1");

  EXPECT_FALSE(Build(/*with_index=*/false).has_value());

  const std::vector<PageEntry> pages =
      ReadPageList(base::File(Write(/*with_index=*/false),
                              base::File::FLAG_OPEN | base::File::FLAG_READ));
  ASSERT_EQ(1u, pages.size());
  EXPECT_EQ("https://example.org/one", pages[0].url);
}

// Nothing to land on, rather than an error to handle: a caller opens no tab.
TEST_F(WaczCollectionTest, APageListIsEmptyWhenThereIsNoContainerToRead) {
  EXPECT_TRUE(
      ReadPageList(base::File(temp_dir_.GetPath().AppendASCII("absent.wacz"),
                              base::File::FLAG_OPEN | base::File::FLAG_READ))
          .empty());
}

TEST_F(WaczCollectionTest, APagesTimeIsAcceptedAsWrittenInThePageList) {
  AddResponse("https://example.org/p", "20260101000000",
              "HTTP/1.1 200 OK\r\n\r\n", "january");
  AddResponse("https://example.org/p", "20260601000000",
              "HTTP/1.1 200 OK\r\n\r\n", "june");

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());

  // A WACZ spells a time one way in its index and another in its page list,
  // so replaying a page means handing back a time in the wrong form. Passed
  // through unconverted it matches no capture at all and quietly yields the
  // earliest one, which is the sort of miss nobody notices.
  std::optional<ArchivedResponse> response =
      collection->Lookup(GURL("https://example.org/p"), "2026-06-01T00:00:00Z");
  ASSERT_TRUE(response.has_value());
  EXPECT_EQ("june", ToString(response->body));

  EXPECT_EQ("20260601000000", ToIndexTimestamp("2026-06-01T00:00:00Z"));
  EXPECT_EQ("20260601000000", ToIndexTimestamp("20260601000000"));
}

TEST_F(WaczCollectionTest, AnIndexOutOfOrderIsStillSearchable) {
  // A lookup searches the index, so an index that is not sorted does not fail
  // -- it quietly fails to find records the archive holds. These are added in
  // an order that puts the keys the wrong way round.
  AddResponse("https://example.org/old", "20260101120000",
              "HTTP/1.1 200 OK\r\n\r\n", "older");
  AddResponse("https://example.org/new", "20260101120000",
              "HTTP/1.1 200 OK\r\n\r\n", "newer");

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());

  EXPECT_EQ("older", ToString(collection
                                  ->Lookup(GURL("https://example.org/old"),
                                           "20260101120000")
                                  ->body));
  EXPECT_EQ("newer", ToString(collection
                                  ->Lookup(GURL("https://example.org/new"),
                                           "20260101120000")
                                  ->body));
}

TEST_F(WaczCollectionTest, AContainerWithNoIndexCannotBeServed) {
  AddResponse("https://example.org/p", "20260101120000",
              "HTTP/1.1 200 OK\r\n\r\n", "body");

  // Without an index, finding a record means reading every archive in the
  // container -- which is the work the index exists to avoid, and not work a
  // page load can wait for.
  EXPECT_FALSE(Build(/*with_index=*/false).has_value());
}

// The same stylesheet under two URLs, as ArchiveWeb.page writes it: the first
// stored, the second a revisit pointing back at it.
TEST_F(WaczCollectionTest, ARevisitIsAnsweredWithThePayloadItRefersTo) {
  AddResponse("https://cdn.example.org/fonts.c851.css", "20260101120000",
              "HTTP/1.1 200 OK\r\nContent-Type: text/css\r\n\r\n",
              "@font-face{}", "sha-256:e7a90e");
  AddRevisit("https://cdn.example.org/fonts.css", "20260101120005",
             "HTTP/1.1 200 OK\r\n"
             "Content-Type: text/css; charset=utf-8\r\n"
             "Access-Control-Allow-Origin: *\r\n"
             "Content-Length: 0\r\n\r\n",
             "sha-256:e7a90e",
             "WARC-Refers-To-Target-URI: https://cdn.example.org/fonts.c851.css"
             "\r\n"
             "WARC-Refers-To-Date: 2026-01-01T12:00:00.123Z\r\n");

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());
  std::optional<ArchivedResponse> response = collection->Lookup(
      GURL("https://cdn.example.org/fonts.css"), "20260101120005");

  ASSERT_TRUE(response.has_value());
  EXPECT_EQ(200, response->headers->response_code());
  EXPECT_EQ("@font-face{}", ToString(response->body));
  // The revisit's own headers, which for another URL may allow what the
  // original's did not; but the length is the body's, whatever it said.
  EXPECT_EQ("*", response->headers->GetNormalizedHeader(
                     "Access-Control-Allow-Origin"));
  EXPECT_EQ("text/css; charset=utf-8",
            response->headers->GetNormalizedHeader("Content-Type"));
  EXPECT_EQ("12", response->headers->GetNormalizedHeader("Content-Length"));
  // And it is the revisit's capture that answered.
  EXPECT_EQ("https://cdn.example.org/fonts.css", response->url);
  EXPECT_EQ("20260101120005", response->timestamp);
}

// A crawler that finds a page unchanged since it last came writes a revisit
// of the same URL, and need say no more about where the payload is.
TEST_F(WaczCollectionTest, ARevisitOfItsOwnURLNeedsNoTarget) {
  AddResponse("https://example.org/page", "20260101120000",
              "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n\r\n",
              "<html>first</html>", "sha1:AAAA");
  AddRevisit("https://example.org/page", "20260201120000",
             "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n", "sha1:AAAA", "");

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());
  std::optional<ArchivedResponse> response =
      collection->Lookup(GURL("https://example.org/page"), "20260201120000");

  ASSERT_TRUE(response.has_value());
  EXPECT_EQ("<html>first</html>", ToString(response->body));
  EXPECT_EQ("20260201120000", response->timestamp);
}

TEST_F(WaczCollectionTest, ARevisitsBodyIsTheOriginalDecoded) {
  const std::vector<uint8_t> gzipped =
      AsMember(ToBytes("<html>gzipped</html>"));
  AddResponse("https://example.org/z", "20260101120000",
              "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n"
              "Content-Encoding: gzip\r\n\r\n",
              std::string(gzipped.begin(), gzipped.end()), "sha1:GZ");
  AddRevisit("https://example.org/z", "20260101120009",
             "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n"
             "Content-Encoding: gzip\r\nContent-Length: 0\r\n",
             "sha1:GZ", "");

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());
  std::optional<ArchivedResponse> response =
      collection->Lookup(GURL("https://example.org/z"), "20260101120009");

  ASSERT_TRUE(response.has_value());
  EXPECT_EQ("<html>gzipped</html>", ToString(response->body));
  EXPECT_FALSE(response->headers->HasHeader("Content-Encoding"));
  EXPECT_EQ("20", response->headers->GetNormalizedHeader("Content-Length"));
}

// "Not modified" was said to a browser that had the page in its cache; the
// page it went on to show is the original.
TEST_F(WaczCollectionTest, ANotModifiedRevisitIsAnsweredAsTheOriginal) {
  AddResponse("https://example.org/page", "20260101120000",
              "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n\r\n",
              "<html>cached</html>", "sha1:CC");
  AddRevisit("https://example.org/page", "20260101130000",
             "HTTP/1.1 304 Not Modified\r\nETag: \"1\"\r\n", "sha1:CC",
             "WARC-Refers-To-Target-URI: https://example.org/page\r\n"
             "WARC-Refers-To-Date: 2026-01-01T12:00:00Z\r\n");

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());
  std::optional<ArchivedResponse> response =
      collection->Lookup(GURL("https://example.org/page"), "20260101130000");

  ASSERT_TRUE(response.has_value());
  EXPECT_EQ(200, response->headers->response_code());
  EXPECT_EQ("text/html",
            response->headers->GetNormalizedHeader("Content-Type"));
  EXPECT_EQ("<html>cached</html>", ToString(response->body));
}

// The digest says which capture holds the payload, over the time the revisit
// gives: a capture nearer that time with other bytes is another payload.
TEST_F(WaczCollectionTest, ARevisitIsAnsweredOnlyByItsOwnPayload) {
  AddResponse("https://example.org/a.js", "20260101120000",
              "HTTP/1.1 200 OK\r\n\r\n", "same", "sha1:SAME");
  AddResponse("https://example.org/a.js", "20260101120100",
              "HTTP/1.1 200 OK\r\n\r\n", "changed", "sha1:CHANGED");
  AddRevisit("https://example.org/b.js", "20260101120100",
             "HTTP/1.1 200 OK\r\n", "sha1:SAME",
             "WARC-Refers-To-Target-URI: https://example.org/a.js\r\n"
             "WARC-Refers-To-Date: 2026-01-01T12:01:00Z\r\n");

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());
  EXPECT_EQ("same", ToString(collection
                                 ->Lookup(GURL("https://example.org/b.js"),
                                          "20260101120100")
                                 ->body));
}

// An older crawler deduplicated across URLs and kept only the digest.
TEST_F(WaczCollectionTest, ARevisitNamingNoTargetIsFoundByItsDigest) {
  AddResponse("https://example.org/logo.png", "20260101120000",
              "HTTP/1.1 200 OK\r\nContent-Type: image/png\r\n\r\n", "PNG",
              "sha1:LOGO");
  AddRevisit("https://mirror.example.net/logo.png", "20260301120000",
             "HTTP/1.1 200 OK\r\nContent-Type: image/png\r\n", "sha1:LOGO", "");

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());
  std::optional<ArchivedResponse> response = collection->Lookup(
      GURL("https://mirror.example.net/logo.png"), "20260301120000");

  ASSERT_TRUE(response.has_value());
  EXPECT_EQ("PNG", ToString(response->body));
}

TEST_F(WaczCollectionTest, ARevisitWhosePayloadIsNotHeldAnswersNothing) {
  AddResponse("https://example.org/other", "20260101120000",
              "HTTP/1.1 200 OK\r\n\r\n", "other", "sha1:OTHER");
  AddRevisit("https://example.org/gone", "20260101120000",
             "HTTP/1.1 200 OK\r\n", "sha1:GONE",
             "WARC-Refers-To-Target-URI: https://example.org/elsewhere\r\n"
             "WARC-Refers-To-Date: 2026-01-01T12:00:00Z\r\n");

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());
  EXPECT_FALSE(
      collection->Lookup(GURL("https://example.org/gone"), "20260101120000")
          .has_value());
}

// Two requests to one API, alike for longer than a key holds and differing
// only after -- YouTube asking for two videos -- share a key; replay tells
// them apart by the whole of what each sent.
TEST_F(WaczCollectionTest, CapturesSharingACutKeyAreToldApartByTheirBodies) {
  std::string context;
  for (int i = 0; context.size() < 8000; ++i) {
    base::StrAppend(&context,
                    {"\"field", base::NumberToString(i), "\":\"value\","});
  }
  const auto body = [&](std::string_view video) {
    return base::StrCat({"{", context, "\"videoId\":\"", video, "\"}"});
  };
  const GURL url("https://www.youtube.com/youtubei/v1/get_watch");
  const std::string key =
      RequestKey(url, "POST", "application/json", body("first"));
  ASSERT_EQ(key, RequestKey(url, "POST", "application/json", body("second")));

  for (std::string_view video : {"first", "second"}) {
    const std::string response = base::StrCat({"video ", video});
    RecordHeader header;
    header.type = RecordType::kResponse;
    header.target_uri = url.spec();
    const std::string head = "HTTP/1.1 200 OK\r\n\r\n";
    std::vector<uint8_t> block = ToBytes(head);
    const std::vector<uint8_t> response_bytes = ToBytes(response);
    block.insert(block.end(), response_bytes.begin(), response_bytes.end());
    const std::vector<uint8_t> member = AsMember(
        SerializeRecord(header, block, head.size(), DigestAlgorithm::kSha1));
    index_ += base::StrCat(
        {key, " 2026010112000", video == "first" ? "0" : "5", " {\"url\": \"",
         url.spec(),
         "\", \"status\": \"200\", "
         "\"method\": \"POST\", \"requestBodyFull\": \"",
         FullRequestBodyQuery("application/json", body(video)),
         "\", \"length\": \"", base::NumberToString(member.size()),
         "\", \"offset\": \"", base::NumberToString(archive_.size()),
         "\", \"filename\": \"test.warc.gz\"}\n"});
    archive_.insert(archive_.end(), member.begin(), member.end());
  }

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());
  for (std::string_view video : {"first", "second"}) {
    ReplayRequest request;
    request.url = url;
    request.method = "POST";
    request.content_type = "application/json";
    // Sent from a replay, the start differs from both captures' -- another
    // window, another time -- so the key matches neither.
    std::string replayed = body(video);
    constexpr std::string_view kStart = "\"field0\":\"value\"";
    replayed.replace(replayed.find(kStart), kStart.size(),
                     "\"field0\":\"other\"");
    request.body = replayed;
    // Nearer the other's capture, so time alone would choose wrongly once.
    std::optional<ArchivedResponse> response = collection->Lookup(
        request, video == "first" ? "20260101120004" : "20260101120001");
    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(base::StrCat({"video ", video}), ToString(response->body));
  }
}

// A page that adds to its own address and reloads -- YouTube re-rendering in
// the theme the browser prefers -- is answered by the capture of the address
// it added to; but not by one of another page, nor by a redirect.
TEST_F(WaczCollectionTest, APageThatAddsToItsAddressIsAnsweredByWhatItAddedTo) {
  AddResponse("https://video.test/watch?v=abc", "20260101120000",
              "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n\r\n",
              "<html>abc</html>");
  AddResponse("https://video.test/results?q=prof+g", "20260101120000",
              "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n\r\n",
              "<html>results</html>");
  AddResponse("https://video.test/moved?v=abc", "20260101120000",
              "HTTP/1.1 302 Found\r\nLocation: /moved?v=abc&x=1\r\n\r\n", "");

  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());
  ReplayRequest added;
  added.url = GURL("https://video.test/watch?v=abc&themeRefresh=1");
  std::optional<ArchivedResponse> response =
      collection->Lookup(added, "20260101120000");
  ASSERT_TRUE(response.has_value());
  EXPECT_EQ("<html>abc</html>", ToString(response->body));

  // Written out again by the page, its values escaped another way.
  ReplayRequest rewritten;
  rewritten.url = GURL("https://video.test/results?q=prof%20g&themeRefresh=1");
  response = collection->Lookup(rewritten, "20260101120000");
  ASSERT_TRUE(response.has_value());
  EXPECT_EQ("<html>results</html>", ToString(response->body));

  ReplayRequest another;
  another.url = GURL("https://video.test/watch?v=xyz&themeRefresh=1");
  EXPECT_FALSE(collection->Lookup(another, "20260101120000").has_value());

  ReplayRequest past_redirect;
  past_redirect.url = GURL("https://video.test/moved?v=abc&x=1");
  EXPECT_FALSE(collection->Lookup(past_redirect, "20260101120000").has_value());
}

namespace {

std::string Varint(uint64_t value) {
  std::string out;
  do {
    uint8_t byte = value & 0x7f;
    value >>= 7;
    out.push_back(static_cast<char>(value ? byte | 0x80 : byte));
  } while (value);
  return out;
}

// A protobuf field: `number` with a varint, or with a message.
std::string Field(int number, uint64_t value) {
  return Varint(static_cast<uint64_t>(number) << 3) + Varint(value);
}
std::string Field(int number, const std::string& message) {
  return Varint((static_cast<uint64_t>(number) << 3) | 2) +
         Varint(message.size()) + message;
}

// As YouTube's player asks for its video: the format it wants, where it is,
// and the segment it has buffered to.
std::string StreamRequest(int format, int position_ms, int buffered_to) {
  return Field(1, Field(28, position_ms) +
                      Field(38, Field(4, Field(1, format))) +
                      Field(3, Field(1, format) + Field(5, buffered_to)));
}

}  // namespace

// Three responses of a stream, as YouTube's player asks for them (see
// StreamRequest()): one URL again and again, counting its requests, its body
// saying what it has in more ways than ever match exactly.
class WaczCollectionStreamTest : public WaczCollectionTest {
 protected:
  // Each playback numbered anew by its player ("cpn"), the capture's one way
  // and the replay's another.
  static GURL StreamUrl(int count, std::string_view playback = "AbCdEf012345") {
    return GURL(base::StringPrintf(
        "https://rr1.googlevideo.test/videoplayback?cpn=%s&id=x&rn=%d&ump=1",
        std::string(playback).c_str(), count));
  }

  // Captures "chunk 0" to "chunk 2", the player counting from `first_count`.
  void AddStream(int first_count) {
    const std::array<std::string_view, 3> answers = {"chunk 0", "chunk 1",
                                                     "chunk 2"};
    for (int i = 0; i < 3; ++i) {
      const GURL url = StreamUrl(first_count + i);
      const std::string body = StreamRequest(251, i * 5000, i);
      RecordHeader header;
      header.type = RecordType::kResponse;
      header.target_uri = url.spec();
      const std::string head = "HTTP/1.1 200 OK\r\n\r\n";
      std::vector<uint8_t> block = ToBytes(head);
      const std::vector<uint8_t> answer = ToBytes(answers[i]);
      block.insert(block.end(), answer.begin(), answer.end());
      const std::vector<uint8_t> member = AsMember(
          SerializeRecord(header, block, head.size(), DigestAlgorithm::kSha1));
      index_ += base::StrCat(
          {RequestKey(url, "POST", "application/x-protobuf", body), " ",
           base::StringPrintf("2026010112000%d", i), " {\"url\": \"",
           url.spec(),
           "\", \"status\": \"200\", "
           "\"method\": \"POST\", \"requestBody\": \"",
           RequestBodyQuery("application/x-protobuf", body),
           "\", \"length\": \"", base::NumberToString(member.size()),
           "\", \"offset\": \"", base::NumberToString(archive_.size()),
           "\", \"filename\": \"test.warc.gz\"}\n"});
      archive_.insert(archive_.end(), member.begin(), member.end());
    }
  }

  // What `collection` answers the replay's player with for its request
  // `count`, made at `position`.
  static std::string Answer(WaczCollection& collection,
                            int count,
                            int position) {
    ReplayRequest request;
    request.url = StreamUrl(count, "zYxWvU987654");
    request.method = "POST";
    request.content_type = "application/x-protobuf";
    // Never what the capture sent: the player has nothing buffered in the
    // way it had, and is never quite where it was.
    request.body = StreamRequest(251, position + 37, 0);
    std::optional<ArchivedResponse> response =
        collection.Lookup(request, "20260101120000");
    return response ? ToString(response->body) : std::string("none");
  }
};

// Each request is answered by the next response the capture had, in order;
// and a player begun again, counting from lower, begins again.
TEST_F(WaczCollectionStreamTest, AStreamIsFollowedRequestByRequest) {
  AddStream(62);
  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());

  EXPECT_EQ("chunk 0", Answer(*collection, 5, 0));
  EXPECT_EQ("chunk 1", Answer(*collection, 6, 4000));
  EXPECT_EQ("chunk 2", Answer(*collection, 7, 9000));
  // Past what the capture had: nothing, not the last again.
  EXPECT_EQ("none", Answer(*collection, 8, 14000));
  // The page opened again: its player counts from the start.
  EXPECT_EQ("chunk 0", Answer(*collection, 1, 0));
}

// A capture begun at the video's start, replayed from its start: each of the
// player's requests matches one capture outright, but for what the players
// made up, and that capture is the stream's too. Left out, the first request
// is answered with the second response, and the player, never given the
// start of the video, can play none of it.
TEST_F(WaczCollectionStreamTest, AStreamCountedAsTheCaptureCountedIsFollowed) {
  AddStream(1);
  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());

  EXPECT_EQ("chunk 0", Answer(*collection, 1, 0));
  EXPECT_EQ("chunk 1", Answer(*collection, 2, 4000));
  EXPECT_EQ("chunk 2", Answer(*collection, 3, 9000));
  EXPECT_EQ("none", Answer(*collection, 4, 14000));
  EXPECT_EQ("chunk 0", Answer(*collection, 1, 0));
}

// A number as YouTube's UMP stream writes one, for parts of under 16 KiB.
std::string UmpNumber(uint64_t value) {
  std::string out;
  if (value < 0x80) {
    out.push_back(static_cast<char>(value));
  } else {
    out.push_back(static_cast<char>(0x80 | (value & 0x3f)));
    out.push_back(static_cast<char>(value >> 6));
  }
  return out;
}

std::string UmpPart(uint64_t type, const std::string& payload) {
  return UmpNumber(type) + UmpNumber(payload.size()) + payload;
}

constexpr int kAudioFormat = 251;
constexpr int kVideoFormat = 397;

// A response of YouTube's stream holding `seconds` -- ten of them, from
// there -- of audio and of video; with the formats' initialization segments
// for the first ten. Or, for a negative `seconds`, none: a response telling
// the player to ask again later.
std::string SabrResponseBody(int seconds) {
  std::string out = UmpPart(35, Field(1, 120000) + Field(4, 2000));
  if (seconds < 0) {
    return out;
  }
  const auto segment = [&](int format, bool init, int sequence, int start_ms,
                           int duration_ms) {
    const std::string header = Field(3, format) + Field(8, init ? 1 : 0) +
                               Field(9, sequence) + Field(11, start_ms) +
                               Field(12, duration_ms);
    out +=
        UmpPart(20, header) +
        UmpPart(21, base::StringPrintf("format %d from %d", format, start_ms)) +
        UmpPart(22, "");
  };
  if (seconds == 0) {
    // Each format's metadata: the video is five minutes long.
    for (int format : {kAudioFormat, kVideoFormat}) {
      out += UmpPart(42, Field(2, Field(1, format)) + Field(3, 300000));
    }
    segment(kAudioFormat, true, 0, 0, 0);
    segment(kVideoFormat, true, 0, 0, 0);
  }
  segment(kAudioFormat, false, seconds / 10 + 1, seconds * 1000, 10000);
  segment(kVideoFormat, false, seconds / 5 + 1, seconds * 1000, 5000);
  segment(kVideoFormat, false, seconds / 5 + 2, seconds * 1000 + 5000, 5000);
  return out;
}

// A request of YouTube's stream: a player at `time_ms` holding seconds
// [`from_s`, `to_s`) of audio and of video, both multiples of 10. Holding
// nothing, and playing no format, it is a player beginning.
std::string SabrRequestBody(int time_ms, int from_s, int to_s) {
  std::string out = Field(1, Field(18, 657) + Field(28, time_ms));
  if (to_s > from_s) {
    for (int format : {kAudioFormat, kVideoFormat}) {
      out += Field(2, Field(1, format));
    }
    out += Field(3, Field(1, Field(1, kAudioFormat)) + Field(2, from_s * 1000) +
                        Field(3, (to_s - from_s) * 1000) +
                        Field(4, from_s / 10 + 1) + Field(5, to_s / 10));
    out += Field(3, Field(1, Field(1, kVideoFormat)) + Field(2, from_s * 1000) +
                        Field(3, (to_s - from_s) * 1000) +
                        Field(4, from_s / 5 + 1) + Field(5, to_s / 5));
  }
  return out + Field(5, std::string("config"));
}

// The first two minutes of a five-minute video, captured as YouTube streams
// it (see SabrResponseBody()):
// requested by the capture's player playing it from its start, ten seconds at
// a time, then told to ask again later.
class WaczCollectionSabrTest : public WaczCollectionTest {
 protected:
  static GURL StreamUrl(int count, std::string_view playback = "AbCdEf012345") {
    return GURL(base::StringPrintf(
        "https://rr1.googlevideo.test/videoplayback?cpn=%s&id=x&rn=%d&sabr=1",
        std::string(playback).c_str(), count));
  }

  void SetUp() override {
    WaczCollectionTest::SetUp();
    for (int i = 0; i <= 12; ++i) {
      const int seconds = i < 12 ? i * 10 : -1;
      Add(i + 1, SabrRequestBody(i * 9000, 0, i * 10),
          SabrResponseBody(seconds));
    }
  }

  void Add(int count, const std::string& request, const std::string& body) {
    const GURL url = StreamUrl(count);
    RecordHeader header;
    header.type = RecordType::kResponse;
    header.target_uri = url.spec();
    const std::string head =
        "HTTP/1.1 200 OK\r\nContent-Type: application/vnd.yt-ump\r\n\r\n";
    std::vector<uint8_t> block = ToBytes(head);
    const std::vector<uint8_t> answer = ToBytes(body);
    block.insert(block.end(), answer.begin(), answer.end());
    const std::vector<uint8_t> member = AsMember(
        SerializeRecord(header, block, head.size(), DigestAlgorithm::kSha1));
    index_ += base::StrCat(
        {RequestKey(url, "POST", "application/x-protobuf", request), " ",
         base::StringPrintf("202601011200%02d", count), " {\"url\": \"",
         url.spec(),
         "\", \"status\": \"200\", \"mime\": \"application/vnd.yt-ump\", "
         "\"method\": \"POST\", \"requestBody\": \"",
         RequestBodyQuery("application/x-protobuf", request),
         "\", \"length\": \"", base::NumberToString(member.size()),
         "\", \"offset\": \"", base::NumberToString(archive_.size()),
         "\", \"filename\": \"test.warc.gz\"}\n"});
    archive_.insert(archive_.end(), member.begin(), member.end());
  }

  // What `collection` answers the replay's player with, asking for the
  // `count`th time with `request`.
  static std::optional<std::string> Answer(WaczCollection& collection,
                                           int count,
                                           const std::string& request) {
    ReplayRequest replay;
    replay.url = StreamUrl(count, "zYxWvU987654");
    replay.method = "POST";
    replay.content_type = "application/x-protobuf";
    replay.body = request;
    std::optional<ArchivedResponse> response =
        collection.Lookup(replay, "20260101120000");
    if (!response) {
      return std::nullopt;
    }
    return ToString(response->body);
  }
};

// The player skips to 1:03 holding the first 10 seconds. The capture's next
// response held 0:10 to 0:20; it is given 1:00 to 1:10. Then it skips back
// to 0:13, and is given 0:10 to 0:20; then to 3:20, which the capture never
// had, and is given nothing.
TEST_F(WaczCollectionSabrTest, APlayerThatSkipsIsGivenWhereItSkippedTo) {
  std::optional<WaczCollection> collection = Build();
  ASSERT_TRUE(collection.has_value());

  EXPECT_EQ(SabrResponseBody(0),
            Answer(*collection, 1, SabrRequestBody(0, 0, 0)));
  EXPECT_EQ(SabrResponseBody(60),
            Answer(*collection, 2, SabrRequestBody(63000, 0, 10)));
  EXPECT_EQ(SabrResponseBody(10),
            Answer(*collection, 3, SabrRequestBody(13000, 0, 10)));
  EXPECT_FALSE(
      Answer(*collection, 4, SabrRequestBody(200000, 0, 10)).has_value());
  // Holding the capture's two minutes, it is told to ask again later.
  EXPECT_EQ(SabrResponseBody(-1),
            Answer(*collection, 5, SabrRequestBody(30000, 0, 120)));
  // And so it is past the video's end, which the capture says is at 5:00.
  EXPECT_EQ(SabrResponseBody(-1),
            Answer(*collection, 6, SabrRequestBody(301000, 0, 120)));
}

}  // namespace
}  // namespace warc
