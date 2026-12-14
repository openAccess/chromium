// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "components/warc/wacz_packager.h"

#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "base/base64.h"
#include "base/containers/span.h"
#include "base/files/file.h"
#include "base/files/file_enumerator.h"
#include "base/files/file_util.h"
#include "base/functional/function_ref.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/logging.h"
#include "base/numerics/byte_conversions.h"
#include "base/strings/strcat.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"
#include "base/strings/stringprintf.h"
#include "base/time/time.h"
#include "base/values.h"
#include "components/warc/wacz_collection.h"
#include "components/warc/wacz_reader.h"
#include "components/warc/wacz_signer.h"
#include "components/warc/warc_indexer.h"
#include "crypto/hash.h"
#include "third_party/zlib/google/compression_utils.h"
#include "third_party/zlib/zlib.h"

namespace warc {

namespace {

constexpr char kArchiveSuffix[] = ".warc.gz";
constexpr char kPagesFileName[] = "pages.jsonl";
constexpr char kPartialSuffix[] = ".partial";

constexpr char kWaczVersion[] = "1.1.1";
constexpr char kIndexDataName[] = "index.cdx.gz";

// How many index lines go into each compressed block: cdxj-indexer's number,
// and so `wacz create`'s.
constexpr size_t kLinesPerBlock = 300;

// What an archive is copied in.
constexpr size_t kCopySize = 1024 * 1024;
// So that every copy but the last is whole pieces.
static_assert(kCopySize % kPieceSize == 0);

// An archive's signed records, and their signed digest (PackageCapture()).
constexpr char kRecordsDirectory[] = "records";
constexpr char kRecordsName[] = "records/records.json";
constexpr char kRecordsDigestName[] = "records/records-digest.json";
constexpr char kRecordsFormat[] = "wacz-records-1.0";

// The page list a capture that listed no page is given: the header alone,
// which says what the file is, as WarcPageRecorder writes it.
constexpr char kEmptyPageList[] =
    R"({"format": "json-pages-1.0", "id": "pages", "title": "All Pages"})"
    "\n";

std::string Sha256Label(base::span<const uint8_t> digest) {
  return base::StrCat({"sha256:", base::HexEncodeLower(digest)});
}

std::string Sha256Label(crypto::hash::Hasher& hasher) {
  std::array<uint8_t, crypto::hash::kSha256Size> digest;
  hasher.Finish(digest);
  return Sha256Label(digest);
}

std::string Sha256Label(std::string_view data) {
  return Sha256Label(crypto::hash::Sha256(data));
}

// A JSON string, quoted and escaped.
std::string JsonString(std::string_view text) {
  return base::WriteJson(base::Value(text)).value_or("\"\"");
}

std::string Rfc3339(base::Time time) {
  base::Time::Exploded exploded;
  time.UTCExplode(&exploded);
  return base::StringPrintf("%04d-%02d-%02dT%02d:%02d:%02dZ", exploded.year,
                            exploded.month, exploded.day_of_month,
                            exploded.hour, exploded.minute, exploded.second);
}

// Little-endian fields, as a ZIP is written in.
class Bytes {
 public:
  void U16(uint16_t value) { Append(base::U16ToLittleEndian(value)); }
  void U32(uint32_t value) { Append(base::U32ToLittleEndian(value)); }
  void U64(uint64_t value) { Append(base::U64ToLittleEndian(value)); }
  void Text(std::string_view text) { Append(base::as_byte_span(text)); }
  void Append(base::span<const uint8_t> data) {
    bytes_.insert(bytes_.end(), data.begin(), data.end());
  }

  base::span<const uint8_t> span() const { return bytes_; }

 private:
  std::vector<uint8_t> bytes_;
};

// Writes a ZIP whose entries are all stored, as a WACZ's archives and
// compressed index have to be: an entry's bytes then sit in the container as
// they are, and a record is read out of an archive by seeking to it.
//
// Zip64 is used wherever a size or an offset will not fit in 32 bits, which a
// day's capture can pass.
class ZipWriter {
 public:
  ZipWriter(base::File file, base::Time time) : file_(std::move(file)) {
    base::Time::Exploded exploded;
    time.LocalExplode(&exploded);
    dos_time_ = static_cast<uint16_t>(
        (exploded.hour << 11) | (exploded.minute << 5) | (exploded.second / 2));
    dos_date_ =
        static_cast<uint16_t>(((exploded.year - 1980) << 9) |
                              (exploded.month << 5) | exploded.day_of_month);
  }

  // Adds an entry holding `data`, and returns its SHA-256.
  std::optional<std::string> Add(std::string_view name,
                                 base::span<const uint8_t> data) {
    const uint32_t crc = static_cast<uint32_t>(
        crc32_z(crc32_z(0, nullptr, 0), data.data(), data.size()));
    if (!WriteLocalHeader(name, data.size(), crc) || !Write(data)) {
      return std::nullopt;
    }
    return Sha256Label(crypto::hash::Sha256(data));
  }

  // Adds an entry holding the first `length` bytes of `source`, copied a piece
  // at a time, and returns their SHA-256. With `piece_hashes`, the SHA-256 of
  // each kPieceSize piece of them is appended to it.
  std::optional<std::string> AddFile(
      std::string_view name,
      base::File& source,
      uint64_t length,
      std::vector<uint8_t>* piece_hashes = nullptr) {
    return AddPieces(
        name, length,
        [&](uint64_t offset, base::span<uint8_t> piece) {
          return source.ReadAndCheck(static_cast<int64_t>(offset), piece);
        },
        piece_hashes);
  }

  // Adds an entry `length` bytes long, filled a piece at a time by `read`,
  // which is asked for the bytes at an offset into the entry; returns their
  // SHA-256. With `piece_hashes`, as AddFile().
  std::optional<std::string> AddPieces(
      std::string_view name,
      uint64_t length,
      base::FunctionRef<bool(uint64_t, base::span<uint8_t>)> read,
      std::vector<uint8_t>* piece_hashes = nullptr) {
    const uint64_t header_offset = offset_;
    // The checksum is not known until the copy is done; it goes back into the
    // header afterwards.
    if (!WriteLocalHeader(name, length, 0)) {
      return std::nullopt;
    }
    crypto::hash::Hasher hasher(crypto::hash::HashKind::kSha256);
    uLong crc = crc32_z(0, nullptr, 0);
    std::vector<uint8_t> buffer(kCopySize);
    for (uint64_t copied = 0; copied < length;) {
      const size_t want =
          static_cast<size_t>(std::min<uint64_t>(kCopySize, length - copied));
      base::span<uint8_t> piece = base::span(buffer).first(want);
      if (!read(copied, piece) || !Write(piece)) {
        return std::nullopt;
      }
      hasher.Update(piece);
      crc = crc32_z(crc, piece.data(), piece.size());
      // Every copy but the last is whole pieces (kCopySize), so a piece
      // never straddles two.
      for (size_t at = 0; piece_hashes && at < want; at += kPieceSize) {
        const std::array<uint8_t, crypto::hash::kSha256Size> digest =
            crypto::hash::Sha256(
                piece.subspan(at, std::min<size_t>(kPieceSize, want - at)));
        piece_hashes->insert(piece_hashes->end(), digest.begin(),
                             digest.end());
      }
      copied += want;
    }
    entries_.back().crc = static_cast<uint32_t>(crc);
    // The checksum sits 14 bytes into a local header.
    if (!file_.WriteAndCheck(
            static_cast<int64_t>(header_offset + 14),
            base::U32ToLittleEndian(static_cast<uint32_t>(crc)))) {
      return std::nullopt;
    }
    return Sha256Label(hasher);
  }

  // Writes the directory that makes the file a ZIP, and flushes it to disk.
  bool Finish() {
    const uint64_t directory_offset = offset_;
    Bytes directory;
    for (const Entry& entry : entries_) {
      const bool large_size = entry.size >= kMax32;
      const bool large_offset = entry.header_offset >= kMax32;
      Bytes extra;
      if (large_size || large_offset) {
        Bytes values;
        if (large_size) {
          values.U64(entry.size);
          values.U64(entry.size);
        }
        if (large_offset) {
          values.U64(entry.header_offset);
        }
        extra.U16(kZip64ExtraId);
        extra.U16(static_cast<uint16_t>(values.span().size()));
        extra.Append(values.span());
      }
      directory.U32(0x02014b50);
      directory.U16(kMadeBy);
      directory.U16(NeededVersion(entry.size));
      directory.U16(kUtf8Names);
      directory.U16(0);  // Stored.
      directory.U16(dos_time_);
      directory.U16(dos_date_);
      directory.U32(entry.crc);
      directory.U32(large_size ? kMax32 : static_cast<uint32_t>(entry.size));
      directory.U32(large_size ? kMax32 : static_cast<uint32_t>(entry.size));
      directory.U16(static_cast<uint16_t>(entry.name.size()));
      directory.U16(static_cast<uint16_t>(extra.span().size()));
      directory.U16(0);  // Comment.
      directory.U16(0);  // Disk.
      directory.U16(0);  // Internal attributes.
      directory.U32(kRegularFileMode << 16);
      directory.U32(large_offset ? kMax32
                                 : static_cast<uint32_t>(entry.header_offset));
      directory.Text(entry.name);
      directory.Append(extra.span());
    }
    if (!Write(directory.span())) {
      return false;
    }
    const uint64_t directory_size = directory.span().size();
    const uint64_t count = entries_.size();

    Bytes end;
    if (count >= 0xFFFF || directory_offset >= kMax32 ||
        directory_size >= kMax32) {
      const uint64_t zip64_end_offset = offset_;
      end.U32(0x06064b50);
      end.U64(44);  // What follows this field.
      end.U16(kMadeBy);
      end.U16(45);
      end.U32(0);
      end.U32(0);
      end.U64(count);
      end.U64(count);
      end.U64(directory_size);
      end.U64(directory_offset);
      end.U32(0x07064b50);
      end.U32(0);
      end.U64(zip64_end_offset);
      end.U32(1);
    }
    end.U32(0x06054b50);
    end.U16(0);
    end.U16(0);
    end.U16(static_cast<uint16_t>(std::min<uint64_t>(count, 0xFFFF)));
    end.U16(static_cast<uint16_t>(std::min<uint64_t>(count, 0xFFFF)));
    end.U32(static_cast<uint32_t>(std::min<uint64_t>(directory_size, kMax32)));
    end.U32(
        static_cast<uint32_t>(std::min<uint64_t>(directory_offset, kMax32)));
    end.U16(0);  // Comment.
    return Write(end.span()) && file_.Flush();
  }

 private:
  struct Entry {
    std::string name;
    uint64_t size = 0;
    uint64_t header_offset = 0;
    uint32_t crc = 0;
  };

  static constexpr uint32_t kMax32 = 0xFFFFFFFF;
  static constexpr uint16_t kZip64ExtraId = 0x0001;
  // Version 4.5 -- Zip64 -- on Unix, so that unpacking gives each file the
  // ordinary permissions below.
  static constexpr uint16_t kMadeBy = (3 << 8) | 45;
  static constexpr uint16_t kUtf8Names = 1 << 11;
  static constexpr uint32_t kRegularFileMode = 0100644;

  static uint16_t NeededVersion(uint64_t size) {
    return size >= kMax32 ? 45 : 20;
  }

  bool WriteLocalHeader(std::string_view name, uint64_t size, uint32_t crc) {
    entries_.push_back({std::string(name), size, offset_, crc});
    const bool large = size >= kMax32;
    Bytes header;
    header.U32(0x04034b50);
    header.U16(NeededVersion(size));
    header.U16(kUtf8Names);
    header.U16(0);  // Stored.
    header.U16(dos_time_);
    header.U16(dos_date_);
    header.U32(crc);
    header.U32(large ? kMax32 : static_cast<uint32_t>(size));
    header.U32(large ? kMax32 : static_cast<uint32_t>(size));
    header.U16(static_cast<uint16_t>(name.size()));
    header.U16(large ? 20 : 0);
    header.Text(name);
    if (large) {
      header.U16(kZip64ExtraId);
      header.U16(16);
      header.U64(size);
      header.U64(size);
    }
    return Write(header.span());
  }

  bool Write(base::span<const uint8_t> data) {
    if (!file_.WriteAndCheck(static_cast<int64_t>(offset_), data)) {
      return false;
    }
    offset_ += data.size();
    return true;
  }

  base::File file_;
  uint64_t offset_ = 0;
  uint16_t dos_time_ = 0;
  uint16_t dos_date_ = 0;
  std::vector<Entry> entries_;
};

// One file the manifest lists.
struct Resource {
  std::string path;
  std::string hash;
  uint64_t bytes = 0;
};

// The manifest, written by hand rather than through base::Value, which holds
// no integer as large as an archive can be.
std::string DataPackage(const std::vector<Resource>& resources,
                        std::string_view software,
                        std::string_view title,
                        std::string_view created,
                        const std::optional<PageEntry>& main_page) {
  std::vector<std::string> entries;
  for (const Resource& resource : resources) {
    const std::string name =
        base::ToLowerASCII(resource.path.substr(resource.path.rfind('/') + 1));
    entries.push_back(base::StrCat(
        {"    {\n      \"name\": ", JsonString(name),
         ",\n      \"path\": ", JsonString(resource.path),
         ",\n      \"hash\": ", JsonString(resource.hash),
         ",\n      \"bytes\": ", base::NumberToString(resource.bytes),
         "\n    }"}));
  }
  std::string package =
      base::StrCat({"{\n  \"profile\": \"data-package\",\n  \"resources\": [\n",
                    base::JoinString(entries, ",\n"),
                    "\n  ],\n  \"wacz_version\": ", JsonString(kWaczVersion),
                    ",\n  \"software\": ", JsonString(software),
                    ",\n  \"created\": ", JsonString(created)});
  // What the person archiving called it, which a replay shows the archive as.
  if (!title.empty()) {
    base::StrAppend(&package, {",\n  \"title\": ", JsonString(title)});
  }
  // Where the capture began, which a replay that is told nothing else opens
  // at.
  if (main_page) {
    base::StrAppend(&package,
                    {",\n  \"mainPageURL\": ", JsonString(main_page->url)});
    if (!main_page->timestamp.empty()) {
      base::StrAppend(&package, {",\n  \"mainPageDate\": ",
                                 JsonString(main_page->timestamp)});
    }
  }
  package += "\n}";
  return package;
}

// The digest of the manifest, `hash`, as a WACZ gives it unsigned.
std::string UnsignedDigest(std::string_view hash) {
  return base::StrCat({"{\n  \"path\": \"datapackage.json\",\n  \"hash\": ",
                       JsonString(hash), "\n}"});
}

// One of the files an archive's records give, and for a WARC, the SHA-256 of
// each of its pieces, one after another.
struct Recorded {
  std::string path;
  std::string hash;
  uint64_t bytes = 0;
  std::vector<uint8_t> pieces;
};

// An archive's records, as their maker signs them (PackageCapture()):
//
//   {"format": "wacz-records-1.0", "pieceSize": 262144,
//    "archives": [{"path", "hash", "bytes", "pieces"}, ...],
//    "indexes": [{"path", "hash", "bytes"}, ...],
//    "created", "software", "maker": {...}}
//
// "pieces" is base64 of each piece's SHA-256 in turn, the last piece being
// what is left. Written by hand, as the manifest is, for the sizes.
std::string Records(const std::vector<Recorded>& archives,
                    const std::vector<Recorded>& indexes,
                    std::string_view software,
                    std::string_view created,
                    const base::DictValue& maker) {
  const auto list = [](const std::vector<Recorded>& files, bool pieces) {
    std::vector<std::string> entries;
    for (const Recorded& file : files) {
      std::string entry = base::StrCat(
          {"    {\n      \"path\": ", JsonString(file.path),
           ",\n      \"hash\": ", JsonString(file.hash),
           ",\n      \"bytes\": ", base::NumberToString(file.bytes)});
      if (pieces) {
        base::StrAppend(&entry, {",\n      \"pieces\": ",
                                 JsonString(base::Base64Encode(file.pieces))});
      }
      entry += "\n    }";
      entries.push_back(std::move(entry));
    }
    return base::JoinString(entries, ",\n");
  };
  return base::StrCat(
      {"{\n  \"format\": ", JsonString(kRecordsFormat),
       ",\n  \"pieceSize\": ", base::NumberToString(kPieceSize),
       ",\n  \"archives\": [\n", list(archives, true),
       "\n  ],\n  \"indexes\": [\n", list(indexes, false),
       "\n  ],\n  \"created\": ", JsonString(created),
       ",\n  \"software\": ", JsonString(software),
       ",\n  \"maker\": ", base::WriteJson(maker).value_or("{}"), "\n}"});
}

// Whether the WACZ `reader` reads has records signed by `signer` -- read
// back, and the signature checked -- that give the archives and index files
// `resources` lists, as they were copied: every archive, and no other.
bool RecordsSignedBy(WaczReader& reader,
                     const ArchiveSigner& signer,
                     const std::vector<Resource>& resources) {
  const WaczReader::Entry* records_entry = reader.Find(kRecordsName);
  const WaczReader::Entry* digest_entry = reader.Find(kRecordsDigestName);
  std::optional<std::vector<uint8_t>> records_bytes =
      records_entry ? reader.ReadEntry(*records_entry) : std::nullopt;
  std::optional<std::vector<uint8_t>> digest_bytes =
      digest_entry ? reader.ReadEntry(*digest_entry) : std::nullopt;
  if (!records_bytes || !digest_bytes) {
    return false;
  }
  std::optional<base::DictValue> digest = base::JSONReader::ReadDict(
      base::as_string_view(*digest_bytes), base::JSON_PARSE_RFC);
  const base::DictValue* signed_data =
      digest ? digest->FindDict("signedData") : nullptr;
  const std::string* hash =
      signed_data ? signed_data->FindString("hash") : nullptr;
  const std::string* signature =
      signed_data ? signed_data->FindString("signature") : nullptr;
  const std::string* public_key =
      signed_data ? signed_data->FindString("publicKey") : nullptr;
  if (!hash || !signature || !public_key ||
      *public_key != signer.public_key() ||
      *hash != Sha256Label(base::as_string_view(*records_bytes)) ||
      !VerifyArchiveSignature(*public_key, *hash, *signature)) {
    return false;
  }
  std::optional<base::DictValue> records = base::JSONReader::ReadDict(
      base::as_string_view(*records_bytes), base::JSON_PARSE_RFC);
  if (!records) {
    return false;
  }
  std::map<std::string, std::string> copied;
  for (const Resource& resource : resources) {
    copied[resource.path] = resource.hash;
  }
  std::set<std::string> given;
  for (const char* key : {"archives", "indexes"}) {
    const base::ListValue* files = records->FindList(key);
    if (!files) {
      return false;
    }
    for (const base::Value& file : *files) {
      const base::DictValue* entry = file.GetIfDict();
      const std::string* path = entry ? entry->FindString("path") : nullptr;
      const std::string* file_hash =
          entry ? entry->FindString("hash") : nullptr;
      auto found = path ? copied.find(*path) : copied.end();
      if (!file_hash || found == copied.end() || found->second != *file_hash) {
        return false;
      }
      given.insert(*path);
    }
  }
  for (const Resource& resource : resources) {
    if (resource.path.starts_with("archive/") &&
        !given.contains(resource.path)) {
      return false;
    }
  }
  return true;
}

// The first page `pages` names.
std::optional<PageEntry> FirstPage(std::string_view pages) {
  for (std::string_view line : base::SplitStringPiece(
           pages, "\n", base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY)) {
    std::optional<base::DictValue> object =
        base::JSONReader::ReadDict(line, base::JSON_PARSE_RFC);
    const std::string* url = object ? object->FindString("url") : nullptr;
    if (!url || url->empty()) {
      continue;
    }
    PageEntry page;
    page.url = *url;
    if (const std::string* ts = object->FindString("ts")) {
      page.timestamp = *ts;
    }
    return page;
  }
  return std::nullopt;
}

// The index, in blocks of lines each gzipped on its own -- "index.cdx.gz" --
// and a line per block saying where it is -- "index.idx". This is the layout
// `wacz create` writes, and what lets a reader of a large archive decompress
// one block of its index instead of all of it.
struct CompressedIndex {
  std::string data;
  std::string blocks;
};

std::optional<CompressedIndex> CompressIndex(
    const std::vector<std::string>& lines) {
  CompressedIndex index;
  index.blocks =
      base::StrCat({"!meta 0 {\"format\": \"cdxj-gzip-1.0\", \"filename\": \"",
                    kIndexDataName, "\"}\n"});
  for (size_t first = 0; first < lines.size(); first += kLinesPerBlock) {
    const size_t last = std::min(lines.size(), first + kLinesPerBlock);
    std::string text;
    for (size_t i = first; i < last; ++i) {
      base::StrAppend(&text, {lines[i], "\n"});
    }
    std::string block;
    if (!compression::GzipCompress(base::as_byte_span(text), &block)) {
      return std::nullopt;
    }
    // A block is found by its first line's key and time.
    const std::string& line = lines[first];
    const size_t time_end = line.find(' ', line.find(' ') + 1);
    base::StrAppend(&index.blocks,
                    {line.substr(0, time_end),
                     " {\"offset\": ", base::NumberToString(index.data.size()),
                     ", \"length\": ", base::NumberToString(block.size()),
                     ", \"digest\": ", JsonString(Sha256Label(block)), "}\n"});
    index.data += block;
  }
  return index;
}

// One of the capture's archives, as it is being packaged. Also one of the
// files beside them that are packaged as they are (ExtraFiles()), whose name
// is then its whole path in the WACZ.
struct Archive {
  base::FilePath path;
  std::string name;
  uint64_t length = 0;
  std::string hash;
};

// The directories a WACZ is made of. A capture's subdirectory of the same name
// would be packaged over them.
constexpr std::string_view kWaczDirectories[] = {"archive", "indexes", "pages",
                                                 kRecordsDirectory};

// The files the embedder left in the capture's subdirectories -- the Markdown
// of each page, say, in "markdown/" -- each to be packaged under the same
// path: "markdown/<page>.md". Only one directory down, since that is as deep
// as WACZ tooling looks for a file the manifest lists (py-wacz matches a
// file's last two path components). Hidden files and directories are left
// out, and so is a directory named as one the WACZ itself is made of.
std::vector<Archive> ExtraFiles(const base::FilePath& directory) {
  std::vector<Archive> extras;
  base::FileEnumerator subdirectories(directory, /*recursive=*/false,
                                      base::FileEnumerator::DIRECTORIES);
  for (base::FilePath subdirectory = subdirectories.Next();
       !subdirectory.empty(); subdirectory = subdirectories.Next()) {
    const std::string directory_name = subdirectory.BaseName().AsUTF8Unsafe();
    if (directory_name.starts_with('.') ||
        std::ranges::find(kWaczDirectories, directory_name) !=
            std::end(kWaczDirectories)) {
      continue;
    }
    base::FileEnumerator files(subdirectory, /*recursive=*/false,
                               base::FileEnumerator::FILES);
    for (base::FilePath path = files.Next(); !path.empty();
         path = files.Next()) {
      const std::string name = path.BaseName().AsUTF8Unsafe();
      if (!name.starts_with('.')) {
        extras.push_back({path, base::StrCat({directory_name, "/", name})});
      }
    }
  }
  std::ranges::sort(extras, {}, &Archive::name);
  return extras;
}

// Whether the entry `name` of the WACZ `reader` reads is stored, `length`
// bytes long, and reads back with the SHA-256 `hash`.
bool ReadsBack(WaczReader& reader,
               const std::string& name,
               uint64_t length,
               const std::string& hash,
               const base::FilePath& path) {
  const WaczReader::Entry* entry = reader.Find(name);
  if (!entry || !entry->stored || entry->uncompressed_size != length) {
    LOG(ERROR) << "WACZ packaging: " << name << " missing from "
               << path.value();
    return false;
  }
  crypto::hash::Hasher hasher(crypto::hash::HashKind::kSha256);
  for (uint64_t read = 0; read < length;) {
    const uint64_t want = std::min<uint64_t>(kCopySize, length - read);
    std::optional<std::vector<uint8_t>> piece =
        reader.ReadAt(*entry, read, want);
    if (!piece || piece->size() != want) {
      LOG(ERROR) << "WACZ packaging: cannot read back " << name;
      return false;
    }
    hasher.Update(*piece);
    read += want;
  }
  if (Sha256Label(hasher) != hash) {
    LOG(ERROR) << "WACZ packaging: " << name << " reads back changed from "
               << path.value();
    return false;
  }
  return true;
}

// Whether the archives in the WACZ at `path`, and the files packaged beside
// them, read back as they were written, and its index as many lines as were
// written into it.
bool Verify(const base::FilePath& path,
            const std::vector<Archive>& archives,
            size_t index_lines,
            const std::vector<Archive>& extras = {}) {
  std::optional<WaczReader> reader = WaczReader::Open(
      base::File(path, base::File::FLAG_OPEN | base::File::FLAG_READ));
  if (!reader) {
    LOG(ERROR) << "WACZ packaging: cannot read back " << path.value();
    return false;
  }
  for (const Archive& archive : archives) {
    if (!ReadsBack(*reader, base::StrCat({"archive/", archive.name}),
                   archive.length, archive.hash, path)) {
      return false;
    }
  }
  for (const Archive& extra : extras) {
    if (!ReadsBack(*reader, extra.name, extra.length, extra.hash, path)) {
      return false;
    }
  }
  std::optional<WaczCollection> collection = WaczCollection::Open(
      base::File(path, base::File::FLAG_OPEN | base::File::FLAG_READ));
  if (!collection || collection->index().size() != index_lines) {
    LOG(ERROR) << "WACZ packaging: the index of " << path.value()
               << " does not read back";
    return false;
  }
  return true;
}

bool WriteWacz(const base::FilePath& path,
               const std::vector<Archive>& archives,
               const std::vector<std::string>& lines,
               std::string_view pages,
               std::string_view software,
               std::string_view title,
               const std::vector<Archive>& extras,
               const ArchiveSigner* signer,
               std::vector<Archive>& written,
               std::vector<Archive>& extras_written,
               std::vector<Archive>& records_written) {
  std::optional<CompressedIndex> index = CompressIndex(lines);
  if (!index) {
    return false;
  }
  base::File file(path, base::File::FLAG_CREATE_ALWAYS |
                            base::File::FLAG_WRITE | base::File::FLAG_READ);
  if (!file.IsValid()) {
    LOG(ERROR) << "WACZ packaging: cannot create " << path.value();
    return false;
  }
  const base::Time now = base::Time::Now();
  ZipWriter zip(std::move(file), now);
  std::vector<Resource> resources;

  auto add = [&](std::string entry_path,
                 base::span<const uint8_t> data) -> bool {
    std::optional<std::string> hash = zip.Add(entry_path, data);
    if (!hash) {
      return false;
    }
    resources.push_back({std::move(entry_path), std::move(*hash), data.size()});
    return true;
  };

  if (!add(base::StrCat({"indexes/", kIndexDataName}),
           base::as_byte_span(index->data)) ||
      !add("indexes/index.idx", base::as_byte_span(index->blocks))) {
    return false;
  }
  std::vector<Recorded> recorded_indexes;
  for (const Resource& resource : resources) {
    recorded_indexes.push_back({resource.path, resource.hash, resource.bytes});
  }
  std::vector<Recorded> recorded_archives;
  for (const Archive& archive : archives) {
    base::File source(archive.path,
                      base::File::FLAG_OPEN | base::File::FLAG_READ);
    const std::string entry_path = base::StrCat({"archive/", archive.name});
    Recorded recorded;
    std::optional<std::string> hash =
        source.IsValid()
            ? zip.AddFile(entry_path, source, archive.length,
                          signer ? &recorded.pieces : nullptr)
            : std::nullopt;
    if (!hash) {
      LOG(ERROR) << "WACZ packaging: cannot copy " << archive.path.value();
      return false;
    }
    Archive copied = archive;
    copied.hash = *hash;
    written.push_back(std::move(copied));
    recorded.path = entry_path;
    recorded.hash = *hash;
    recorded.bytes = archive.length;
    recorded_archives.push_back(std::move(recorded));
    resources.push_back({entry_path, std::move(*hash), archive.length});
  }
  if (!add("pages/pages.jsonl", base::as_byte_span(pages))) {
    return false;
  }
  // Stored, as everything here is, and listed in the manifest like the rest.
  for (const Archive& extra : extras) {
    base::File source(extra.path,
                      base::File::FLAG_OPEN | base::File::FLAG_READ);
    const int64_t length = source.IsValid() ? source.GetLength() : -1;
    std::optional<std::string> hash =
        length >= 0 ? zip.AddFile(extra.name, source,
                                  static_cast<uint64_t>(length))
                    : std::nullopt;
    if (!hash) {
      LOG(ERROR) << "WACZ packaging: cannot copy " << extra.path.value();
      return false;
    }
    Archive copied = extra;
    copied.length = static_cast<uint64_t>(length);
    copied.hash = *hash;
    resources.push_back({extra.name, *hash, copied.length});
    extras_written.push_back(std::move(copied));
  }
  // The records, signed once: they never change.
  if (signer) {
    const std::string records =
        Records(recorded_archives, recorded_indexes, software, Rfc3339(now),
                signer->maker());
    // Its digest names it as "file", not "path": the manifest lists the
    // digest, and a listed JSON file with a "path" reads as a resource.
    const std::string records_digest = signer->SignedDigest(
        "file", kRecordsName, Sha256Label(records), software, now);
    // Read back with the rest.
    const auto add_record = [&](std::string name, const std::string& data) {
      if (!add(name, base::as_byte_span(data))) {
        return false;
      }
      records_written.push_back({base::FilePath(), std::move(name),
                                 data.size(), resources.back().hash});
      return true;
    };
    if (!add_record(kRecordsName, records) ||
        !add_record(kRecordsDigestName, records_digest)) {
      return false;
    }
  }

  const std::string package =
      DataPackage(resources, software, title, Rfc3339(now), FirstPage(pages));
  const std::string hash = Sha256Label(package);
  const std::string digest =
      signer ? signer->SignedDigest("path", "datapackage.json", hash, software,
                                    now)
             : UnsignedDigest(hash);
  if (!zip.Add("datapackage.json", base::as_byte_span(package)) ||
      !zip.Add("datapackage-digest.json", base::as_byte_span(digest))) {
    return false;
  }
  return zip.Finish();
}

// Deletes the capture's loose page list, `pages_file`, once the WACZ at
// `wacz` is known to hold it: when the list it holds reads back as `pages`,
// what was packaged, and the loose file still says only that. A page the
// browser listed after the list was read is in the loose file alone, so then
// the file is kept, as it is when the WACZ can't be read back.
void RemovePackagedPages(const base::FilePath& wacz,
                         const base::FilePath& pages_file,
                         std::string_view pages) {
  std::optional<WaczReader> reader = WaczReader::Open(
      base::File(wacz, base::File::FLAG_OPEN | base::File::FLAG_READ));
  const WaczReader::Entry* entry =
      reader ? reader->Find("pages/pages.jsonl") : nullptr;
  std::optional<std::vector<uint8_t>> packaged =
      entry ? reader->ReadEntry(*entry) : std::nullopt;
  if (!packaged || base::as_string_view(*packaged) != pages) {
    LOG(WARNING) << "WACZ packaging: the page list in " << wacz.value()
                 << " does not read back as packaged; " << pages_file.value()
                 << " is kept";
    return;
  }
  std::string now;
  if (!base::ReadFileToString(pages_file, &now) || now != pages) {
    LOG(WARNING) << "WACZ packaging: " << pages_file.value()
                 << " changed while it was packaged; it is kept";
    return;
  }
  if (!base::DeleteFile(pages_file)) {
    LOG(WARNING) << "WACZ packaging: cannot remove " << pages_file.value();
  }
}

}  // namespace

std::optional<base::FilePath> PackageCapture(
    const base::FilePath& directory,
    std::string_view software,
    std::string_view title,
    scoped_refptr<const ArchiveSigner> signer) {
  // The capture's archives, in the order they were written, which their
  // numbered names sort into.
  std::vector<Archive> archives;
  base::FileEnumerator files(directory, /*recursive=*/false,
                             base::FileEnumerator::FILES);
  for (base::FilePath path = files.Next(); !path.empty(); path = files.Next()) {
    const std::string name = path.BaseName().AsUTF8Unsafe();
    if (name.ends_with(kArchiveSuffix)) {
      archives.push_back({path, name});
    }
  }
  if (archives.empty()) {
    return std::nullopt;
  }
  std::ranges::sort(archives, {}, &Archive::name);

  std::vector<std::string> lines;
  for (Archive& archive : archives) {
    base::File file(archive.path,
                    base::File::FLAG_OPEN | base::File::FLAG_READ);
    if (!file.IsValid()) {
      LOG(ERROR) << "WACZ packaging: cannot open " << archive.path.value();
      return std::nullopt;
    }
    archive.length = static_cast<uint64_t>(file.GetLength());
    WarcIndex index = IndexWarc(file, archive.name);
    // An archive that does not end where its last record does is not one this
    // can vouch for, and its loose file is the only copy.
    if (index.complete_length != archive.length) {
      LOG(ERROR) << "WACZ packaging: " << archive.path.value()
                 << " is not whole records past byte " << index.complete_length
                 << " of " << archive.length << "; left unpackaged";
      return std::nullopt;
    }
    lines.insert(lines.end(), std::make_move_iterator(index.lines.begin()),
                 std::make_move_iterator(index.lines.end()));
  }
  // Sorted, so that a lookup is a search; and a line written twice is kept
  // once, as cdxj-indexer keeps it.
  std::ranges::sort(lines);
  lines.erase(std::unique(lines.begin(), lines.end()), lines.end());

  const base::FilePath pages_file = directory.AppendASCII(kPagesFileName);
  std::string pages;
  const bool has_pages_file =
      base::ReadFileToString(pages_file, &pages) && !pages.empty();
  if (!has_pages_file) {
    pages = kEmptyPageList;
  }

  const base::FilePath wacz =
      directory.Append(directory.BaseName().AddExtensionASCII("wacz"));
  const base::FilePath partial = wacz.AddExtensionASCII(kPartialSuffix);
  const std::vector<Archive> extras = ExtraFiles(directory);
  std::vector<Archive> written;
  std::vector<Archive> extras_written;
  std::vector<Archive> records_written;
  if (!WriteWacz(partial, archives, lines, pages, software, title, extras,
                 signer.get(), written, extras_written, records_written)) {
    base::DeleteFile(partial);
    return std::nullopt;
  }
  std::vector<Archive> read_back = extras_written;
  read_back.insert(read_back.end(), records_written.begin(),
                   records_written.end());
  if (!Verify(partial, written, lines.size(), read_back)) {
    base::DeleteFile(partial);
    return std::nullopt;
  }
  if (!base::ReplaceFile(partial, wacz, nullptr)) {
    LOG(ERROR) << "WACZ packaging: cannot rename " << partial.value();
    base::DeleteFile(partial);
    return std::nullopt;
  }
  // Every archive is now in the WACZ, byte for byte; the loose copies are
  // duplicates. So are the files packaged beside them, and the directories
  // they leave empty.
  for (const Archive& archive : written) {
    if (!base::DeleteFile(archive.path)) {
      LOG(WARNING) << "WACZ packaging: cannot remove " << archive.path.value();
    }
  }
  for (const Archive& extra : extras_written) {
    if (!base::DeleteFile(extra.path)) {
      LOG(WARNING) << "WACZ packaging: cannot remove " << extra.path.value();
    }
  }
  for (const Archive& extra : extras_written) {
    const base::FilePath subdirectory = extra.path.DirName();
    if (base::DirectoryExists(subdirectory) &&
        base::IsDirectoryEmpty(subdirectory)) {
      base::DeleteFile(subdirectory);
    }
  }
  if (has_pages_file) {
    RemovePackagedPages(wacz, pages_file, pages);
  }
  return wacz;
}

bool RetitleWacz(const base::FilePath& wacz,
                 std::string_view title,
                 scoped_refptr<const ArchiveSigner> signer) {
  return RewriteWacz(wacz, std::string(title), {}, std::move(signer));
}

bool RewriteWacz(const base::FilePath& wacz,
                 std::optional<std::string> title,
                 const std::map<std::string, std::string>& entries,
                 scoped_refptr<const ArchiveSigner> signer) {
  // The archives, their index and their signed records stay as they are:
  // what is replaced or added is what describes them.
  for (const auto& [name, data] : entries) {
    if (name.empty() || name == "datapackage.json" ||
        name == "datapackage-digest.json" || name.starts_with("archive/") ||
        name.starts_with("indexes/") ||
        name.starts_with(base::StrCat({kRecordsDirectory, "/"}))) {
      LOG(ERROR) << "WACZ rewriting: " << name << " cannot be given";
      return false;
    }
  }
  std::optional<WaczReader> reader = WaczReader::Open(
      base::File(wacz, base::File::FLAG_OPEN | base::File::FLAG_READ));
  const WaczReader::Entry* manifest_entry =
      reader ? reader->Find("datapackage.json") : nullptr;
  if (!manifest_entry) {
    LOG(ERROR) << "WACZ rewriting: cannot read " << wacz.value();
    return false;
  }
  // What the manifest said besides the title, kept: what made the archive,
  // and when -- and the title too, unless a new one is given. The sizes and
  // digests it gave are worked out again from what is copied, which is what
  // they describe.
  std::optional<std::vector<uint8_t>> manifest_bytes =
      reader->ReadEntry(*manifest_entry);
  std::optional<base::DictValue> manifest =
      manifest_bytes
          ? base::JSONReader::ReadDict(base::as_string_view(*manifest_bytes),
                                       base::JSON_PARSE_RFC)
          : std::nullopt;
  if (!manifest) {
    LOG(ERROR) << "WACZ rewriting: no manifest to keep in " << wacz.value();
    return false;
  }
  const std::string* software = manifest->FindString("software");
  const std::string* created = manifest->FindString("created");
  if (!title) {
    const std::string* kept = manifest->FindString("title");
    title = kept ? *kept : std::string();
  }
  std::optional<WaczCollection> collection = WaczCollection::Open(
      base::File(wacz, base::File::FLAG_OPEN | base::File::FLAG_READ));
  if (!collection) {
    LOG(ERROR) << "WACZ rewriting: cannot read the index of " << wacz.value();
    return false;
  }

  const base::FilePath partial = wacz.AddExtensionASCII(kPartialSuffix);
  base::File file(partial, base::File::FLAG_CREATE_ALWAYS |
                               base::File::FLAG_WRITE | base::File::FLAG_READ);
  if (!file.IsValid()) {
    LOG(ERROR) << "WACZ rewriting: cannot create " << partial.value();
    return false;
  }
  const auto fail = [&] {
    base::DeleteFile(partial);
    return false;
  };
  std::optional<ZipWriter> zip(std::in_place, std::move(file),
                               base::Time::Now());
  std::vector<Resource> resources;
  std::vector<Archive> archives;
  // What was given, as written, to be read back with the archives.
  std::vector<Archive> given;
  std::set<std::string> written;
  std::string pages;
  const auto add_given = [&](const std::string& name,
                             const std::string& data) -> bool {
    std::optional<std::string> hash = zip->Add(name, base::as_byte_span(data));
    if (!hash) {
      LOG(ERROR) << "WACZ rewriting: cannot write " << name << " into "
                 << partial.value();
      return false;
    }
    if (name == "pages/pages.jsonl") {
      pages = data;
    }
    written.insert(name);
    given.push_back({base::FilePath(), name, data.size(), *hash});
    resources.push_back({name, std::move(*hash), data.size()});
    return true;
  };
  // Everything but the manifest and its digest, in the order it was in, with
  // what was given in place of what it replaces.
  for (const WaczReader::Entry* entry : reader->FindAllWithPrefix("")) {
    if (entry->name == "datapackage.json" ||
        entry->name == "datapackage-digest.json") {
      continue;
    }
    if (auto replacement = entries.find(entry->name);
        replacement != entries.end()) {
      if (!add_given(replacement->first, replacement->second)) {
        return fail();
      }
      continue;
    }
    std::optional<std::string> hash;
    if (entry->stored) {
      hash = zip->AddPieces(entry->name, entry->uncompressed_size,
                            [&](uint64_t offset, base::span<uint8_t> piece) {
                              std::optional<std::vector<uint8_t>> read =
                                  reader->ReadAt(*entry, offset, piece.size());
                              if (!read || read->size() != piece.size()) {
                                return false;
                              }
                              piece.copy_from(*read);
                              return true;
                            });
    } else if (std::optional<std::vector<uint8_t>> whole =
                   reader->ReadEntry(*entry)) {
      hash = zip->Add(entry->name, *whole);
    }
    if (!hash) {
      LOG(ERROR) << "WACZ rewriting: cannot copy " << entry->name << " of "
                 << wacz.value();
      return fail();
    }
    if (entry->name == "pages/pages.jsonl") {
      std::optional<std::vector<uint8_t>> page_bytes =
          reader->ReadEntry(*entry);
      pages = page_bytes ? std::string(base::as_string_view(*page_bytes))
                         : std::string();
    }
    if (entry->name.starts_with("archive/")) {
      archives.push_back(
          {base::FilePath(),
           entry->name.substr(std::string_view("archive/").size()),
           entry->uncompressed_size, *hash});
    }
    resources.push_back(
        {entry->name, std::move(*hash), entry->uncompressed_size});
  }
  // And what was given that is new, after the rest.
  for (const auto& [name, data] : entries) {
    if (!written.contains(name) && !add_given(name, data)) {
      return fail();
    }
  }

  const std::string package = DataPackage(
      resources, software ? *software : std::string_view(), *title,
      created ? *created : Rfc3339(base::Time::Now()), FirstPage(pages));
  // Signed again by the archive's maker alone.
  const std::string hash = Sha256Label(package);
  const std::string digest =
      signer && RecordsSignedBy(*reader, *signer, resources)
          ? signer->SignedDigest("path", "datapackage.json", hash,
                                 software ? *software : std::string_view(),
                                 base::Time::Now())
          : UnsignedDigest(hash);
  if (!zip->Add("datapackage.json", base::as_byte_span(package)) ||
      !zip->Add("datapackage-digest.json", base::as_byte_span(digest)) ||
      !zip->Finish()) {
    return fail();
  }
  zip.reset();
  // Read back as packaging is before the original goes, which here is the
  // only copy of the capture there is.
  const size_t index_lines = collection->index().size();
  collection.reset();
  reader.reset();
  if (!Verify(partial, archives, index_lines, given)) {
    return fail();
  }
  if (!base::ReplaceFile(partial, wacz, nullptr)) {
    LOG(ERROR) << "WACZ rewriting: cannot replace " << wacz.value();
    return fail();
  }
  return true;
}

}  // namespace warc
