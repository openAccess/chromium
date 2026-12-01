// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "components/warc/warc_indexer.h"

#include <algorithm>
#include <array>
#include <optional>
#include <utility>

#include "base/containers/span.h"
#include "base/files/file.h"
#include "base/json/json_writer.h"
#include "base/memory/raw_ref.h"
#include "base/strings/strcat.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"
#include "base/strings/string_view_util.h"
#include "base/values.h"
#include "components/warc/request_key.h"
#include "components/warc/surt.h"
#include "components/warc/wacz_collection.h"
#include "components/warc/warc_record.h"
#include "crypto/hash.h"
#include "third_party/zlib/zlib.h"
#include "url/gurl.h"

namespace warc {

namespace {

constexpr size_t kReadSize = 64 * 1024;

// How much of each record is kept to be read: its WARC header, its HTTP
// header, and for a request what it sent, which goes into the key of the
// response beside it. The rest of a record is inflated, to find where it
// ends, and not kept.
constexpr size_t kMaxRecordStart = 1024 * 1024;

constexpr std::string_view kBlankLine = "\r\n\r\n";

using Fields = std::vector<std::pair<std::string, std::string>>;

std::string_view FieldValue(const Fields& fields, std::string_view name) {
  for (const auto& [field, value] : fields) {
    if (base::EqualsCaseInsensitiveASCII(field, name)) {
      return value;
    }
  }
  return std::string_view();
}

// Reads the header block at the start of `text`: a first line, then named
// fields up to a blank line. Returns where the block ends, past the blank
// line, or nullopt if it does not end within `text`.
std::optional<size_t> ParseHeaderBlock(std::string_view text,
                                       std::string* first_line,
                                       Fields* fields) {
  const size_t end = text.find(kBlankLine);
  if (end == std::string_view::npos) {
    return std::nullopt;
  }
  bool first = true;
  for (std::string_view line : base::SplitStringPieceUsingSubstr(
           text.substr(0, end), "\r\n", base::KEEP_WHITESPACE,
           base::SPLIT_WANT_ALL)) {
    if (first) {
      *first_line = std::string(line);
      first = false;
      continue;
    }
    // A line that begins with white space continues the field before it.
    if (!line.empty() && (line[0] == ' ' || line[0] == '\t')) {
      if (!fields->empty()) {
        base::StrAppend(&fields->back().second,
                        {" ", base::TrimWhitespaceASCII(line, base::TRIM_ALL)});
      }
      continue;
    }
    const size_t colon = line.find(':');
    if (colon == std::string_view::npos) {
      continue;
    }
    fields->emplace_back(
        base::TrimWhitespaceASCII(line.substr(0, colon), base::TRIM_ALL),
        base::TrimWhitespaceASCII(line.substr(colon + 1), base::TRIM_ALL));
  }
  return end + kBlankLine.size();
}

// A media type without its parameters: "text/html; charset=utf-8" is
// "text/html", as an index records it.
std::string_view BareMediaType(std::string_view content_type) {
  const size_t end = content_type.find_first_of("; \t");
  return base::TrimWhitespaceASCII(content_type.substr(0, end), base::TRIM_ALL);
}

// What a line is made from: the parts of one record a lookup needs.
struct Record {
  std::string type;
  std::string url;
  std::string date;
  std::string id;
  std::string concurrent_to;
  std::string payload_digest;
  std::string content_type;

  // From the HTTP message the block holds, if it holds one.
  bool has_http = false;
  std::string status;
  std::string method;
  std::string http_content_type;
  std::string referer;
  std::string cookie;
  std::string body;

  // Where the record is, and the digest of the bytes it occupies there.
  uint64_t offset = 0;
  uint64_t length = 0;
  std::string record_digest;

  // Taken from the request written beside this response.
  bool joined = false;
  std::string request_referer;
  std::string request_cookie;
  std::string request_method;
  std::string request_content_type;
  std::string request_body;
};

std::optional<Record> ParseRecord(std::string_view start,
                                  uint64_t offset,
                                  uint64_t length,
                                  std::string record_digest) {
  std::string version;
  Fields fields;
  const std::optional<size_t> header_end =
      ParseHeaderBlock(start, &version, &fields);
  if (!header_end || !version.starts_with("WARC/")) {
    return std::nullopt;
  }

  Record record;
  record.type = base::ToLowerASCII(FieldValue(fields, "WARC-Type"));
  // WARC 1.0 wrote the URI in angle brackets; 1.1 does not.
  std::string_view url = FieldValue(fields, "WARC-Target-URI");
  if (url.size() >= 2 && url.front() == '<' && url.back() == '>') {
    url = url.substr(1, url.size() - 2);
  }
  record.url = std::string(url);
  record.date = std::string(FieldValue(fields, "WARC-Date"));
  record.id = std::string(FieldValue(fields, "WARC-Record-ID"));
  record.concurrent_to = std::string(FieldValue(fields, "WARC-Concurrent-To"));
  record.payload_digest =
      std::string(FieldValue(fields, "WARC-Payload-Digest"));
  record.content_type = std::string(FieldValue(fields, "Content-Type"));
  record.offset = offset;
  record.length = length;
  record.record_digest = std::move(record_digest);

  uint64_t content_length = 0;
  base::StringToUint64(FieldValue(fields, "Content-Length"), &content_length);
  std::string_view block = start.substr(*header_end);
  const bool whole = block.size() >= content_length;
  if (block.size() > content_length) {
    block = block.substr(0, content_length);
  }
  std::string_view payload = block;

  // The HTTP message a response, request or revisit of an http or https URI
  // holds, when it holds one -- a revisit may hold nothing past its own
  // header. Decided by the record's type, not its Content-Type, as warcio
  // decides it for cdxj-indexer: a revisit commonly declares no type at all.
  const bool http_type = record.type == "response" ||
                         record.type == "request" || record.type == "revisit";
  if (http_type && !block.empty() &&
      (record.url.starts_with("http:") || record.url.starts_with("https:"))) {
    std::string start_line;
    Fields http_fields;
    const std::optional<size_t> http_end =
        ParseHeaderBlock(block, &start_line, &http_fields);
    if (http_end) {
      record.has_http = true;
      payload = block.substr(*http_end);
      const std::vector<std::string_view> words = base::SplitStringPiece(
          start_line, " ", base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY);
      if (record.type == "request") {
        if (!words.empty()) {
          record.method = base::ToUpperASCII(words[0]);
        }
        record.body = std::string(payload);
      } else if (words.size() >= 2) {
        record.status = std::string(words[1]);
      }
      record.http_content_type =
          std::string(FieldValue(http_fields, "Content-Type"));
      record.referer = std::string(FieldValue(http_fields, "Referer"));
      record.cookie = std::string(FieldValue(http_fields, "Cookie"));
    }
  }

  // A record that carries no payload digest is given one, as cdxj-indexer
  // gives it one -- the browser's own writer leaves the field out of a
  // response with no body. Worked out only for a record held whole, which is
  // every such record the browser writes; a larger one, from some other
  // tool, goes without.
  if (record.payload_digest.empty() && whole && record.type != "request" &&
      record.type != "warcinfo") {
    record.payload_digest =
        LabelDigest(crypto::hash::Hash(crypto::hash::HashKind::kSha1,
                                       base::as_byte_span(payload)),
                    DigestAlgorithm::kSha1);
  }
  return record;
}

// Whether a record is one a replay answers from. A capture's description of
// itself -- a warcinfo, or a resource or metadata record of plain fields --
// is not, and neither is a request, which is reached through its response.
bool IsIndexed(const Record& record) {
  if (record.type == "response" || record.type == "revisit") {
    return true;
  }
  if (record.type == "resource" || record.type == "metadata") {
    return record.content_type != "application/warc-fields";
  }
  return false;
}

// Joins a request and the response written beside it, in either order, if
// that is what `a` and `b` are: the same URI, and `b` naming `a` as the
// record it was written with. Returns whether they were.
bool Join(Record& a, Record& b) {
  if (a.url != b.url || b.concurrent_to != a.id) {
    return false;
  }
  Record* request;
  Record* response;
  if (a.type == "request" && b.type == "response") {
    request = &a;
    response = &b;
  } else if (a.type == "response" && b.type == "request") {
    request = &b;
    response = &a;
  } else {
    return false;
  }
  if (!request->has_http) {
    return true;
  }
  response->joined = true;
  response->request_referer = request->referer;
  response->request_cookie = request->cookie;
  if (request->method == "POST" || request->method == "PUT") {
    response->request_method = request->method;
    response->request_content_type = request->http_content_type;
    response->request_body = request->body;
  }
  return true;
}

void SetIfText(base::DictValue& line,
               std::string_view name,
               std::string_view value) {
  if (!value.empty() && base::IsStringUTF8AllowingNoncharacters(value)) {
    line.Set(name, value);
  }
}

class Lines {
 public:
  Lines(std::string_view filename, std::vector<std::string>& lines)
      : filename_(filename), lines_(lines) {}

  // Records are held one behind, so that a response can be joined to the
  // request written beside it whichever came first.
  void Add(Record record) {
    if (held_ && Join(*held_, record)) {
      Write(*held_);
      Write(record);
      held_.reset();
      return;
    }
    if (held_) {
      Write(*held_);
    }
    held_ = std::move(record);
  }

  void Finish() {
    if (held_) {
      Write(*held_);
      held_.reset();
    }
  }

 private:
  void Write(const Record& record) {
    if (!IsIndexed(record) ||
        !base::IsStringUTF8AllowingNoncharacters(record.url)) {
      return;
    }
    const GURL url(record.url);
    std::string key;
    if (!record.request_method.empty()) {
      key = RequestKey(url, record.request_method, record.request_content_type,
                       record.request_body);
    } else {
      key = ToSurt(url);
    }
    if (key.empty()) {
      key = record.url;
    }

    base::DictValue line;
    line.Set("url", record.url);
    if (record.type == "revisit") {
      line.Set("mime", "warc/revisit");
    } else if (record.type == "response") {
      SetIfText(line, "mime", BareMediaType(record.http_content_type));
    } else {
      SetIfText(line, "mime", BareMediaType(record.content_type));
    }
    if (record.has_http) {
      SetIfText(line, "status", record.status);
    }
    SetIfText(line, "digest", record.payload_digest);
    line.Set("length", base::NumberToString(record.length));
    line.Set("offset", base::NumberToString(record.offset));
    line.Set("filename", filename_);
    if (record.joined) {
      SetIfText(line, "referrer", record.request_referer);
      SetIfText(line, "req.http:cookie", record.request_cookie);
    }
    line.Set("recordDigest", record.record_digest);
    if (!record.request_method.empty()) {
      const std::string query =
          RequestBodyQuery(record.request_content_type, record.request_body);
      line.Set("method", record.request_method);
      // Present even when the body adds nothing to the key, as cdxj-indexer
      // writes it.
      line.Set("requestBody", base::IsStringUTF8AllowingNoncharacters(query)
                                  ? query
                                  : std::string());
      // And whole, where the key had to cut it short: captures alike up to
      // the cut share a key, and replay tells them apart by the rest (see
      // WaczCollection::Lookup()). Only then, so an index of short bodies is
      // what cdxj-indexer would write.
      const std::string full = FullRequestBodyQuery(record.request_content_type,
                                                    record.request_body);
      if (full.size() > query.size() &&
          base::IsStringUTF8AllowingNoncharacters(full)) {
        line.Set("requestBodyFull", full);
      }
    }

    std::optional<std::string> json = base::WriteJson(line);
    if (!json) {
      return;
    }
    lines_->push_back(
        base::StrCat({key, " ", ToIndexTimestamp(record.date), " ", *json}));
  }

  const std::string filename_;
  const raw_ref<std::vector<std::string>> lines_;

  std::optional<Record> held_;
};

std::string Sha256Label(crypto::hash::Hasher& hasher) {
  std::array<uint8_t, crypto::hash::kSha256Size> digest;
  hasher.Finish(digest);
  return base::StrCat({"sha256:", base::HexEncodeLower(digest)});
}

}  // namespace

WarcIndex::WarcIndex() = default;
WarcIndex::WarcIndex(WarcIndex&&) = default;
WarcIndex& WarcIndex::operator=(WarcIndex&&) = default;
WarcIndex::~WarcIndex() = default;

WarcIndex IndexWarc(base::File& file, std::string_view filename) {
  WarcIndex index;
  Lines lines(filename, index.lines);

  z_stream stream = {};
  // 16 added to the window size asks for a gzip wrapper rather than zlib's.
  if (inflateInit2(&stream, 16 + MAX_WBITS) != Z_OK) {
    return index;
  }

  std::vector<uint8_t> input(kReadSize);
  std::vector<uint8_t> output(kReadSize);
  size_t input_size = 0;
  uint64_t read_offset = 0;
  bool end_of_file = false;

  // The record being inflated: where its member began, the start of what it
  // holds, and the digest of the compressed bytes so far.
  uint64_t member_offset = 0;
  std::string start;
  crypto::hash::Hasher member_digest(crypto::hash::HashKind::kSha256);

  while (true) {
    if (stream.avail_in == 0 && !end_of_file) {
      std::optional<size_t> read = file.Read(read_offset, input);
      if (!read) {
        break;
      }
      if (*read == 0) {
        // The last member may still have output to give, with no more input
        // for it to need.
        end_of_file = true;
      }
      read_offset += *read;
      input_size = *read;
      stream.next_in = input.data();
      stream.avail_in = static_cast<uInt>(input_size);
    }

    const size_t input_used = input_size - stream.avail_in;
    stream.next_out = output.data();
    stream.avail_out = static_cast<uInt>(output.size());
    const int result = inflate(&stream, Z_NO_FLUSH);

    // One call never runs past the end of a member, so what it took is all
    // this member's.
    member_digest.Update(base::span(input).subspan(
        input_used, input_size - stream.avail_in - input_used));
    const size_t produced = output.size() - stream.avail_out;
    if (start.size() < kMaxRecordStart) {
      start.append(base::as_string_view(base::span(output).first(
          std::min(produced, kMaxRecordStart - start.size()))));
    }

    if (result == Z_STREAM_END) {
      const uint64_t length = stream.total_in;
      std::optional<Record> record =
          ParseRecord(start, member_offset, length, Sha256Label(member_digest));
      if (record) {
        lines.Add(std::move(*record));
      }
      member_offset += length;
      index.complete_length = member_offset;
      start.clear();
      member_digest = crypto::hash::Hasher(crypto::hash::HashKind::kSha256);
      // The input left over belongs to the next member, and is kept.
      if (inflateReset(&stream) != Z_OK) {
        break;
      }
      continue;
    }
    // Out of input with a member unfinished, or bytes that are not gzip at
    // all: nothing past the last whole member is a record.
    if ((result == Z_BUF_ERROR && (end_of_file || stream.avail_in != 0)) ||
        (result != Z_OK && result != Z_BUF_ERROR)) {
      break;
    }
  }

  inflateEnd(&stream);
  lines.Finish();
  return index;
}

}  // namespace warc
