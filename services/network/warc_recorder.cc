// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "services/network/warc_recorder.h"

#include <algorithm>
#include <utility>

#include "base/check_op.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/logging.h"
#include "base/strings/escape.h"
#include "base/strings/strcat.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"
#include "base/values.h"
#include "components/warc/content_coding.h"
#include "components/warc/sabr_map.h"
#include "net/http/http_util.h"
#include "third_party/zlib/google/compression_utils.h"

namespace network {

namespace {

// Published location of the format this archive claims to follow, repeated in
// every warcinfo record so each is self-describing.
constexpr char kConformsTo[] =
    "https://iipc.github.io/warc-specifications/specifications/warc-format/"
    "warc-1.1/";

// Pseudo-header names used by HTTP/2 and HTTP/3. They carry the information an
// HTTP/1.x request line holds, and must not be emitted as ordinary header
// lines.
// ":scheme" is also a pseudo-header, but it has no HTTP/1.1 equivalent and is
// dropped by the generic filter below rather than being named here.
constexpr char kMethodPseudoHeader[] = ":method";
constexpr char kPathPseudoHeader[] = ":path";
constexpr char kAuthorityPseudoHeader[] = ":authority";

// HTTP message framing is CRLF regardless of platform.
constexpr std::string_view kCrlf = "\r\n";

bool IsPseudoHeader(std::string_view name) {
  return !name.empty() && name.front() == ':';
}

bool StartsWithFieldName(std::string_view line, std::string_view name) {
  return line.size() > name.size() &&
         base::EqualsCaseInsensitiveASCII(line.substr(0, name.size()), name) &&
         line[name.size()] == ':';
}

// Header fields whose values are credentials. An archive that hands its reader
// the session it was captured with is a liability rather than a record, and
// none of these are needed to understand what was served.
constexpr std::string_view kCredentialHeaders[] = {
    "cookie", "set-cookie", "authorization", "proxy-authorization"};

constexpr std::string_view kRedactionMarker = "[redacted]";

// Replaces the value of every credential-bearing field in an HTTP/1.1 header
// block. The field name is kept, in the casing it was sent with, so the record
// still shows that one was present and a reader can tell a redacted request
// from a request that carried no cookie at all. The first line -- the request
// or status line -- is never a header and is left alone.
std::string RedactCredentialHeaders(std::string_view head) {
  std::string out;
  out.reserve(head.size());

  bool first_line = true;
  for (std::string_view line : base::SplitStringPiece(
           head, kCrlf, base::KEEP_WHITESPACE, base::SPLIT_WANT_NONEMPTY)) {
    if (first_line) {
      first_line = false;
      base::StrAppend(&out, {line, kCrlf});
      continue;
    }

    std::string_view name;
    for (std::string_view candidate : kCredentialHeaders) {
      if (StartsWithFieldName(line, candidate)) {
        name = line.substr(0, candidate.size());
        break;
      }
    }
    if (name.empty()) {
      base::StrAppend(&out, {line, kCrlf});
    } else {
      base::StrAppend(&out, {name, ": ", kRedactionMarker, kCrlf});
    }
  }

  // Restore the blank line that terminates the header block.
  out.append(kCrlf);
  return out;
}

// Rewrites an HTTP/1.1 header block so it describes a payload that the network
// stack already decoded: the transfer encoding is gone, so the headers claiming
// it must go too, and the length must match what is actually stored.
std::string RewriteHeadersForDecodedBody(std::string_view head,
                                         size_t body_size) {
  std::string out;
  out.reserve(head.size());

  bool wrote_length = false;
  for (std::string_view line : base::SplitStringPiece(
           head, "\r\n", base::KEEP_WHITESPACE, base::SPLIT_WANT_NONEMPTY)) {
    // The payload is no longer encoded or chunked, so these would misdescribe
    // it. net has already removed chunked framing by this point.
    if (StartsWithFieldName(line, "content-encoding") ||
        StartsWithFieldName(line, "transfer-encoding")) {
      continue;
    }
    if (StartsWithFieldName(line, "content-length")) {
      base::StrAppend(
          &out, {"Content-Length: ", base::NumberToString(body_size), kCrlf});
      wrote_length = true;
      continue;
    }
    base::StrAppend(&out, {line, kCrlf});
  }

  if (!wrote_length) {
    base::StrAppend(
        &out, {"Content-Length: ", base::NumberToString(body_size), kCrlf});
  }

  // Restore the blank line that terminates the header block.
  out.append(kCrlf);
  return out;
}

// Whether `head` claims an encoding that a decoded payload would contradict.
// A response that declared none needs no correction even though the net stack
// nominally did the decoding, and storing its header block verbatim is
// strictly more faithful than reserializing it.
bool DeclaresTransferEncoding(std::string_view head) {
  for (std::string_view line : base::SplitStringPiece(
           head, "\r\n", base::KEEP_WHITESPACE, base::SPLIT_WANT_NONEMPTY)) {
    if (StartsWithFieldName(line, "content-encoding") ||
        StartsWithFieldName(line, "transfer-encoding")) {
      return true;
    }
  }
  return false;
}

// The most a gzipped request body is inflated to, to look for credentials in.
constexpr uint32_t kMaxInflatedRequestBody = 8 * 1024 * 1024;

// Whether a field of a request body is named for a credential: a password, a
// PIN, a one-time code, a secret. Whole words for the short names, which are
// parts of too many others; anywhere in the name for the long ones.
bool NamesCredential(std::string_view field_name) {
  const std::string name = base::ToLowerASCII(field_name);
  for (std::string_view part :
       {"password", "passwd", "passwort", "passcode", "secret", "credential"}) {
    if (name.find(part) != std::string::npos) {
      return true;
    }
  }
  for (std::string_view word : base::SplitStringPiece(
           name, "_-.[] ", base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY)) {
    if (word == "pass" || word == "pwd" || word == "pin" || word == "otp" ||
        word == "totp") {
      return true;
    }
  }
  return false;
}

// Replaces, throughout `value`, what is kept under a name NamesCredential()
// takes for a credential. Whether it replaced anything.
bool RedactCredentialValues(base::Value& value) {
  bool redacted = false;
  if (value.is_dict()) {
    for (auto [name, item] : value.GetDict()) {
      if (NamesCredential(name) && !item.is_dict() && !item.is_list()) {
        item = base::Value(kRedactionMarker);
        redacted = true;
      } else {
        redacted |= RedactCredentialValues(item);
      }
    }
  } else if (value.is_list()) {
    for (base::Value& item : value.GetList()) {
      redacted |= RedactCredentialValues(item);
    }
  }
  return redacted;
}

std::string FindHeader(const net::HttpRawRequestHeaders& headers,
                       std::string_view name) {
  for (const auto& [key, value] : headers.headers()) {
    if (base::EqualsCaseInsensitiveASCII(key, name)) {
      return value;
    }
  }
  return std::string();
}

}  // namespace

WarcExchangeSummary::WarcExchangeSummary() = default;
WarcExchangeSummary::WarcExchangeSummary(const WarcExchangeSummary&) = default;
WarcExchangeSummary& WarcExchangeSummary::operator=(
    const WarcExchangeSummary&) = default;
WarcExchangeSummary::~WarcExchangeSummary() = default;

WarcExchangeRecorder::WarcExchangeRecorder(
    base::WeakPtr<warc::WarcWriter> writer,
    size_t max_body_bytes,
    base::RepeatingCallback<std::string()> warcinfo_id,
    bool redact_credentials)
    : writer_(std::move(writer)),
      max_body_bytes_(max_body_bytes),
      warcinfo_id_(std::move(warcinfo_id)),
      redact_credentials_(redact_credentials),
      date_(base::Time::Now()) {}

WarcExchangeRecorder::~WarcExchangeRecorder() {
  // A load that was cancelled or torn down mid-flight still produced bytes that
  // belong in the archive; record what was seen rather than discarding it.
  if (!finished_ && (has_request_headers_ || has_response_headers_)) {
    if (truncated_reason_.empty() && !body_.empty()) {
      truncated_reason_ = "disconnect";
    }
    EmitRecords();
  }
}

void WarcExchangeRecorder::SetTargetUrl(const GURL& url) {
  target_url_ = url;
}

void WarcExchangeRecorder::SetRequestHeaders(
    const net::HttpRawRequestHeaders& headers,
    const std::string& method) {
  method_ = method;
  std::string block;

  if (!headers.request_line().empty()) {
    // HTTP/1.x: the request line is captured verbatim and already ends in CRLF.
    block = headers.request_line();
  } else {
    // HTTP/2 and HTTP/3 have no request line, so reconstruct one from the
    // pseudo-headers. The origin never saw these bytes in this form, which is
    // what WARC-Protocol on the emitted record records.
    std::string request_method = FindHeader(headers, kMethodPseudoHeader);
    if (request_method.empty()) {
      request_method = method;
    }
    std::string path = FindHeader(headers, kPathPseudoHeader);
    if (path.empty()) {
      path = target_url_.PathForRequest();
    }
    block = base::StrCat({request_method, " ", path, " HTTP/1.1\r\n"});
  }

  // The authority pseudo-header is the HTTP/1.x Host header; carry it over so
  // the reconstructed request is a well-formed HTTP/1.1 message.
  const std::string authority = FindHeader(headers, kAuthorityPseudoHeader);
  if (!authority.empty() && FindHeader(headers, "host").empty()) {
    base::StrAppend(&block, {"Host: ", authority, "\r\n"});
  }

  for (const auto& [name, value] : headers.headers()) {
    if (IsPseudoHeader(name)) {
      continue;
    }
    base::StrAppend(&block, {name, ": ", value, "\r\n"});
  }
  block.append("\r\n");

  request_block_ =
      redact_credentials_ ? RedactCredentialHeaders(block) : std::move(block);
  has_request_headers_ = true;
  request_content_type_ = FindHeader(headers, "content-type");
}

void WarcExchangeRecorder::SetRequestBody(std::string body) {
  if (!redact_credentials_) {
    request_body_ = std::move(body);
    return;
  }
  request_body_ = RedactCredentialFields(request_content_type_, std::move(body))
                      .value_or(std::string());
}

// static
std::optional<std::string> WarcExchangeRecorder::RedactCredentialFields(
    std::string_view content_type,
    std::string body) {
  // A body the page gzipped -- as YouTube does what it sends its API -- is
  // read as what it says, and written back compressed if anything in it was
  // redacted. One too large to inflate safely is not read, and is kept only
  // if it could not hold a credential anyone would read either.
  if (body.size() >= 18 && static_cast<unsigned char>(body[0]) == 0x1f &&
      static_cast<unsigned char>(body[1]) == 0x8b) {
    const base::span<const uint8_t> bytes = base::as_byte_span(body);
    std::string inflated;
    if (compression::GetUncompressedSize(bytes) > kMaxInflatedRequestBody ||
        !compression::GzipUncompress(bytes, &inflated)) {
      return std::nullopt;
    }
    std::optional<std::string> redacted =
        RedactCredentialFields(content_type, inflated);
    if (!redacted) {
      return std::nullopt;
    }
    if (*redacted == inflated) {
      return body;
    }
    std::string recompressed;
    if (!compression::GzipCompress(base::as_byte_span(*redacted),
                                   &recompressed)) {
      return std::nullopt;
    }
    return recompressed;
  }
  const std::string type = base::ToLowerASCII(base::TrimWhitespaceASCII(
      content_type.substr(0, content_type.find(';')), base::TRIM_ALL));
  if (type == "application/x-www-form-urlencoded") {
    std::vector<std::string> fields;
    bool redacted = false;
    for (std::string_view field : base::SplitStringPiece(
             body, "&", base::KEEP_WHITESPACE, base::SPLIT_WANT_ALL)) {
      const size_t equals = field.find('=');
      const std::string_view name = field.substr(0, equals);
      if (equals != std::string_view::npos &&
          NamesCredential(base::UnescapeURLComponent(
              name, base::UnescapeRule::REPLACE_PLUS_WITH_SPACE |
                        base::UnescapeRule::PATH_SEPARATORS |
                        base::UnescapeRule::
                            URL_SPECIAL_CHARS_EXCEPT_PATH_SEPARATORS))) {
        fields.push_back(base::StrCat({name, "=", kRedactionMarker}));
        redacted = true;
      } else {
        fields.emplace_back(field);
      }
    }
    return redacted ? base::JoinString(fields, "&") : std::move(body);
  }
  if (type == "application/json" || type.ends_with("+json") ||
      type == "text/plain") {
    // A JSON body under any of the types it is sent as; one that does not
    // parse is not JSON, and has no fields to name.
    std::optional<base::Value> json =
        base::JSONReader::Read(body, base::JSON_PARSE_RFC);
    if (!json || !RedactCredentialValues(*json)) {
      return body;
    }
    return base::WriteJson(*json).value_or(std::string());
  }
  if (type.starts_with("multipart/")) {
    for (std::string_view name :
         {"password", "passwd", "passcode", "secret", "credential"}) {
      if (base::ToLowerASCII(body).find(name) != std::string::npos) {
        return std::nullopt;
      }
    }
  }
  return body;
}

void WarcExchangeRecorder::SetResponseHeaders(
    scoped_refptr<const net::HttpResponseHeaders> headers) {
  if (!headers) {
    return;
  }

  // raw_headers() stores lines NUL-separated; this restores CRLF framing and
  // appends the blank line that ends the header block. For HTTP/2 and HTTP/3
  // the result is a reconstruction, since no such block was ever transmitted.
  status_code_ = headers->response_code();
  mime_type_.clear();
  headers->GetMimeType(&mime_type_);
  content_coding_ = base::ToLowerASCII(
      headers->GetNormalizedHeader("Content-Encoding").value_or(""));
  response_head_ =
      net::HttpUtil::ConvertHeadersBackToHTTPResponse(headers->raw_headers());
  if (redact_credentials_) {
    response_head_ = RedactCredentialHeaders(response_head_);
  }
  has_response_headers_ = true;
}

void WarcExchangeRecorder::SetRemoteEndpoint(const net::IPEndPoint& endpoint) {
  if (endpoint.address().IsValid()) {
    ip_address_ = endpoint.ToStringWithoutPort();
  }
}

void WarcExchangeRecorder::SetProtocol(const std::string& protocol) {
  protocol_ = protocol;
}

void WarcExchangeRecorder::SetBodyIsWireFormat(bool is_wire_format) {
  body_is_wire_format_ = is_wire_format;
}

void WarcExchangeRecorder::EnableBodySpilling(
    SpillFactory spill_factory,
    base::RepeatingCallback<void(base::File)> return_file) {
  spill_factory_ = std::move(spill_factory);
  return_spill_file_ = std::move(return_file);
}

bool WarcExchangeRecorder::BeginSpill() {
  // A decoded body has its header block rewritten at emit time, which would
  // not match a block digest taken as the bytes streamed past. A body the
  // network stack had nothing to decode -- a video, a PDF, a download -- is
  // stored as it arrived, so it spills as a wire-form body does.
  if (!spill_factory_ || !has_response_headers_ ||
      (!body_is_wire_format_ && DeclaresTransferEncoding(response_head_))) {
    return false;
  }
  std::unique_ptr<warc::WarcBodySpill> spill = spill_factory_.Run();
  if (!spill) {
    return false;
  }

  block_hasher_.emplace(crypto::hash::HashKind::kSha1);
  payload_hasher_.emplace(crypto::hash::HashKind::kSha1);
  // The block is the HTTP header block followed by the body, so the block
  // digest starts from the head.
  block_hasher_->Update(base::as_byte_span(response_head_));
  block_hasher_->Update(body_);
  payload_hasher_->Update(body_);

  spill->Append(std::move(body_));
  body_.clear();
  spill_ = std::move(spill);
  return true;
}

void WarcExchangeRecorder::AddBodyBytes(base::span<const uint8_t> bytes) {
  if (finished_ || bytes.empty()) {
    return;
  }

  if (spill_) {
    block_hasher_->Update(bytes);
    payload_hasher_->Update(bytes);
    spill_->Append(std::vector<uint8_t>(bytes.begin(), bytes.end()));
    return;
  }

  // At the ceiling the body moves to disk rather than being cut short, which
  // removes the limit instead of raising it: once the bytes are spilled their
  // size costs no memory. Truncation below is what happens when there is no
  // spill file to move them to.
  if (body_.size() + bytes.size() > max_body_bytes_ && BeginSpill()) {
    AddBodyBytes(bytes);
    return;
  }

  if (body_.size() >= max_body_bytes_) {
    truncated_reason_ = "length";
    return;
  }

  const size_t room = max_body_bytes_ - body_.size();
  if (bytes.size() > room) {
    // Keep the prefix that fits and mark the record, rather than dropping the
    // body wholesale: a partial payload with an honest WARC-Truncated is more
    // useful than nothing, and silently storing it would be worse than both.
    bytes = bytes.first(room);
    truncated_reason_ = "length";
  }

  body_.insert(body_.end(), bytes.begin(), bytes.end());
}

void WarcExchangeRecorder::SetTruncated(const std::string& reason) {
  // A length truncation is already the strongest statement about the payload;
  // don't overwrite it with a weaker one.
  if (truncated_reason_ != "length") {
    truncated_reason_ = reason;
  }
}

void WarcExchangeRecorder::AddConcurrentRecord(warc::RecordHeader header,
                                               std::string block,
                                               size_t payload_offset) {
  concurrent_records_.push_back(
      {std::move(header), std::move(block), payload_offset});
}

void WarcExchangeRecorder::Finish() {
  if (finished_) {
    return;
  }
  EmitRecords();
}

void WarcExchangeRecorder::SetOnRecorded(ExchangeRecordedCallback on_recorded,
                                         const std::string& browsing_context) {
  on_recorded_ = std::move(on_recorded);
  browsing_context_ = browsing_context;
}

void WarcExchangeRecorder::SetOnResponseWritten(
    ResponseWrittenCallback on_response_written) {
  on_response_written_ = std::move(on_response_written);
}

void WarcExchangeRecorder::EmitRecords() {
  finished_ = true;

  // Taken before writing, which hands a spilled body over with the record.
  WarcExchangeSummary summary;
  summary.url = target_url_;
  summary.method = method_;
  summary.status_code = has_response_headers_ ? status_code_ : 0;
  summary.mime_type = has_response_headers_ ? mime_type_ : std::string();
  summary.body_bytes = spill_ ? spill_->size() : body_.size();
  summary.truncated = !truncated_reason_.empty();
  summary.truncated_reason = truncated_reason_;
  summary.time = date_;
  summary.browsing_context = browsing_context_;

  const bool wrote = WriteRecords();
  summary.dropped = dropped_;
  if (wrote && on_recorded_) {
    on_recorded_.Run(summary);
  }
}

bool WarcExchangeRecorder::WriteRecords() {
  if (!writer_ || !target_url_.is_valid() ||
      (!has_request_headers_ && !has_response_headers_)) {
    return false;
  }

  const std::string target_uri = target_url_.spec();
  // Resolved once: both records belong to the same context, and asking twice
  // would be asking the recorder to mint the same warcinfo twice.
  const std::string warcinfo_id = warcinfo_id_ ? warcinfo_id_.Run() : "";

  // The request record is written first and the response record points back at
  // it with WARC-Concurrent-To. This follows the exchange's chronology and
  // matches what GNU wget produces, which is the ordering most existing tooling
  // has been exercised against.
  std::string request_id;

  if (has_request_headers_) {
    warc::RecordHeader header;
    header.type = warc::RecordType::kRequest;
    header.target_uri = target_uri;
    header.date = date_;
    header.ip_address = ip_address_;
    header.protocol = protocol_;
    header.warcinfo_id = warcinfo_id;
    header.record_id = warc::GenerateRecordId();
    request_id = header.record_id;

    std::vector<uint8_t> block(request_block_.begin(), request_block_.end());
    // The body, where the request had one, is the record's payload.
    block.insert(block.end(), request_body_.begin(), request_body_.end());
    if (!writer_->AddRecord(warc::SerializeRecord(
            header, block, request_block_.size(),
            warc::DigestAlgorithm::kSha1))) {
      dropped_ = true;
    }
  }

  if (has_response_headers_) {
    warc::RecordHeader header;
    header.type = warc::RecordType::kResponse;
    header.target_uri = target_uri;
    header.date = date_;
    header.ip_address = ip_address_;
    header.protocol = protocol_;
    header.truncated = truncated_reason_;
    header.warcinfo_id = warcinfo_id;
    header.concurrent_to = request_id;
    // Named here, so that the records made from this exchange can point at it.
    header.record_id = warc::GenerateRecordId();
    const std::string response_id = header.record_id;
    const auto write_concurrent_records = [&] {
      for (ConcurrentRecord& record : concurrent_records_) {
        record.header.concurrent_to = response_id;
        if (record.header.date.is_null()) {
          record.header.date = date_;
        }
        if (record.header.ip_address.empty()) {
          record.header.ip_address = ip_address_;
        }
        if (record.header.warcinfo_id.empty()) {
          record.header.warcinfo_id = warcinfo_id;
        }
        if (!writer_->AddRecord(warc::SerializeRecord(
                record.header, base::as_byte_span(record.block),
                record.payload_offset, warc::DigestAlgorithm::kSha1))) {
          dropped_ = true;
        }
      }
    };

    if (spill_) {
      EmitSpilledResponseRecord(header);
      write_concurrent_records();
      return true;
    }

    // When the body reaching us was already decoded, the recorded headers must
    // be corrected to describe what is actually stored -- but only if they
    // claim an encoding in the first place.
    const bool needs_rewrite =
        !body_is_wire_format_ && DeclaresTransferEncoding(response_head_);
    const std::string head = needs_rewrite ? RewriteHeadersForDecodedBody(
                                                 response_head_, body_.size())
                                           : response_head_;

    std::vector<uint8_t> block(head.begin(), head.end());
    const size_t payload_offset = block.size();
    block.insert(block.end(), body_.begin(), body_.end());

    if (!writer_->AddRecord(warc::SerializeRecord(
            header, block, payload_offset, warc::DigestAlgorithm::kSha1))) {
      dropped_ = true;
    } else if (on_response_written_) {
      // A body the network stack decoded is stored decoded.
      on_response_written_.Run(target_url_, date_, response_id, status_code_,
                               body_is_wire_format_ ? content_coding_ : "",
                               body_, browsing_context_);
    }
    write_concurrent_records();
  }
  return true;
}

void WarcExchangeRecorder::EmitSpilledResponseRecord(
    const warc::RecordHeader& header) {
  // No more bytes can arrive, so the digests are final even though the block
  // itself is on disk and never was in memory whole.
  std::vector<uint8_t> block_digest(crypto::hash::kSha1Size);
  std::vector<uint8_t> payload_digest(crypto::hash::kSha1Size);
  block_hasher_->Finish(block_digest);
  payload_hasher_->Finish(payload_digest);

  const uint64_t body_size = spill_->size();
  std::vector<uint8_t> head = warc::SerializeRecordHeader(
      header, response_head_.size() + body_size,
      warc::LabelDigest(block_digest, warc::DigestAlgorithm::kSha1),
      warc::LabelDigest(payload_digest, warc::DigestAlgorithm::kSha1));
  // Only the body was spilled, so the HTTP header block still precedes it.
  head.insert(head.end(), response_head_.begin(), response_head_.end());

  // No waiting is needed: the spill wrote on the archive's own file sequence,
  // so every append is already ordered ahead of this record.
  if (writer_ &&
      !writer_->AddRecordWithSpilledBody(std::move(head), std::move(spill_),
                                         body_size, return_spill_file_)) {
    dropped_ = true;
  }
}

WarcRecorder::WarcRecorder(base::File file,
                           const Limits& limits,
                           warc::WarcWriter::Compression compression,
                           bool redact_credentials)
    : writer_(std::make_unique<warc::WarcWriter>(std::move(file),
                                                 limits.max_queued_bytes,
                                                 compression)),
      limits_(limits),
      redact_credentials_(redact_credentials),
      writer_weak_factory_(writer_.get()) {}

WarcRecorder::~WarcRecorder() {
  // An archive that is quietly missing records is worse than one that failed
  // outright, because nothing about the file looks wrong.
  const uint64_t dropped = writer_->dropped_records();
  if (dropped > 0) {
    LOG(ERROR) << "WARC recording: " << dropped
               << " record(s) dropped because the write queue could not keep "
                  "up; the archive is incomplete.";
  }
}

void WarcRecorder::SetRotationPolicy(
    uint64_t max_file_bytes,
    base::RepeatingCallback<void(NextFileCallback)> request_next_file) {
  max_file_bytes_ = max_file_bytes;
  request_next_file_ = std::move(request_next_file);
}

void WarcRecorder::MaybeRotate() {
  if (max_file_bytes_ == 0 || awaiting_next_file_ || !request_next_file_) {
    return;
  }
  if (writer_->bytes_written() < max_file_bytes_) {
    return;
  }

  awaiting_next_file_ = true;
  request_next_file_.Run(
      base::BindOnce(&WarcRecorder::OnNextFile, weak_factory_.GetWeakPtr()));
}

void WarcRecorder::OnNextFile(base::File file, const std::string& filename) {
  awaiting_next_file_ = false;
  if (!file.IsValid()) {
    LOG(ERROR) << "WARC recording stopped: no further file was provided to "
                  "rotate into, so later requests will not be archived.";
  }
  // Nothing waits on the closed file here. Whoever provided the replacement is
  // the one who knows what to do with the one before it, and it says so by
  // replying to its own request.
  Rotate(std::move(file), filename, base::DoNothing());
}

std::unique_ptr<WarcExchangeRecorder> WarcRecorder::CreateExchangeRecorder(
    const std::string& browsing_context) {
  if (paused_) {
    return nullptr;
  }
  MaybeRotate();
  auto recorder = std::make_unique<WarcExchangeRecorder>(
      writer_weak_factory_.GetWeakPtr(), limits_.max_body_bytes,
      WarcinfoResolver(browsing_context), redact_credentials_);
  recorder->SetOnRecorded(exchange_recorded_, browsing_context);
  recorder->SetOnResponseWritten(base::BindRepeating(
      &WarcRecorder::OnResponseWritten, weak_factory_.GetWeakPtr()));
  EnableSpilling(*recorder);
  return recorder;
}

std::unique_ptr<WarcExchangeRecorder> WarcRecorder::CreateCompletionRecorder(
    const std::string& browsing_context) {
  MaybeRotate();
  auto recorder = std::make_unique<WarcExchangeRecorder>(
      writer_weak_factory_.GetWeakPtr(), limits_.max_body_bytes,
      WarcinfoResolver(browsing_context), redact_credentials_);
  recorder->SetOnRecorded(exchange_recorded_, browsing_context);
  recorder->SetOnResponseWritten(base::BindRepeating(
      &WarcRecorder::OnResponseWritten, weak_factory_.GetWeakPtr()));
  EnableSpilling(*recorder);
  return recorder;
}

void WarcRecorder::EnableSpilling(WarcExchangeRecorder& recorder) {
  recorder.EnableBodySpilling(
      // A WeakPtr cannot bind to a method that returns a value, and an
      // exchange recorder may outlive the session recorder.
      base::BindRepeating(
          [](base::WeakPtr<WarcRecorder> self)
              -> std::unique_ptr<warc::WarcBodySpill> {
            return self ? self->TakeBodySpill() : nullptr;
          },
          weak_factory_.GetWeakPtr()),
      base::BindRepeating(&WarcRecorder::ReturnSpillFile,
                          weak_factory_.GetWeakPtr()));
}

void WarcRecorder::SetExchangeRecordedCallback(
    ExchangeRecordedCallback exchange_recorded) {
  exchange_recorded_ = std::move(exchange_recorded);
}

void WarcRecorder::SetRangeCompletionCallback(
    RangeCompletionCallback range_completion) {
  range_completion_ = std::move(range_completion);
}

void WarcRecorder::ReportRangeCompletion(
    const WarcRangeCompletionStatus& status) {
  if (range_completion_) {
    range_completion_.Run(status);
  }
}

void WarcRecorder::SetPaused(bool paused) {
  paused_ = paused;
}

bool WarcRecorder::ClaimRangeCompletion(const GURL& url) {
  // Not claimed, so that the ranges asked for once recording resumes can still
  // have the whole fetched.
  if (paused_) {
    return false;
  }
  return range_completions_.insert(url).second;
}

void WarcRecorder::AddSpillFile(base::File file) {
  if (file.IsValid()) {
    spill_files_.push_back(std::move(file));
  }
}

std::unique_ptr<warc::WarcBodySpill> WarcRecorder::TakeBodySpill() {
  if (spill_files_.empty() || !writer_) {
    return nullptr;
  }
  base::File file = std::move(spill_files_.back());
  spill_files_.pop_back();
  // Start from an empty file: what a previous body left behind is not part
  // of this one's block. A file that can't be emptied leaves the pool.
  if (!file.SetLength(0)) {
    return nullptr;
  }
  file.Seek(base::File::FROM_BEGIN, 0);
  return writer_->CreateBodySpill(std::move(file));
}

void WarcRecorder::ReturnSpillFile(base::File file) {
  AddSpillFile(std::move(file));
}

void WarcRecorder::WriteWarcinfo(const std::string& filename) {
  filename_ = filename;

  // The file-level record, carrying WARC-Filename. Exchanges point at their own
  // context's warcinfo rather than this one, which stands as the header for the
  // file as a whole.
  warc::RecordHeader header;
  header.type = warc::RecordType::kWarcinfo;
  header.date = base::Time::Now();
  header.filename = filename;
  header.record_id = warc::GenerateRecordId();

  std::vector<std::pair<std::string, std::string>> fields = {
      {"software", "Chromium"},
      {"format", "WARC File Format 1.1"},
      {"conformsTo", kConformsTo},
  };
  if (redact_credentials_) {
    fields.emplace_back("redacted",
                        "cookie, set-cookie, authorization, "
                        "proxy-authorization");
  }
  const std::vector<uint8_t> block = warc::BuildWarcinfoBlock(fields);

  writer_->AddRecord(warc::SerializeRecord(header, block, block.size(),
                                           warc::DigestAlgorithm::kSha1));
}

void WarcRecorder::OnResponseWritten(const GURL& url,
                                     base::Time time,
                                     const std::string& record_id,
                                     int status_code,
                                     std::string_view content_coding,
                                     base::span<const uint8_t> body,
                                     const std::string& browsing_context) {
  if (!sabr_maps_ || status_code != 200) {
    return;
  }
  switch (warc::SabrMapBuilder::SourceOf(url)) {
    case warc::SabrMapBuilder::Source::kNone:
      return;
    case warc::SabrMapBuilder::Source::kStream:
      // The digest of the payload, as the record and an index give it, so a
      // reader of the map can tell it was handed the record it names.
      sabr_maps_->AddStreamResponse(
          url, time, record_id,
          warc::ComputeDigest(body, warc::DigestAlgorithm::kSha1), body);
      return;
    case warc::SabrMapBuilder::Source::kPlayer:
      // Stored as it travelled, which for a page is compressed.
      if (std::optional<std::string> text =
              warc::DecodeContentCoding(content_coding, body)) {
        sabr_maps_->AddPlayers(url, time, *text, browsing_context);
      }
      return;
  }
}

void WarcRecorder::WriteSabrMaps() {
  if (!sabr_maps_) {
    return;
  }
  const std::vector<warc::SabrMapBuilder::Map> maps = sabr_maps_->Build();
  sabr_maps_.reset();
  for (const warc::SabrMapBuilder::Map& map : maps) {
    warc::RecordHeader header;
    header.type = warc::RecordType::kResource;
    header.target_uri = warc::SabrMapUri(map.video_id);
    header.date = base::Time::Now();
    header.content_type = warc::kSabrMapContentType;
    header.warcinfo_id = WarcinfoIdForContext(map.browsing_context);
    header.record_id = warc::GenerateRecordId();
    // Written whatever the pause: the map describes what was recorded before,
    // and it is the archive's own, not something more of the person's.
    writer_->AddRecord(warc::SerializeRecord(
        header, base::as_byte_span(map.json), 0, warc::DigestAlgorithm::kSha1));
  }
}

void WarcRecorder::Rotate(base::File file,
                          const std::string& filename,
                          base::OnceClosure on_previous_file_complete) {
  const bool recording_continues = file.IsValid();

  // The archive ends here, and its last file is the one being closed: the
  // segment maps go into it, after every response they name.
  if (!recording_continues) {
    WriteSabrMaps();
  }

  // Handed over before anything below it, so every record that follows lands in
  // the new file. The rotation and the records travel the same queue, which
  // preserves the order they were given in.
  writer_->Rotate(std::move(file));

  // These name warcinfo records that stay behind in the file just closed. Kept,
  // they would leave every record in the new file citing a record it does not
  // contain. WARC 1.1 permits that -- WARC-Warcinfo-ID may cross files -- but a
  // segment that cannot describe itself defeats the point of writing a rotated
  // set at all. Cleared, each context mints a fresh warcinfo into the new file
  // the next time it archives anything, and a context that goes quiet after the
  // rotation costs the new file nothing.
  context_warcinfo_ids_.clear();

  if (recording_continues) {
    WriteWarcinfo(filename);
  } else {
    filename_.clear();
  }

  // Queued behind the rotation, so it reports the outgoing file complete rather
  // than merely handed over. A caller that packages a finished segment cannot
  // act on anything weaker: the records are still draining onto disk when
  // Rotate() returns.
  writer_->Flush(std::move(on_previous_file_complete));
}

base::RepeatingCallback<std::string()> WarcRecorder::WarcinfoResolver(
    const std::string& browsing_context) {
  // An exchange can outlive the session recorder, in which case there is
  // nothing left to attribute it to.
  return base::BindRepeating(
      [](base::WeakPtr<WarcRecorder> self,
         const std::string& context) -> std::string {
        return self ? self->WarcinfoIdForContext(context) : std::string();
      },
      weak_factory_.GetWeakPtr(), browsing_context);
}

bool WarcRecorder::WriteRecord(warc::RecordHeader header,
                               base::span<const uint8_t> block,
                               size_t payload_offset,
                               const std::string& browsing_context) {
  if (paused_ || !writer_) {
    return false;
  }
  MaybeRotate();
  if (header.warcinfo_id.empty()) {
    header.warcinfo_id = WarcinfoIdForContext(browsing_context);
  }
  return writer_->AddRecord(warc::SerializeRecord(
      header, block, payload_offset, warc::DigestAlgorithm::kSha1));
}

const std::string& WarcRecorder::WarcinfoIdForContext(
    const std::string& browsing_context) {
  auto existing = context_warcinfo_ids_.find(browsing_context);
  if (existing != context_warcinfo_ids_.end()) {
    return existing->second;
  }

  warc::RecordHeader header;
  header.type = warc::RecordType::kWarcinfo;
  header.date = base::Time::Now();
  header.record_id = warc::GenerateRecordId();

  // The format defines no field for a browsing context, so the context is
  // described in the warcinfo block -- free-form "application/warc-fields" --
  // and records are bound to it by WARC-Warcinfo-ID. Nothing here is outside
  // the standard: no new named field is invented, and a reader that does not
  // care simply follows the id it already understands.
  std::vector<std::pair<std::string, std::string>> fields = {
      {"software", "Chromium"},
      {"format", "WARC File Format 1.1"},
      {"conformsTo", kConformsTo},
  };
  if (!filename_.empty()) {
    fields.emplace_back("isPartOf", filename_);
  }
  if (redact_credentials_) {
    fields.emplace_back("redacted",
                        "cookie, set-cookie, authorization, "
                        "proxy-authorization");
  }
  if (browsing_context.empty()) {
    fields.emplace_back(
        "description",
        "Requests no page is responsible for, such as the browser's own "
        "background traffic");
  } else {
    fields.emplace_back("browsing-context", browsing_context);
    fields.emplace_back("description",
                        base::StrCat({"Requests made by the browsing context ",
                                      browsing_context}));
  }

  const std::vector<uint8_t> block = warc::BuildWarcinfoBlock(fields);
  writer_->AddRecord(warc::SerializeRecord(header, block, block.size(),
                                           warc::DigestAlgorithm::kSha1));

  return context_warcinfo_ids_.emplace(browsing_context, header.record_id)
      .first->second;
}

}  // namespace network
