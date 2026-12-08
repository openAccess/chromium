// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "components/warc/wacz_collection.h"

#include <algorithm>
#include <array>
#include <initializer_list>
#include <memory>
#include <optional>
#include <set>
#include <tuple>
#include <utility>

#include "base/functional/function_ref.h"
#include "base/json/json_reader.h"
#include "base/logging.h"
#include "base/strings/strcat.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"
#include "base/values.h"
#include "components/warc/gzip_member_reader.h"
#include "components/warc/request_key.h"
#include "components/warc/surt.h"
#include "components/warc/warc_record_parser.h"
#include "net/http/http_response_headers.h"
#include "net/http/http_util.h"
#include "third_party/brotli/src/c/include/brotli/decode.h"
#include "third_party/zlib/google/compression_utils.h"
#include "third_party/zstd/src/lib/zstd.h"

namespace warc {

namespace {

constexpr char kArchivePrefix[] = "archive/";
constexpr char kPagesEntry[] = "pages/pages.jsonl";

std::string_view AsStringView(base::span<const uint8_t> data) {
  return std::string_view(reinterpret_cast<const char*>(data.data()),
                          data.size());
}

// The index, whichever way the container keeps it. A ".gz" entry is gzipped
// inside a stored entry, which is what makes the index seekable in a large
// archive even though nothing here seeks into it yet.
std::optional<std::vector<CdxjEntry>> ReadIndex(WaczReader& reader) {
  for (std::string_view name :
       {"indexes/index.cdx.gz", "indexes/index.cdx", "indexes/index.cdxj"}) {
    const WaczReader::Entry* entry = reader.Find(name);
    if (!entry) {
      continue;
    }
    std::optional<std::vector<uint8_t>> raw = reader.ReadEntry(*entry);
    if (!raw) {
      return std::nullopt;
    }
    if (name.ends_with(".gz")) {
      // Written as gzip members so a reader can decompress one block of the
      // index without the rest; read whole here, which is right for an index
      // of thousands and wrong for one of millions.
      std::vector<CdxjEntry> entries;
      base::span<const uint8_t> rest(*raw);
      while (!rest.empty()) {
        size_t consumed = 0;
        std::optional<std::vector<uint8_t>> block =
            InflateGzipMember(rest, &consumed);
        if (!block || consumed == 0) {
          return std::nullopt;
        }
        std::vector<CdxjEntry> block_entries =
            ParseCdxj(AsStringView(*block));
        entries.insert(entries.end(),
                       std::make_move_iterator(block_entries.begin()),
                       std::make_move_iterator(block_entries.end()));
        rest = rest.subspan(consumed);
      }
      return entries;
    }
    return ParseCdxj(AsStringView(*raw));
  }
  return std::nullopt;
}

std::vector<PageEntry> ReadPages(WaczReader& reader) {
  std::vector<PageEntry> pages;
  const WaczReader::Entry* entry = reader.Find(kPagesEntry);
  if (!entry) {
    return pages;
  }
  std::optional<std::vector<uint8_t>> raw = reader.ReadEntry(*entry);
  if (!raw) {
    return pages;
  }
  for (std::string_view line : base::SplitStringPiece(
           AsStringView(*raw), "\n", base::TRIM_WHITESPACE,
           base::SPLIT_WANT_NONEMPTY)) {
    std::optional<base::DictValue> object =
        base::JSONReader::ReadDict(line, base::JSON_PARSE_RFC);
    if (!object) {
      continue;
    }
    const std::string* url = object->FindString("url");
    // The first line declares the format rather than naming a page, and a
    // page without a URL is not one anything can be replayed from.
    if (!url || url->empty()) {
      continue;
    }
    PageEntry page;
    page.url = *url;
    if (const std::string* ts = object->FindString("ts")) {
      page.timestamp = *ts;
    }
    if (const std::string* title = object->FindString("title")) {
      page.title = *title;
    }
    if (const std::string* document = object->FindString("documentUrl")) {
      page.document_url = *document;
    }
    if (const std::string* scheme = object->FindString("colorScheme")) {
      page.color_scheme = *scheme;
    }
    pages.push_back(std::move(page));
  }
  return pages;
}

// Headers that meant one thing when the site sent them and mean another when
// an archive replays them.
//
// Not censorship of the record -- the record still holds them, and a reader
// looking at the archive sees them. These are removed on the way to a renderer
// because their effect outlives the page or reaches outside it, which replay
// has no business doing on a visit to an archive.
void RemoveHeadersUnsafeForReplay(net::HttpResponseHeaders& headers) {
  // Would clear the storage the replay is using, and on the way out would take
  // the archive's own state with it.
  headers.RemoveHeader("Clear-Site-Data");

  // Outlives the tab. A capture of a site that once sent this would go on
  // rewriting later navigations to that host, long after the archive is shut.
  headers.RemoveHeader("Strict-Transport-Security");

  // Reporting is a request to somewhere, and a visit to an archive should
  // reach nowhere. The enforcing policy is left alone: the page had it when it
  // was captured, and replaying the page means replaying what constrained it.
  headers.RemoveHeader("Content-Security-Policy-Report-Only");
  headers.RemoveHeader("Report-To");
  headers.RemoveHeader("Reporting-Endpoints");
  headers.RemoveHeader("NEL");
}

// The content codings a browser asks for, and so the ones a capture of a real
// site holds: gzip still, but brotli and zstd for much of what a large site
// serves. Each is decoded with the library the network service would have
// used, whole, since the body is already whole in memory.

bool DecodeGzip(base::span<const uint8_t> body, std::string& decoded) {
  return compression::GzipUncompress(AsStringView(body), &decoded);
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

// Decodes a body that was stored in the encoding it travelled in.
//
// A capture keeps what arrived on the wire, which is the point of it: the
// bytes and the digests are what the server sent. Serving those bytes is a
// different matter. The network service decodes a response on its way to a
// renderer, and replay does not go through the network service -- so a
// gzipped body handed over untouched arrives at the page as gzip, and the page
// renders it as the binary it is. That is precisely what happened the first
// time a real site was replayed.
//
// So the body is decoded here and the headers are corrected to describe what
// is now being sent. The archive keeps the wire form; what leaves this
// function is what the page saw when it was captured, which is the thing
// replay is for.
//
// Returns false if the body is in an encoding this cannot decode, or will not
// decode, which is better than handing over bytes the page will misread as
// content.
bool DecodeBodyForReplay(ArchivedResponse& response) {
  const std::optional<std::string> encoding =
      response.headers->GetNormalizedHeader("Content-Encoding");
  if (!encoding || encoding->empty()) {
    return true;
  }

  bool (*decode)(base::span<const uint8_t>, std::string&) = nullptr;
  if (base::EqualsCaseInsensitiveASCII(*encoding, "gzip") ||
      base::EqualsCaseInsensitiveASCII(*encoding, "x-gzip")) {
    decode = &DecodeGzip;
  } else if (base::EqualsCaseInsensitiveASCII(*encoding, "br")) {
    decode = &DecodeBrotli;
  } else if (base::EqualsCaseInsensitiveASCII(*encoding, "zstd")) {
    decode = &DecodeZstd;
  } else {
    LOG(ERROR) << "Cannot replay a body stored as " << *encoding
               << "; serving nothing rather than something unreadable.";
    return false;
  }

  // A response with no body -- a redirect, a 204 -- may still name the coding
  // its body would have had. There is nothing to decode, and to every decoder
  // nothing is a stream cut short.
  std::string decoded;
  if (!response.body.empty() && !decode(response.body, decoded)) {
    LOG(ERROR) << "A body stored as " << *encoding << " would not decode.";
    return false;
  }
  response.body.assign(decoded.begin(), decoded.end());

  // The headers described the body as it was stored, and it is not stored any
  // more. Left alone they would have the page decode what is already decoded.
  response.headers->RemoveHeader("Content-Encoding");
  response.headers->RemoveHeader("Transfer-Encoding");
  response.headers->SetHeader("Content-Length",
                              base::NumberToString(response.body.size()));
  return true;
}

// The headers a stored HTTP message begins with, ready to replay; null when
// the block holds no HTTP message. `*body_offset` is where its body begins.
//
// A response's block is the message as it arrived, so the blank line ending
// the headers is always there. A revisit's holds the headers alone, and a
// writer may stop at the last of them; `head_only` takes the whole of such a
// block as the headers.
scoped_refptr<net::HttpResponseHeaders> ParseStoredHead(
    base::span<const uint8_t> block,
    bool head_only,
    size_t* body_offset) {
  const std::string_view text = AsStringView(block);
  size_t header_end = text.find("\r\n\r\n");
  if (header_end == std::string_view::npos) {
    if (!head_only) {
      return nullptr;
    }
    header_end = text.size();
  }

  const size_t body_start = std::min(header_end + 4, text.size());
  auto headers = base::MakeRefCounted<net::HttpResponseHeaders>(
      net::HttpUtil::AssembleRawHeaders(text.substr(0, body_start)));
  if (headers->response_code() == 0) {
    return nullptr;
  }
  RemoveHeadersUnsafeForReplay(*headers);
  if (body_offset) {
    *body_offset = body_start;
  }
  return headers;
}

// Splits the stored HTTP message into its header block and its body. A
// response record holds the message exactly as it arrived, which is why an
// archive can be replayed at all -- and why this is a parse of the wire
// format rather than a reconstruction from parts.
std::optional<ArchivedResponse> ParseStoredResponse(
    base::span<const uint8_t> block) {
  size_t body_offset = 0;
  ArchivedResponse response;
  response.headers = ParseStoredHead(block, /*head_only=*/false, &body_offset);
  if (!response.headers) {
    return std::nullopt;
  }
  const base::span<const uint8_t> body = block.subspan(body_offset);
  response.body.assign(body.begin(), body.end());
  if (!DecodeBodyForReplay(response)) {
    return std::nullopt;
  }
  return response;
}

// A digest without the algorithm's label. Indexers differ on keeping it --
// "sha1:AB..." or "AB..." -- and two digests by different algorithms never
// agree on what is left anyway.
std::string_view DigestValue(std::string_view digest) {
  const size_t colon = digest.rfind(':');
  return colon == std::string_view::npos ? digest : digest.substr(colon + 1);
}

// Which captures a lookup may choose among.
using Accept = base::FunctionRef<bool(const CdxjEntry&)>;

// Whether the site turned the visitor away rather than answering for the
// page: a sign-in wall or a bot check, or a visitor asking too often, any of
// which may let the same visitor in a moment later. Not a page that is not
// there -- a 404 is the site's answer about the page, and is what the capture
// holds of it.
bool TurnedAway(const CdxjEntry& capture) {
  return capture.status == "401" || capture.status == "403" ||
         capture.status == "429";
}

}  // namespace

std::string ToIndexTimestamp(std::string_view time) {
  // Both spellings are the same digits in the same order, so keeping the
  // digits is the whole conversion: "2026-09-10T20:13:54Z" and
  // "20260910201354" arrive at each other.
  std::string digits;
  digits.reserve(14);
  for (char c : time) {
    if (base::IsAsciiDigit(c)) {
      digits.push_back(c);
      if (digits.size() == 14) {
        break;
      }
    }
  }
  return digits;
}

ArchivedResponse::ArchivedResponse() = default;
ArchivedResponse::ArchivedResponse(ArchivedResponse&&) = default;
ArchivedResponse& ArchivedResponse::operator=(ArchivedResponse&&) = default;
ArchivedResponse::~ArchivedResponse() = default;

MissExplanation::MissExplanation() = default;
MissExplanation::MissExplanation(const MissExplanation&) = default;
MissExplanation& MissExplanation::operator=(const MissExplanation&) = default;
MissExplanation::MissExplanation(MissExplanation&&) = default;
MissExplanation& MissExplanation::operator=(MissExplanation&&) = default;
MissExplanation::~MissExplanation() = default;

ReplayRequest::ReplayRequest() = default;
ReplayRequest::ReplayRequest(const ReplayRequest&) = default;
ReplayRequest& ReplayRequest::operator=(const ReplayRequest&) = default;
ReplayRequest::ReplayRequest(ReplayRequest&&) = default;
ReplayRequest& ReplayRequest::operator=(ReplayRequest&&) = default;
ReplayRequest::~ReplayRequest() = default;

std::vector<PageEntry> ReadPageList(base::File file) {
  std::optional<WaczReader> reader = WaczReader::Open(std::move(file));
  if (!reader) {
    return {};
  }
  return ReadPages(*reader);
}

WaczCollection::WaczCollection() = default;
WaczCollection::WaczCollection(WaczCollection&&) = default;
WaczCollection& WaczCollection::operator=(WaczCollection&&) = default;
WaczCollection::~WaczCollection() = default;

std::optional<WaczCollection> WaczCollection::Open(base::File file) {
  std::optional<WaczReader> reader = WaczReader::Open(std::move(file));
  if (!reader) {
    return std::nullopt;
  }

  std::optional<std::vector<CdxjEntry>> index = ReadIndex(*reader);
  // Without an index there is no way to find a record short of reading every
  // archive in the container, which is the situation the index exists to
  // avoid. A container without one is one this cannot serve.
  if (!index) {
    return std::nullopt;
  }

  WaczCollection collection;
  collection.pages_ = ReadPages(*reader);
  collection.index_ = std::move(*index);

  // A lookup searches the index, so the index has to be sorted. It is supposed
  // to arrive that way and usually does, but an index assembled from blocks or
  // appended to by a crawler need not be, and an unsorted one does not fail --
  // it silently fails to find records the archive holds, which is the worst
  // way for an archive to be wrong. Sorting it once at open costs nothing
  // beside reading it.
  std::stable_sort(
      collection.index_.begin(), collection.index_.end(),
      [](const CdxjEntry& a, const CdxjEntry& b) { return a.key < b.key; });
  collection.reader_ = std::move(reader);

  // The index names an archive by its own name; the container holds it under
  // "archive/".
  for (const WaczReader::Entry* entry :
       collection.reader_->FindAllWithPrefix(kArchivePrefix)) {
    collection.archives_.emplace(
        entry->name.substr(std::string_view(kArchivePrefix).size()), entry);
  }
  return collection;
}

std::string WaczCollection::LandingMoment(const GURL& url) const {
  const std::string key = ToSurt(url);
  const PageEntry* first = nullptr;
  for (const PageEntry& page : pages_) {
    if (GURL(page.url) != url) {
      continue;
    }
    if (!first) {
      first = &page;
    }
    // The capture this page's moment would be served, which is the page's
    // own record: the page list dates a page as its record is dated.
    const CdxjEntry* entry =
        key.empty()
            ? nullptr
            : FindNearestCapture(index_, key, ToIndexTimestamp(page.timestamp));
    if (entry && entry->status.size() == 3 && entry->status[0] == '2') {
      return page.timestamp;
    }
  }
  return first ? first->timestamp : std::string();
}

std::vector<PageEntry> WaczCollection::PagesWithDocuments() const {
  std::vector<PageEntry> pages = pages_;
  // A list that says so for any page says so for every page it applies to.
  if (std::ranges::any_of(pages, [](const PageEntry& page) {
        return !page.document_url.empty();
      })) {
    return pages;
  }
  // Seconds between a page being reached and its document being fetched: a
  // document loaded is fetched as the page is reached, and one fetched on its
  // own (see WarcTabCapture::kDocumentFetchDelay) two seconds after.
  constexpr base::TimeDelta kFetchedOnItsOwn = base::Seconds(2);
  std::map<std::string, std::string> last_loaded_by_origin;
  for (PageEntry& page : pages) {
    const GURL url(page.url);
    const base::Time reached =
        ParseIndexTimestamp(ToIndexTimestamp(page.timestamp));
    const auto is_document = [&](const CdxjEntry& capture) {
      return capture.url == page.url && capture.mime == "text/html" &&
             capture.status.size() == 3 && capture.status[0] == '2';
    };
    const CdxjEntry* document = FindNearestCapture(
        index_, ToSurt(url), ToIndexTimestamp(page.timestamp), is_document);
    const std::string origin = url.DeprecatedGetOriginAsURL().spec();
    const bool fetched_on_its_own =
        document && !reached.is_null() &&
        ParseIndexTimestamp(document->timestamp) - reached >= kFetchedOnItsOwn;
    const auto loaded = last_loaded_by_origin.find(origin);
    if (fetched_on_its_own && loaded != last_loaded_by_origin.end()) {
      page.document_url = loaded->second;
    } else {
      last_loaded_by_origin[origin] = page.url;
    }
  }
  return pages;
}

std::optional<ArchivedResponse> WaczCollection::Lookup(
    const GURL& url,
    std::string_view timestamp) {
  ReplayRequest request;
  request.url = url;
  return Lookup(request, timestamp);
}

std::optional<ArchivedResponse> WaczCollection::Lookup(
    const ReplayRequest& request,
    std::string_view timestamp) {
  // The keys the request may be filed under, in the order they are wanted.
  std::vector<std::string> keys;
  keys.push_back(RequestKey(request.url, request.method, request.content_type,
                            request.body));
  if (request.method == "HEAD") {
    keys.push_back(ToSurt(request.url));
  }
  std::erase(keys, std::string());
  if (keys.empty()) {
    return std::nullopt;
  }

  // A capture of the whole resource, if there is one, over a nearer capture
  // of part of it. A media player asks for ranges, and the archive holds the
  // partial responses it was given beside a complete copy fetched to go with
  // them -- fetched after them, so a moment near the page is nearer the parts.
  // The whole can answer any request for the resource, ranged or not; a part
  // answers only the request that was made for it.
  //
  // And within either, a capture of the very URL asked for over one of another
  // URL filed under the same key. SURT drops the scheme and a leading "www.",
  // so "https://nytimes.com/" and "https://www.nytimes.com/" share a key -- and
  // the first redirects to the second, often within the same second. Answering
  // the second with the first's redirect sends the page back to the second
  // forever.
  const std::string moment = ToIndexTimestamp(timestamp);
  const std::string& asked_for = request.url.spec();
  const auto whole = [](const CdxjEntry& capture) {
    return capture.status != "206";
  };
  const auto whole_of_this_url = [&](const CdxjEntry& capture) {
    return whole(capture) && capture.url == asked_for;
  };
  const auto any_of_this_url = [&](const CdxjEntry& capture) {
    return capture.url == asked_for;
  };
  const auto any = [](const CdxjEntry&) { return true; };

  // And under each of those, for a page or a frame, a capture the site let the
  // visitor into over a nearer one in which it turned them away (see
  // TurnedAway()). A bot check answers 401 and reloads the page once it is
  // satisfied; live, the reload is let in, but replayed it asks again at the
  // same moment and would be given the same 401, and reload, without end.
  // Under each, and not over them all: the page's own URL still comes first,
  // since another URL filed under its key is as a rule a redirect to it.
  const auto let_in_first =
      [&](base::FunctionRef<const CdxjEntry*(Accept)> find,
          Accept accept) -> const CdxjEntry* {
    if (!request.accept_closest) {
      if (const CdxjEntry* entry = find([&](const CdxjEntry& capture) {
            return accept(capture) && !TurnedAway(capture);
          })) {
        return entry;
      }
    }
    return find(accept);
  };

  // A body the key holds only the start of leaves captures that differ past
  // the cut under the one key -- YouTube asks for every video at one URL, and
  // names the video four thousand characters into what it sends. Of those,
  // the capture whose whole body agrees most with the request's.
  //
  // A stream that has had all the capture had answers nothing more -- not
  // the last again, which a player asks for again at once, and again.
  bool stream_ended = false;
  if (const CdxjEntry* entry = FindByBody(request, keys.front(), moment,
                                          /*only_if_cut=*/true, stream_ended)) {
    return Read(*entry);
  }
  if (stream_ended) {
    return std::nullopt;
  }

  for (const std::string& key : keys) {
    const auto nearest = [&](Accept accept) {
      return FindNearestCapture(index_, key, moment, accept);
    };
    for (Accept accept : {Accept(whole_of_this_url), Accept(whole),
                          Accept(any_of_this_url), Accept(any)}) {
      if (const CdxjEntry* entry = let_in_first(nearest, accept)) {
        return Read(*entry);
      }
    }
  }
  // A POST or PUT whose body nothing was filed under: the capture whose body
  // agrees with it most, field by field.
  if (const CdxjEntry* entry = FindByBody(
          request, keys.front(), moment, /*only_if_cut=*/false, stream_ended)) {
    return Read(*entry);
  }
  if (stream_ended) {
    return std::nullopt;
  }
  // Only once nothing was filed under the request's own words: what came
  // nearest, for a request any such capture may answer, and for one that
  // only its own may, a capture differing in what the load made for itself.
  for (const std::string& key : keys) {
    const auto closest = [&](Accept accept) {
      return request.accept_closest
                 ? FindClosestCapture(index_, key, moment, accept)
                 : FindCaptureIgnoringVisitValues(index_, key, moment, accept);
    };
    for (Accept accept : {Accept(whole), Accept(any)}) {
      if (const CdxjEntry* entry = let_in_first(closest, accept)) {
        return Read(*entry);
      }
    }
  }
  // Last, for a page or a frame, the capture of the address it added to (see
  // FindCaptureWithFewerParameters()) -- one the site answered with a page.
  // Never a redirect, which could send it on to the address it asked for,
  // and round again.
  if (!request.accept_closest) {
    const auto a_page = [](const CdxjEntry& capture) {
      return capture.status.size() == 3 && capture.status[0] == '2';
    };
    for (const std::string& key : keys) {
      if (const CdxjEntry* entry =
              FindCaptureWithFewerParameters(index_, key, moment, a_page)) {
        return Read(*entry);
      }
    }
  }
  return std::nullopt;
}

MissExplanation WaczCollection::ExplainMiss(const ReplayRequest& request,
                                            std::string_view timestamp) const {
  MissExplanation miss;
  // The keys Lookup() tried, as it made them.
  std::vector<std::string> keys;
  keys.push_back(RequestKey(request.url, request.method, request.content_type,
                            request.body));
  if (request.method == "HEAD") {
    keys.push_back(ToSurt(request.url));
  }
  std::erase(keys, std::string());
  if (keys.empty()) {
    return miss;
  }

  const std::string moment = ToIndexTimestamp(timestamp);
  const auto any = [](const CdxjEntry&) { return true; };
  const auto nearest = [&](MissReason reason, const CdxjEntry& entry) {
    miss.reason = reason;
    miss.url = entry.url;
    miss.method = KeyMethod(entry.key);
    miss.timestamp = entry.timestamp;
    return miss;
  };

  // What Lookup() would have served, had it been readable.
  for (const std::string& key : keys) {
    if (const CdxjEntry* entry = FindNearestCapture(index_, key, moment, any)) {
      return nearest(MissReason::kUnreadable, *entry);
    }
  }
  // The same path by the same method: what Lookup() would have served had it
  // been readable, for a request that takes the closest capture or that one
  // differing only in what the load made for itself answers; and what it
  // would not serve, for one that takes neither.
  if (!request.accept_closest) {
    for (const std::string& key : keys) {
      if (const CdxjEntry* entry =
              FindCaptureIgnoringVisitValues(index_, key, moment, any)) {
        return nearest(MissReason::kUnreadable, *entry);
      }
    }
  }
  for (const std::string& key : keys) {
    if (const CdxjEntry* entry = FindClosestCapture(index_, key, moment, any)) {
      return nearest(request.accept_closest ? MissReason::kUnreadable
                                            : MissReason::kOtherQuery,
                     *entry);
    }
  }
  // The same path by any method -- which is now another method -- nearest in
  // time.
  const base::Time target = ParseIndexTimestamp(moment);
  const CdxjEntry* other_method = nullptr;
  base::TimeDelta other_distance;
  ForEachCaptureOfPath(index_, keys.front(), [&](const CdxjEntry& entry) {
    const base::TimeDelta distance =
        (ParseIndexTimestamp(entry.timestamp) - target).magnitude();
    if (!other_method || distance < other_distance) {
      other_method = &entry;
      other_distance = distance;
    }
  });
  if (other_method) {
    return nearest(MissReason::kOtherMethod, *other_method);
  }
  miss.reason = CapturesOfHost(index_, keys.front()).empty()
                    ? MissReason::kHostNotCaptured
                    : MissReason::kPathNotCaptured;
  return miss;
}

namespace {

// The fields of `url`'s query, each as "?name=value": compared beside a body's,
// and apart from them.
void AddQueryFields(const GURL& url, std::vector<std::string>& fields) {
  for (std::string_view field :
       base::SplitStringPiece(url.query(), "&", base::KEEP_WHITESPACE,
                              base::SPLIT_WANT_NONEMPTY)) {
    fields.push_back(base::StrCat({"?", field}));
  }
}

void SortUnique(std::vector<std::string>& fields) {
  std::ranges::sort(fields);
  fields.erase(std::unique(fields.begin(), fields.end()), fields.end());
}

// `url`'s query, as name and value, sorted.
std::vector<std::pair<std::string, std::string>> QueryOf(const GURL& url) {
  std::vector<std::pair<std::string, std::string>> query;
  for (std::string_view field :
       base::SplitStringPiece(url.query(), "&", base::KEEP_WHITESPACE,
                              base::SPLIT_WANT_NONEMPTY)) {
    const size_t equals = field.find('=');
    query.emplace_back(field.substr(0, equals),
                       equals == std::string_view::npos
                           ? std::string()
                           : std::string(field.substr(equals + 1)));
  }
  std::ranges::sort(query);
  return query;
}

bool IsCount(std::string_view value) {
  return !value.empty() && value.size() <= 12 &&
         std::ranges::all_of(value, base::IsAsciiDigit<char>);
}

using Query = std::vector<std::pair<std::string, std::string>>;

// The name of the one parameter `asked` and `captured` differ in, setting
// aside those in `made_up`, if both give it a count: a request counted.
// Empty where they do not differ at all -- the capture at the request's own
// count -- and null where they differ otherwise.
std::optional<std::string> CountedBy(const Query& asked,
                                     const Query& captured,
                                     const std::set<std::string>& made_up) {
  const auto kept = [&](const Query& query) {
    Query out;
    for (const auto& field : query) {
      if (!made_up.contains(field.first)) {
        out.push_back(field);
      }
    }
    return out;
  };
  const Query a = kept(asked);
  const Query b = kept(captured);
  if (a.size() != b.size()) {
    return std::nullopt;
  }
  std::string counted;
  for (size_t i = 0; i < a.size(); ++i) {
    if (a[i] == b[i]) {
      continue;
    }
    if (a[i].first != b[i].first || !counted.empty() || !IsCount(a[i].second) ||
        !IsCount(b[i].second)) {
      return std::nullopt;
    }
    counted = a[i].first;
  }
  return counted;
}

}  // namespace

const CdxjEntry* WaczCollection::NextInStream(
    const ReplayRequest& request,
    std::string_view key,
    const std::vector<const CdxjEntry*>& candidates,
    bool& is_stream) {
  is_stream = false;
  const Query asked = QueryOf(request.url);
  std::vector<Query> captured;
  for (const CdxjEntry* capture : candidates) {
    captured.push_back(QueryOf(GURL(capture->url)));
  }
  // What the player made up for this visit, and the capture's player for
  // its own: a parameter every capture gives, but none the value the request
  // gives -- YouTube's "cpn", a number for each playback.
  std::set<std::string> made_up;
  for (const auto& [name, value] : asked) {
    bool everywhere = true;
    bool seen = false;
    for (const Query& query : captured) {
      const auto it = std::ranges::find_if(
          query, [&](const auto& field) { return field.first == name; });
      if (it == query.end()) {
        everywhere = false;
        break;
      }
      seen |= it->second == value;
    }
    if (everywhere && !seen && !IsCount(value)) {
      made_up.insert(name);
    }
  }
  std::string counted;
  std::vector<const CdxjEntry*> stream;
  // The capture the request matches outright, but for what the players made
  // up, is the one at the request's own count. It is the stream's as much as
  // the rest: a player begun where the capture's began counts as it counted,
  // and its first request -- the one answered with the start of the video --
  // matches the capture's first outright.
  std::vector<const CdxjEntry*> same_count;
  for (size_t i = 0; i < candidates.size(); ++i) {
    const CdxjEntry* capture = candidates[i];
    const std::optional<std::string> by =
        CountedBy(asked, captured[i], made_up);
    if (!by) {
      continue;
    }
    if (by->empty()) {
      same_count.push_back(capture);
    } else if (counted.empty() || *by == counted) {
      counted = *by;
      stream.push_back(capture);
    }
  }
  if (!counted.empty()) {
    stream.insert(stream.end(), same_count.begin(), same_count.end());
  }
  // A count with one capture is no stream to follow.
  if (stream.size() < 2) {
    return nullptr;
  }
  is_stream = true;
  // In the order the capture made them: by when, and within a second by
  // where they were written.
  std::ranges::sort(stream, [](const CdxjEntry* a, const CdxjEntry* b) {
    return std::tie(a->timestamp, a->filename, a->offset) <
           std::tie(b->timestamp, b->filename, b->offset);
  });

  // A stream saying where its player is and what it holds is answered by
  // that, where its responses say what they hold (see ChooseSabrResponse()).
  if (request.body) {
    if (std::optional<SabrPlayer> player = ReadSabrPlayer(*request.body)) {
      std::vector<const CdxjEntry*> readable;
      std::vector<std::vector<SabrSegment>> held;
      for (const CdxjEntry* capture : stream) {
        if (const std::optional<std::vector<SabrSegment>>& segments =
                SabrSegmentsOf(*capture)) {
          readable.push_back(capture);
          held.push_back(*segments);
        }
      }
      if (std::ranges::any_of(held, [](const std::vector<SabrSegment>& s) {
            return !s.empty();
          })) {
        const std::optional<size_t> chosen = ChooseSabrResponse(*player, held);
        return chosen ? readable[*chosen] : nullptr;
      }
    }
  }

  // Named for the path and the address without its count.
  std::string identity = std::string(key.substr(0, key.find('?')));
  int64_t count = -1;
  for (const auto& [name, value] : asked) {
    if (name == counted) {
      base::StringToInt64(value, &count);
    } else if (!made_up.contains(name)) {
      base::StrAppend(&identity, {"&", name, "=", value});
    }
  }
  StreamPosition& position = streams_[identity];
  // Counted from lower than last time: a player begun again -- the page
  // opened again -- and the stream from its start.
  if (count <= position.last_count) {
    position.next = 0;
  }
  position.last_count = count;
  if (position.next >= stream.size()) {
    return nullptr;
  }
  return stream[position.next++];
}

const std::vector<std::string>& WaczCollection::CapturedFields(
    const CdxjEntry& capture) {
  auto [it, inserted] = captured_fields_.try_emplace(&capture);
  if (inserted) {
    it->second = BodyFields(capture.request_body_full.empty()
                                ? capture.request_body
                                : capture.request_body_full);
    AddQueryFields(GURL(capture.url), it->second);
    SortUnique(it->second);
  }
  return it->second;
}

const std::optional<std::vector<SabrSegment>>& WaczCollection::SabrSegmentsOf(
    const CdxjEntry& capture) {
  auto [it, inserted] = sabr_segments_.try_emplace(&capture);
  if (inserted) {
    std::optional<ArchivedResponse> response = Read(capture);
    std::string mime_type;
    if (response && response->headers->GetMimeType(&mime_type) &&
        base::EqualsCaseInsensitiveASCII(mime_type,
                                         "application/vnd.yt-ump")) {
      it->second = ReadSabrSegments(response->body);
    }
  }
  return it->second;
}

const CdxjEntry* WaczCollection::FindByBody(const ReplayRequest& request,
                                            std::string_view key,
                                            std::string_view moment,
                                            bool only_if_cut,
                                            bool& stream_ended) {
  stream_ended = false;
  if (!request.body || (request.method != "POST" && request.method != "PUT")) {
    return nullptr;
  }
  const std::string whole =
      FullRequestBodyQuery(request.content_type, *request.body);
  if (whole.empty() ||
      (only_if_cut &&
       whole.size() <=
           RequestBodyQuery(request.content_type, *request.body).size())) {
    return nullptr;
  }

  // Every capture of the path by the method, not only those filed under the
  // key: what a page sends differs in more than what it asks for, and the
  // start of it, all the key holds, may differ too.
  const std::string method = KeyMethod(key);
  std::vector<const CdxjEntry*> candidates;
  ForEachCaptureOfPath(index_, key, [&](const CdxjEntry& capture) {
    if ((!capture.request_body.empty() || !capture.request_body_full.empty()) &&
        capture.status != "206" && KeyMethod(capture.key) == method) {
      candidates.push_back(&capture);
    }
  });
  if (candidates.empty()) {
    return nullptr;
  }
  bool is_stream = false;
  const CdxjEntry* next = NextInStream(request, key, candidates, is_stream);
  if (is_stream) {
    stream_ended = !next;
    return next;
  }

  // Each field the request sent counts for a capture that sent it too, the
  // more the fewer captures sent it: a field every capture shares tells none
  // of them apart, and one a single capture shares -- the video asked for,
  // the point the player had buffered to -- tells it from the rest.
  std::vector<std::string> asked = BodyFields(whole);
  AddQueryFields(request.url, asked);
  SortUnique(asked);
  std::map<std::string_view, int> sharing;
  for (const CdxjEntry* capture : candidates) {
    for (const std::string& field : CapturedFields(*capture)) {
      ++sharing[field];
    }
  }
  const base::Time wanted = ParseIndexTimestamp(moment);
  const CdxjEntry* best = nullptr;
  double best_score = 0;
  base::TimeDelta best_distance;
  for (const CdxjEntry* capture : candidates) {
    const std::vector<std::string>& sent = CapturedFields(*capture);
    double score = 0;
    for (const std::string& field : asked) {
      if (std::ranges::binary_search(sent, field)) {
        score += 1.0 / sharing[field];
      }
    }
    const base::TimeDelta distance =
        (ParseIndexTimestamp(capture->timestamp) - wanted).magnitude();
    if (!best || score > best_score ||
        (score == best_score && distance < best_distance)) {
      best = capture;
      best_score = score;
      best_distance = distance;
    }
  }
  return best;
}

std::optional<ArchivedResponse> WaczCollection::Read(const CdxjEntry& entry) {
  std::optional<std::vector<uint8_t>> record_bytes = ReadRecordBytes(entry);
  if (!record_bytes) {
    return std::nullopt;
  }
  std::optional<ParsedRecord> record = ParseRecord(*record_bytes);
  if (!record) {
    return std::nullopt;
  }

  std::optional<ArchivedResponse> response;
  const std::string_view type = record->Field("WARC-Type");
  if (type == "response") {
    response = ParseStoredResponse(record->block);
  } else if (type == "revisit") {
    response = ReadRevisit(entry, *record);
  }
  if (response) {
    response->timestamp = entry.timestamp;
    response->url = entry.url;
  }
  return response;
}

std::optional<ArchivedResponse> WaczCollection::ReadRevisit(
    const CdxjEntry& entry,
    const ParsedRecord& revisit) {
  const CdxjEntry* original_entry = FindRevisited(entry, revisit);
  if (!original_entry) {
    return std::nullopt;
  }
  // Only a response: a revisit points at what holds the payload, and one
  // revisit pointing at another is a record no writer should make.
  std::optional<std::vector<uint8_t>> original_bytes =
      ReadRecordBytes(*original_entry);
  if (!original_bytes) {
    return std::nullopt;
  }
  std::optional<ParsedRecord> original_record = ParseRecord(*original_bytes);
  if (!original_record || original_record->Field("WARC-Type") != "response") {
    return std::nullopt;
  }
  std::optional<ArchivedResponse> original =
      ParseStoredResponse(original_record->block);
  if (!original) {
    return std::nullopt;
  }

  // What the site said this time, with what it sent the first. The headers
  // are the revisit's own -- for another URL they may well differ, in what
  // they allow a page to do with the body if nothing else -- but the body is
  // the original's, decoded, so what they said of its encoding and length no
  // longer holds. A writer that stored the revisit's body as empty says
  // "Content-Length: 0", and would be believed.
  //
  // Except where the revisit holds no HTTP message, or the site answered
  // "not modified": then the original is the answer, as the browser that
  // made the capture had it from its cache.
  scoped_refptr<net::HttpResponseHeaders> headers =
      ParseStoredHead(revisit.block, /*head_only=*/true, nullptr);
  if (!headers || headers->response_code() == 304) {
    return original;
  }
  headers->RemoveHeader("Content-Encoding");
  headers->RemoveHeader("Transfer-Encoding");
  headers->SetHeader("Content-Length",
                     base::NumberToString(original->body.size()));
  if (!headers->HasHeader("Content-Type")) {
    if (std::optional<std::string> content_type =
            original->headers->GetNormalizedHeader("Content-Type")) {
      headers->SetHeader("Content-Type", *content_type);
    }
  }
  original->headers = std::move(headers);
  return original;
}

const CdxjEntry* WaczCollection::FindRevisited(
    const CdxjEntry& entry,
    const ParsedRecord& revisit) const {
  // Where the record says the payload was first captured. Without that, the
  // payload is its own URL's, captured before -- the commoner revisit, a
  // crawler finding a resource unchanged.
  const std::string_view target = revisit.Field("WARC-Refers-To-Target-URI");
  const std::string target_url =
      target.empty() ? entry.url : std::string(target);
  const std::string_view date = revisit.Field("WARC-Refers-To-Date");
  const std::string moment =
      date.empty() ? entry.timestamp : ToIndexTimestamp(date);
  const std::string_view digest = entry.digest.empty()
                                      ? revisit.Field("WARC-Payload-Digest")
                                      : std::string_view(entry.digest);

  // Any capture holding the payload: a response, never the revisit itself,
  // whose digest agrees where both are known.
  const auto holds_payload = [&](const CdxjEntry& capture) {
    if (capture.filename == entry.filename && capture.offset == entry.offset) {
      return false;
    }
    if (capture.mime == "warc/revisit") {
      return false;
    }
    return digest.empty() || capture.digest.empty() ||
           DigestValue(capture.digest) == DigestValue(digest);
  };
  const auto holds_payload_at_target = [&](const CdxjEntry& capture) {
    return capture.url == target_url && holds_payload(capture);
  };

  // A revisit of its own URL is filed under the same key, which for a POST
  // carries the body; another URL's capture is that URL's as a GET.
  const std::string key =
      target_url == entry.url ? entry.key : ToSurt(GURL(target_url));
  if (!key.empty()) {
    for (Accept accept :
         {Accept(holds_payload_at_target), Accept(holds_payload)}) {
      if (const CdxjEntry* found =
              FindNearestCapture(index_, key, moment, accept)) {
        return found;
      }
    }
  }

  // A revisit that names no URL, or one the archive does not hold under it,
  // may still have its payload elsewhere in the archive: an older crawler
  // deduplicated across URLs and recorded only the digest. Nothing but the
  // digest can find that, and only by looking through the whole index.
  if (digest.empty()) {
    return nullptr;
  }
  const base::Time wanted = ParseIndexTimestamp(moment);
  const CdxjEntry* nearest = nullptr;
  base::TimeDelta nearest_distance;
  for (const CdxjEntry& capture : index_) {
    if (capture.digest.empty() || !holds_payload(capture)) {
      continue;
    }
    const base::TimeDelta distance =
        (ParseIndexTimestamp(capture.timestamp) - wanted).magnitude();
    if (!nearest || distance < nearest_distance) {
      nearest = &capture;
      nearest_distance = distance;
    }
  }
  return nearest;
}

std::optional<std::vector<uint8_t>> WaczCollection::ReadRecordBytes(
    const CdxjEntry& entry) {
  const auto archive = archives_.find(entry.filename);
  if (archive == archives_.end()) {
    // The index points into an archive the container does not hold, which can
    // happen where a container was assembled from a larger capture.
    LOG(ERROR) << "WACZ index names a missing archive: " << entry.filename;
    return std::nullopt;
  }

  std::optional<std::vector<uint8_t>> stored =
      reader_->ReadAt(*archive->second, entry.offset, entry.length);
  if (!stored) {
    return std::nullopt;
  }

  // A gzipped archive stores each record as a member of its own, so the bytes
  // the index pointed at are that member and nothing else.
  if (archive->second->name.ends_with(".gz")) {
    return InflateGzipMember(*stored, nullptr);
  }
  return stored;
}

}  // namespace warc
