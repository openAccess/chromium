// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "components/warc/wacz_packager.h"

#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/base64.h"
#include "base/files/file.h"
#include "base/files/file_path.h"
#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/json/json_reader.h"
#include "base/rand_util.h"
#include "base/strings/strcat.h"
#include "base/strings/string_number_conversions.h"
#include "base/test/bind.h"
#include "base/values.h"
#include "components/warc/gzip_member_writer.h"
#include "components/warc/wacz_collection.h"
#include "components/warc/wacz_reader.h"
#include "components/warc/wacz_signer.h"
#include "components/warc/warc_record.h"
#include "crypto/hash.h"
#include "crypto/keypair.h"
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

scoped_refptr<const ArchiveSigner> NewSigner(
    std::string_view maker = R"({"member": "m1"})") {
  return ArchiveSigner::Create(
      crypto::keypair::PrivateKey::GenerateEcP384().ToPrivateKeyInfo(), maker);
}

// The entry `name` of the WACZ at `path`, or empty if it has none.
std::string ReadEntry(const base::FilePath& path, const std::string& name) {
  std::optional<WaczReader> reader = WaczReader::Open(
      base::File(path, base::File::FLAG_OPEN | base::File::FLAG_READ));
  const WaczReader::Entry* entry = reader ? reader->Find(name) : nullptr;
  std::optional<std::vector<uint8_t>> bytes =
      entry ? reader->ReadEntry(*entry) : std::nullopt;
  return bytes ? std::string(bytes->begin(), bytes->end()) : std::string();
}

base::DictValue ReadJson(const base::FilePath& path, const std::string& name) {
  std::optional<base::DictValue> dict =
      base::JSONReader::ReadDict(ReadEntry(path, name), base::JSON_PARSE_RFC);
  return dict ? std::move(*dict) : base::DictValue();
}

// Who signed the manifest of the WACZ at `path`, if its signature checks
// out; "unsigned" if it has none, "invalid" if it doesn't check out.
std::string ManifestSigner(const base::FilePath& path) {
  const base::DictValue digest = ReadJson(path, "datapackage-digest.json");
  const std::string hash = Sha256Label(
      base::as_byte_span(ReadEntry(path, "datapackage.json")));
  if (!digest.FindString("hash") || *digest.FindString("hash") != hash) {
    return "invalid";
  }
  const base::DictValue* signed_data = digest.FindDict("signedData");
  if (!signed_data) {
    return "unsigned";
  }
  const std::string* public_key = signed_data->FindString("publicKey");
  const std::string* signature = signed_data->FindString("signature");
  const std::string* signed_hash = signed_data->FindString("hash");
  return public_key && signature && signed_hash && *signed_hash == hash &&
                 VerifyArchiveSignature(*public_key, hash, *signature)
             ? *public_key
             : "invalid";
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

// With a signer, the records -- each WARC's digest and its pieces', the
// index's -- are signed once, and the manifest is signed as WACZ signs it.
TEST_F(WaczPackagerTest, ASignedArchiveSignsItsRecordsAndItsManifest) {
  // Three pieces: two whole, and what is left. Random, so that it doesn't
  // compress to less than one.
  const std::string body = base::RandBytesAsString(600 * 1024);
  const std::vector<uint8_t> archive = Response("https://example.org/", body);
  ASSERT_GT(archive.size(), 2 * kPieceSize);
  ASSERT_LT(archive.size(), 3 * kPieceSize);
  const std::string archive_name =
      base::StrCat({"archive/", kCaptureName, "-00000.warc.gz"});
  WriteArchive(base::StrCat({kCaptureName, "-00000.warc.gz"}), archive);
  WritePages(
      "{\"format\": \"json-pages-1.0\", \"id\": \"pages\"}\n"
      "{\"url\": \"https://example.org/\", \"ts\": \"2026-11-18T09:30:15Z\"}"
      "\n");
  scoped_refptr<const ArchiveSigner> signer = NewSigner();
  ASSERT_TRUE(signer);
  std::optional<base::FilePath> wacz =
      PackageCapture(capture_, kSoftware, "Signed", signer);
  ASSERT_TRUE(wacz);

  // The manifest, signed by the signer, with the fields ArchiveWeb.page
  // writes.
  EXPECT_EQ(signer->public_key(), ManifestSigner(*wacz));
  const base::DictValue digest = ReadJson(*wacz, "datapackage-digest.json");
  EXPECT_EQ(kSoftware, *digest.FindDict("signedData")->FindString("software"));
  EXPECT_EQ(5u, digest.FindDict("signedData")->size());

  // The records' digest, signed, and the records it gives.
  const std::string records_text = ReadEntry(*wacz, "records/records.json");
  const base::DictValue records_digest =
      ReadJson(*wacz, "records/records-digest.json");
  // Named as "file": a listed JSON file with a "path" reads as a Data
  // Package resource, and the archive then fails `wacz validate`.
  EXPECT_EQ("records/records.json", *records_digest.FindString("file"));
  EXPECT_FALSE(records_digest.contains("path"));
  const std::string records_hash =
      Sha256Label(base::as_byte_span(records_text));
  EXPECT_EQ(records_hash, *records_digest.FindString("hash"));
  const base::DictValue* signed_records =
      records_digest.FindDict("signedData");
  ASSERT_TRUE(signed_records);
  EXPECT_EQ(records_hash, *signed_records->FindString("hash"));
  EXPECT_EQ(signer->public_key(), *signed_records->FindString("publicKey"));
  EXPECT_TRUE(VerifyArchiveSignature(signer->public_key(), records_hash,
                                     *signed_records->FindString("signature")));

  std::optional<base::DictValue> records =
      base::JSONReader::ReadDict(records_text, base::JSON_PARSE_RFC);
  ASSERT_TRUE(records);
  EXPECT_EQ("wacz-records-1.0", *records->FindString("format"));
  EXPECT_EQ(static_cast<int>(kPieceSize), *records->FindInt("pieceSize"));
  EXPECT_EQ("m1", *records->FindDict("maker")->FindString("member"));
  EXPECT_EQ(kSoftware, *records->FindString("software"));
  const base::ListValue& archives = *records->FindList("archives");
  ASSERT_EQ(1u, archives.size());
  const base::DictValue& recorded = archives[0].GetDict();
  EXPECT_EQ(archive_name, *recorded.FindString("path"));
  EXPECT_EQ(Sha256Label(archive), *recorded.FindString("hash"));
  EXPECT_EQ(static_cast<int>(archive.size()), *recorded.FindInt("bytes"));
  std::vector<uint8_t> pieces;
  for (size_t at = 0; at < archive.size(); at += kPieceSize) {
    const auto digest_of_piece = crypto::hash::Sha256(
        base::span(archive).subspan(
            at, std::min<size_t>(kPieceSize, archive.size() - at)));
    pieces.insert(pieces.end(), digest_of_piece.begin(),
                  digest_of_piece.end());
  }
  EXPECT_EQ(3u * crypto::hash::kSha256Size, pieces.size());
  EXPECT_EQ(base::Base64Encode(pieces), *recorded.FindString("pieces"));

  // The index's files, as the manifest gives them; and the manifest lists
  // the records too, so its signature covers them.
  const base::DictValue package = ReadJson(*wacz, "datapackage.json");
  std::map<std::string, std::string> listed;
  for (const base::Value& resource : *package.FindList("resources")) {
    listed[*resource.GetDict().FindString("path")] =
        *resource.GetDict().FindString("hash");
  }
  const base::ListValue& indexes = *records->FindList("indexes");
  ASSERT_EQ(2u, indexes.size());
  for (const base::Value& index : indexes) {
    const std::string path = *index.GetDict().FindString("path");
    EXPECT_TRUE(path.starts_with("indexes/")) << path;
    EXPECT_EQ(listed[path], *index.GetDict().FindString("hash")) << path;
  }
  EXPECT_EQ(records_hash, listed["records/records.json"]);
  EXPECT_TRUE(listed.contains("records/records-digest.json"));
}

// Renamed by its maker, an archive's manifest is signed again; renamed by
// anyone else, it's left unsigned, and either way the records stay as they
// were, signed by the maker.
TEST_F(WaczPackagerTest, OnlyItsMakerSignsARewrittenArchiveAgain) {
  WriteArchive(base::StrCat({kCaptureName, "-00000.warc.gz"}),
               Response("https://example.org/", "front page"));
  WritePages(
      "{\"format\": \"json-pages-1.0\", \"id\": \"pages\"}\n"
      "{\"url\": \"https://example.org/\", \"ts\": \"2026-11-18T09:30:15Z\"}"
      "\n");
  scoped_refptr<const ArchiveSigner> maker = NewSigner();
  scoped_refptr<const ArchiveSigner> someone_else = NewSigner();
  std::optional<base::FilePath> wacz =
      PackageCapture(capture_, kSoftware, "First", maker);
  ASSERT_TRUE(wacz);
  const std::string records = ReadEntry(*wacz, "records/records.json");
  const std::string records_digest =
      ReadEntry(*wacz, "records/records-digest.json");
  ASSERT_FALSE(records.empty());

  const auto records_kept = [&] {
    return ReadEntry(*wacz, "records/records.json") == records &&
           ReadEntry(*wacz, "records/records-digest.json") == records_digest;
  };
  ASSERT_TRUE(RetitleWacz(*wacz, "Second", maker));
  EXPECT_EQ(maker->public_key(), ManifestSigner(*wacz));
  EXPECT_EQ("Second", *ReadJson(*wacz, "datapackage.json").FindString("title"));
  EXPECT_TRUE(records_kept());

  ASSERT_TRUE(RetitleWacz(*wacz, "Third", someone_else));
  EXPECT_EQ("unsigned", ManifestSigner(*wacz));
  EXPECT_TRUE(records_kept());

  ASSERT_TRUE(RetitleWacz(*wacz, "Fourth"));
  EXPECT_EQ("unsigned", ManifestSigner(*wacz));

  ASSERT_TRUE(RewriteWacz(*wacz, std::nullopt,
                          {{"markdown/p1.md", "# Front\n"}}, maker));
  EXPECT_EQ(maker->public_key(), ManifestSigner(*wacz));
  EXPECT_TRUE(records_kept());

  // The records can't be given.
  EXPECT_FALSE(RewriteWacz(*wacz, std::nullopt,
                           {{"records/records.json", "{}"}}, maker));
  EXPECT_FALSE(RewriteWacz(*wacz, std::nullopt,
                           {{"records/other.json", "{}"}}, maker));
  EXPECT_TRUE(records_kept());
}

// An archive made unsigned isn't signed when it's rewritten: nothing says
// who made it.
TEST_F(WaczPackagerTest, AnUnsignedArchiveStaysUnsigned) {
  WriteArchive(base::StrCat({kCaptureName, "-00000.warc.gz"}),
               Response("https://example.org/", "front page"));
  std::optional<base::FilePath> wacz = PackageCapture(capture_, kSoftware);
  ASSERT_TRUE(wacz);
  EXPECT_EQ("unsigned", ManifestSigner(*wacz));
  EXPECT_TRUE(ReadEntry(*wacz, "records/records.json").empty());
  ASSERT_TRUE(RetitleWacz(*wacz, "Mine now?", NewSigner()));
  EXPECT_EQ("unsigned", ManifestSigner(*wacz));
  EXPECT_TRUE(ReadEntry(*wacz, "records/records.json").empty());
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
