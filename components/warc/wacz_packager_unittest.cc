// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "components/warc/wacz_packager.h"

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
#include "base/values.h"
#include "components/warc/gzip_member_writer.h"
#include "components/warc/wacz_collection.h"
#include "components/warc/wacz_reader.h"
#include "components/warc/warc_record.h"
#include "crypto/hash.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "third_party/zlib/google/zip.h"
#include "url/gurl.h"

namespace warc {
namespace {

constexpr char kSoftware[] = "Chromium test";
constexpr char kCaptureName[] = "chrdl-20261118093000";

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

std::vector<uint8_t> Response(std::string_view url, std::string_view body) {
  RecordHeader header;
  header.type = RecordType::kResponse;
  header.target_uri = std::string(url);
  // 2026-11-18T09:30:15Z.
  header.date = base::Time::UnixEpoch() + base::Seconds(1794994215);
  const std::string head = "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n\r\n";
  return AsMember(SerializeRecord(header, ToBytes(base::StrCat({head, body})),
                                  head.size(), DigestAlgorithm::kSha1));
}

std::string Sha256Label(base::span<const uint8_t> data) {
  return base::StrCat(
      {"sha256:", base::HexEncodeLower(crypto::hash::Sha256(data))});
}

class WaczPackagerTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(temp_dir_.CreateUniqueTempDir());
    capture_ = temp_dir_.GetPath().AppendASCII(kCaptureName);
    ASSERT_TRUE(base::CreateDirectory(capture_));
  }

  base::FilePath WriteArchive(std::string_view name,
                              const std::vector<uint8_t>& bytes) {
    const base::FilePath path = capture_.AppendASCII(name);
    EXPECT_TRUE(base::WriteFile(path, bytes));
    return path;
  }

  void WritePages(std::string_view pages) {
    ASSERT_TRUE(base::WriteFile(capture_.AppendASCII("pages.jsonl"), pages));
  }

  base::FilePath ExpectedWacz() const {
    return capture_.AppendASCII(base::StrCat({kCaptureName, ".wacz"}));
  }

  std::optional<WaczCollection> Open(const base::FilePath& path) {
    return WaczCollection::Open(
        base::File(path, base::File::FLAG_OPEN | base::File::FLAG_READ));
  }

  base::ScopedTempDir temp_dir_;
  base::FilePath capture_;
};

// What the browser wrote, across a rotation, is served from the WACZ it is
// packaged into -- and the loose archives and page list are gone, since the
// WACZ holds them.
TEST_F(WaczPackagerTest, PackagesACaptureThatReplays) {
  std::vector<uint8_t> first = Response("https://example.org/", "front page");
  const std::vector<uint8_t> second_page =
      Response("https://example.org/next", "next page");
  first.insert(first.end(), second_page.begin(), second_page.end());
  const base::FilePath a =
      WriteArchive(base::StrCat({kCaptureName, "-00000.warc.gz"}), first);
  const base::FilePath b =
      WriteArchive(base::StrCat({kCaptureName, "-00001.warc.gz"}),
                   Response("https://example.org/later", "later page"));
  WritePages(
      "{\"format\": \"json-pages-1.0\", \"id\": \"pages\"}\n"
      "{\"id\": \"1\", \"url\": \"https://example.org/\", "
      "\"ts\": \"2026-11-18T09:30:15Z\", \"title\": \"Front\"}\n");

  std::optional<base::FilePath> wacz = PackageCapture(capture_, kSoftware);
  ASSERT_TRUE(wacz);
  EXPECT_EQ(ExpectedWacz(), *wacz);
  EXPECT_FALSE(base::PathExists(a));
  EXPECT_FALSE(base::PathExists(b));
  EXPECT_FALSE(base::PathExists(capture_.AppendASCII("pages.jsonl")));
  EXPECT_FALSE(base::PathExists(wacz->AddExtensionASCII(".partial")));

  std::optional<WaczCollection> collection = Open(*wacz);
  ASSERT_TRUE(collection);
  EXPECT_EQ(3u, collection->index().size());
  for (const auto& [url, body] :
       std::vector<std::pair<std::string, std::string>>{
           {"https://example.org/", "front page"},
           {"https://example.org/next", "next page"},
           {"https://example.org/later", "later page"}}) {
    std::optional<ArchivedResponse> response =
        collection->Lookup(GURL(url), "20261118093015");
    ASSERT_TRUE(response) << url;
    EXPECT_EQ(body, std::string(response->body.begin(), response->body.end()));
  }
  ASSERT_EQ(1u, collection->pages().size());
  EXPECT_EQ("Front", collection->pages()[0].title);
}

// Named after it was saved: the title changes, and nothing else the WACZ
// holds does -- what made it, when, and every record.
TEST_F(WaczPackagerTest, ARetitledArchiveHoldsWhatItDidUnderItsNewTitle) {
  WriteArchive(base::StrCat({kCaptureName, "-00000.warc.gz"}),
               Response("https://example.org/", "front page"));
  WritePages(
      "{\"format\": \"json-pages-1.0\", \"id\": \"pages\"}\n"
      "{\"url\": \"https://example.org/\", \"ts\": \"2026-11-18T09:30:15Z\"}"
      "\n");
  std::optional<base::FilePath> wacz = PackageCapture(capture_, kSoftware);
  ASSERT_TRUE(wacz);
  const auto manifest_of = [](const base::FilePath& path) {
    std::optional<WaczReader> reader = WaczReader::Open(
        base::File(path, base::File::FLAG_OPEN | base::File::FLAG_READ));
    std::optional<std::vector<uint8_t>> bytes =
        reader->ReadEntry(*reader->Find("datapackage.json"));
    return *base::JSONReader::ReadDict(
        std::string(bytes->begin(), bytes->end()), base::JSON_PARSE_RFC);
  };
  const base::DictValue before = manifest_of(*wacz);
  EXPECT_FALSE(before.Find("title"));

  ASSERT_TRUE(RetitleWacz(*wacz, "Front pages, Tuesday"));

  EXPECT_FALSE(base::PathExists(wacz->AddExtensionASCII(".partial")));
  const base::DictValue after = manifest_of(*wacz);
  EXPECT_EQ("Front pages, Tuesday", *after.FindString("title"));
  EXPECT_EQ(*before.FindString("software"), *after.FindString("software"));
  EXPECT_EQ(*before.FindString("created"), *after.FindString("created"));
  EXPECT_EQ(*before.FindString("mainPageURL"),
            *after.FindString("mainPageURL"));
  EXPECT_EQ(*before.FindList("resources"), *after.FindList("resources"));

  std::optional<WaczCollection> collection = Open(*wacz);
  ASSERT_TRUE(collection);
  std::optional<ArchivedResponse> response =
      collection->Lookup(GURL("https://example.org/"), "20261118093015");
  ASSERT_TRUE(response);
  EXPECT_EQ("front page",
            std::string(response->body.begin(), response->body.end()));

  // And named again, or not at all.
  ASSERT_TRUE(RetitleWacz(*wacz, ""));
  EXPECT_FALSE(manifest_of(*wacz).Find("title"));
}

// Every file in the WACZ is listed in its manifest under the SHA-256 it
// actually has, and the manifest's own is recorded beside it -- which is
// what `wacz validate` checks.
TEST_F(WaczPackagerTest, TheManifestDescribesWhatIsThere) {
  const std::vector<uint8_t> archive =
      Response("https://example.org/", "front page");
  WriteArchive(base::StrCat({kCaptureName, "-00000.warc.gz"}), archive);
  WritePages(
      "{\"format\": \"json-pages-1.0\", \"id\": \"pages\"}\n"
      "{\"url\": \"https://example.org/\", \"ts\": \"2026-11-18T09:30:15Z\"}"
      "\n");

  std::optional<base::FilePath> wacz =
      PackageCapture(capture_, kSoftware, "Front pages, Tuesday");
  ASSERT_TRUE(wacz);
  std::optional<WaczReader> reader = WaczReader::Open(
      base::File(*wacz, base::File::FLAG_OPEN | base::File::FLAG_READ));
  ASSERT_TRUE(reader);

  const WaczReader::Entry* package_entry = reader->Find("datapackage.json");
  ASSERT_TRUE(package_entry);
  std::optional<std::vector<uint8_t>> package_bytes =
      reader->ReadEntry(*package_entry);
  ASSERT_TRUE(package_bytes);
  std::optional<base::DictValue> package = base::JSONReader::ReadDict(
      std::string(package_bytes->begin(), package_bytes->end()),
      base::JSON_PARSE_RFC);
  ASSERT_TRUE(package);
  EXPECT_EQ("data-package", *package->FindString("profile"));
  EXPECT_EQ("1.1.1", *package->FindString("wacz_version"));
  EXPECT_EQ(kSoftware, *package->FindString("software"));
  EXPECT_EQ("Front pages, Tuesday", *package->FindString("title"));
  EXPECT_EQ("https://example.org/", *package->FindString("mainPageURL"));

  std::vector<std::string> paths;
  for (const base::Value& resource : *package->FindList("resources")) {
    const base::DictValue& dict = resource.GetDict();
    const std::string& path = *dict.FindString("path");
    paths.push_back(path);
    const WaczReader::Entry* entry = reader->Find(path);
    ASSERT_TRUE(entry) << path;
    std::optional<std::vector<uint8_t>> bytes = reader->ReadEntry(*entry);
    ASSERT_TRUE(bytes);
    EXPECT_EQ(Sha256Label(*bytes), *dict.FindString("hash")) << path;
    EXPECT_EQ(static_cast<int>(bytes->size()), *dict.FindInt("bytes"));
  }
  EXPECT_EQ((std::vector<std::string>{
                "indexes/index.cdx.gz", "indexes/index.idx",
                base::StrCat({"archive/", kCaptureName, "-00000.warc.gz"}),
                "pages/pages.jsonl"}),
            paths);

  // The archive is stored as it was, so a record is read out of it by
  // seeking.
  const WaczReader::Entry* stored =
      reader->Find(base::StrCat({"archive/", kCaptureName, "-00000.warc.gz"}));
  ASSERT_TRUE(stored);
  EXPECT_TRUE(stored->stored);
  EXPECT_EQ(archive, *reader->ReadEntry(*stored));

  const WaczReader::Entry* digest_entry =
      reader->Find("datapackage-digest.json");
  ASSERT_TRUE(digest_entry);
  std::optional<std::vector<uint8_t>> digest_bytes =
      reader->ReadEntry(*digest_entry);
  std::optional<base::DictValue> digest = base::JSONReader::ReadDict(
      std::string(digest_bytes->begin(), digest_bytes->end()),
      base::JSON_PARSE_RFC);
  ASSERT_TRUE(digest);
  EXPECT_EQ("datapackage.json", *digest->FindString("path"));
  EXPECT_EQ(Sha256Label(*package_bytes), *digest->FindString("hash"));
}

// Another ZIP reader -- one that checks each entry's CRC -- unpacks it to the
// same bytes.
TEST_F(WaczPackagerTest, AnyZipReaderCanUnpackIt) {
  const std::vector<uint8_t> archive =
      Response("https://example.org/", "front page");
  WriteArchive(base::StrCat({kCaptureName, "-00000.warc.gz"}), archive);

  std::optional<base::FilePath> wacz = PackageCapture(capture_, kSoftware);
  ASSERT_TRUE(wacz);
  const base::FilePath unpacked = temp_dir_.GetPath().AppendASCII("unpacked");
  ASSERT_TRUE(zip::Unzip(*wacz, unpacked));
  std::string copy;
  ASSERT_TRUE(base::ReadFileToString(
      unpacked.AppendASCII("archive").AppendASCII(
          base::StrCat({kCaptureName, "-00000.warc.gz"})),
      &copy));
  EXPECT_EQ(std::string(archive.begin(), archive.end()), copy);
  // Given no page list, it carries one that lists no pages, which is still a
  // page list.
  std::string pages;
  ASSERT_TRUE(base::ReadFileToString(
      unpacked.AppendASCII("pages").AppendASCII("pages.jsonl"), &pages));
  EXPECT_TRUE(pages.starts_with("{\"format\": \"json-pages-1.0\""));
}

// An archive that ends partway through a record is not packaged, and nothing
// is deleted: its loose file is the only copy there is.
TEST_F(WaczPackagerTest, AnArchiveCutShortIsLeftAlone) {
  std::vector<uint8_t> archive = Response("https://example.org/", "front");
  const std::vector<uint8_t> second = Response("https://example.org/2", "two");
  archive.insert(archive.end(), second.begin(), second.end() - 5);
  const base::FilePath path =
      WriteArchive(base::StrCat({kCaptureName, "-00000.warc.gz"}), archive);

  WritePages(
      "{\"format\": \"json-pages-1.0\", \"id\": \"pages\"}\n"
      "{\"id\": \"1\", \"url\": \"https://example.org/\", "
      "\"ts\": \"2026-11-18T09:30:15Z\", \"title\": \"Front\"}\n");

  EXPECT_FALSE(PackageCapture(capture_, kSoftware));
  EXPECT_TRUE(base::PathExists(path));
  EXPECT_TRUE(base::PathExists(capture_.AppendASCII("pages.jsonl")));
  EXPECT_FALSE(base::PathExists(ExpectedWacz()));
  EXPECT_FALSE(base::PathExists(ExpectedWacz().AddExtensionASCII(".partial")));
}

// What the embedder left in a subdirectory -- each page's Markdown -- is
// packaged under the same path, listed in the manifest, kept through a
// retitling, and its loose copy and the emptied directory removed. Hidden
// files, deeper directories and a directory named for one of the WACZ's own
// are left where they are.
TEST_F(WaczPackagerTest, PackagesTheFilesOfItsSubdirectories) {
  WriteArchive(base::StrCat({kCaptureName, "-00000.warc.gz"}),
               Response("https://example.org/", "front page"));
  WritePages(
      "{\"format\": \"json-pages-1.0\", \"id\": \"pages\"}\n"
      "{\"id\": \"p1\", \"url\": \"https://example.org/\", "
      "\"ts\": \"2026-11-18T09:30:15Z\"}\n");
  const base::FilePath markdown = capture_.AppendASCII("markdown");
  ASSERT_TRUE(base::CreateDirectory(markdown.AppendASCII("deeper")));
  ASSERT_TRUE(base::WriteFile(markdown.AppendASCII("p1.md"), "# Front\n"));
  ASSERT_TRUE(base::WriteFile(markdown.AppendASCII(".hidden"), "x"));
  ASSERT_TRUE(
      base::WriteFile(markdown.AppendASCII("deeper").AppendASCII("d.md"), "d"));
  const base::FilePath archive_directory = capture_.AppendASCII("archive");
  ASSERT_TRUE(base::CreateDirectory(archive_directory));
  ASSERT_TRUE(base::WriteFile(archive_directory.AppendASCII("x.warc.gz"), "x"));

  std::optional<base::FilePath> wacz = PackageCapture(capture_, kSoftware);
  ASSERT_TRUE(wacz);
  EXPECT_FALSE(base::PathExists(markdown.AppendASCII("p1.md")));
  EXPECT_TRUE(base::PathExists(markdown.AppendASCII(".hidden")));
  EXPECT_TRUE(base::PathExists(markdown.AppendASCII("deeper")));
  EXPECT_TRUE(base::PathExists(archive_directory.AppendASCII("x.warc.gz")));

  for (bool retitled : {false, true}) {
    if (retitled) {
      ASSERT_TRUE(RetitleWacz(*wacz, "Renamed"));
    }
    std::optional<WaczReader> reader = WaczReader::Open(
        base::File(*wacz, base::File::FLAG_OPEN | base::File::FLAG_READ));
    ASSERT_TRUE(reader);
    const WaczReader::Entry* entry = reader->Find("markdown/p1.md");
    ASSERT_TRUE(entry) << retitled;
    EXPECT_TRUE(entry->stored);
    std::optional<std::vector<uint8_t>> bytes = reader->ReadEntry(*entry);
    ASSERT_TRUE(bytes);
    EXPECT_EQ("# Front\n", std::string(bytes->begin(), bytes->end()));
    EXPECT_FALSE(reader->Find("markdown/.hidden"));
    EXPECT_FALSE(reader->Find("markdown/deeper/d.md"));
    EXPECT_FALSE(reader->Find("archive/x.warc.gz"));

    std::optional<std::vector<uint8_t>> package_bytes =
        reader->ReadEntry(*reader->Find("datapackage.json"));
    ASSERT_TRUE(package_bytes);
    std::optional<base::DictValue> package = base::JSONReader::ReadDict(
        std::string(package_bytes->begin(), package_bytes->end()),
        base::JSON_PARSE_RFC);
    ASSERT_TRUE(package);
    bool listed = false;
    for (const base::Value& resource : *package->FindList("resources")) {
      const base::DictValue& dict = resource.GetDict();
      if (*dict.FindString("path") == "markdown/p1.md") {
        listed = true;
        EXPECT_EQ(Sha256Label(*bytes), *dict.FindString("hash"));
        EXPECT_EQ(8, *dict.FindInt("bytes"));
      }
    }
    EXPECT_TRUE(listed) << retitled;
  }
}

// Rewritten with a new page list and a file added: the page list and the file
// are as given and listed in the manifest, the title and the archives are as
// they were, and the archive still replays. The archives and the manifest
// cannot be given.
TEST_F(WaczPackagerTest, ARewrittenArchiveHoldsWhatWasGivenAndKeepsTheRest) {
  const std::vector<uint8_t> archive =
      Response("https://example.org/", "front page");
  WriteArchive(base::StrCat({kCaptureName, "-00000.warc.gz"}), archive);
  WritePages(
      "{\"format\": \"json-pages-1.0\", \"id\": \"pages\"}\n"
      "{\"id\": \"p1\", \"url\": \"https://example.org/\", "
      "\"ts\": \"2026-11-18T09:30:15Z\"}\n");
  std::optional<base::FilePath> wacz =
      PackageCapture(capture_, kSoftware, "Front pages");
  ASSERT_TRUE(wacz);

  const std::string pages =
      "{\"format\": \"json-pages-1.0\", \"id\": \"pages\"}\n"
      "{\"id\": \"p1\", \"url\": \"https://example.org/\", "
      "\"ts\": \"2026-11-18T09:30:15Z\", \"text\": \"front page\"}\n";
  ASSERT_TRUE(RewriteWacz(*wacz, std::nullopt,
                          {{"pages/pages.jsonl", pages},
                           {"markdown/p1.md", "# Front\n"}}));
  EXPECT_FALSE(RewriteWacz(*wacz, std::nullopt,
                           {{"archive/other.warc.gz", "x"}}));
  EXPECT_FALSE(RewriteWacz(*wacz, std::nullopt, {{"datapackage.json", "{}"}}));

  std::optional<WaczReader> reader = WaczReader::Open(
      base::File(*wacz, base::File::FLAG_OPEN | base::File::FLAG_READ));
  ASSERT_TRUE(reader);
  const auto read = [&](const std::string& name) {
    const WaczReader::Entry* entry = reader->Find(name);
    std::optional<std::vector<uint8_t>> bytes =
        entry ? reader->ReadEntry(*entry) : std::nullopt;
    return bytes ? std::string(bytes->begin(), bytes->end()) : std::string();
  };
  EXPECT_EQ(pages, read("pages/pages.jsonl"));
  EXPECT_EQ("# Front\n", read("markdown/p1.md"));
  EXPECT_EQ(std::string(archive.begin(), archive.end()),
            read(base::StrCat({"archive/", kCaptureName, "-00000.warc.gz"})));
  std::optional<base::DictValue> package = base::JSONReader::ReadDict(
      read("datapackage.json"), base::JSON_PARSE_RFC);
  ASSERT_TRUE(package);
  EXPECT_EQ("Front pages", *package->FindString("title"));
  EXPECT_EQ(kSoftware, *package->FindString("software"));
  std::vector<std::string> paths;
  for (const base::Value& resource : *package->FindList("resources")) {
    paths.push_back(*resource.GetDict().FindString("path"));
  }
  EXPECT_EQ((std::vector<std::string>{
                "indexes/index.cdx.gz", "indexes/index.idx",
                base::StrCat({"archive/", kCaptureName, "-00000.warc.gz"}),
                "pages/pages.jsonl", "markdown/p1.md"}),
            paths);

  std::optional<WaczCollection> collection = Open(*wacz);
  ASSERT_TRUE(collection);
  EXPECT_TRUE(
      collection->Lookup(GURL("https://example.org/"), "20261118093015"));
}

// Once its files are packaged, a subdirectory left empty is removed.
TEST_F(WaczPackagerTest, ASubdirectoryEmptiedByPackagingIsRemoved) {
  WriteArchive(base::StrCat({kCaptureName, "-00000.warc.gz"}),
               Response("https://example.org/", "front page"));
  const base::FilePath markdown = capture_.AppendASCII("markdown");
  ASSERT_TRUE(base::CreateDirectory(markdown));
  ASSERT_TRUE(base::WriteFile(markdown.AppendASCII("p1.md"), "# Front\n"));
  ASSERT_TRUE(PackageCapture(capture_, kSoftware));
  EXPECT_FALSE(base::PathExists(markdown));
}

TEST_F(WaczPackagerTest, ADirectoryWithNoArchiveHasNothingToPackage) {
  WritePages("{\"format\": \"json-pages-1.0\", \"id\": \"pages\"}\n");
  EXPECT_FALSE(PackageCapture(capture_, kSoftware));
  EXPECT_FALSE(base::PathExists(ExpectedWacz()));
}

}  // namespace
}  // namespace warc
