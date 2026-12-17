// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef SERVICES_NETWORK_WARC_RECORDER_H_
#define SERVICES_NETWORK_WARC_RECORDER_H_

#include <stddef.h>
#include <stdint.h>

#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "base/component_export.h"
#include "base/containers/span.h"
#include "base/files/file.h"
#include "base/functional/callback.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "base/time/time.h"
#include "components/warc/sabr_map.h"
#include "components/warc/warc_body_spill.h"
#include "components/warc/warc_record.h"
#include "components/warc/warc_writer.h"
#include "crypto/hash.h"
#include "net/base/ip_endpoint.h"
#include "net/http/http_raw_request_headers.h"
#include "net/http/http_response_headers.h"
#include "url/gurl.h"

namespace network {

// Records HTTP exchanges into a WARC file (ISO 28500).
//
// One WarcRecorder exists per recording session — created when the browser
// hands the network service an open file, and living until the service shuts
// down. Each recorded URLLoader owns a WarcExchangeRecorder obtained from it.
//
// Everything here runs on the network sequence. Only in-memory work happens
// there; the underlying warc::WarcWriter moves the actual file I/O to a
// blocking-capable sequence.

// What one exchange put in the archive, without the bytes: enough for whoever
// started a capture to show what is going into it.
struct COMPONENT_EXPORT(NETWORK_SERVICE) WarcExchangeSummary {
  WarcExchangeSummary();
  WarcExchangeSummary(const WarcExchangeSummary&);
  WarcExchangeSummary& operator=(const WarcExchangeSummary&);
  ~WarcExchangeSummary();

  GURL url;
  std::string method;

  // 0 when only the request was recorded.
  int status_code = 0;

  // Lower-cased, without parameters; empty when the response declared none.
  std::string mime_type;

  // The body as stored.
  uint64_t body_bytes = 0;

  bool truncated = false;

  // Why, as WARC-Truncated says: "length" for a body cut off at the in-memory
  // cap with no spill file to take the rest, "disconnect" for one whose
  // connection ended first, and so on. Empty when the body is whole.
  std::string truncated_reason;

  // Whether the write queue had no room for one of the exchange's records, so
  // the archive lacks it.
  bool dropped = false;

  // WARC-Date: when the exchange began.
  base::Time time;

  // The serialized origin of the page the request was made for -- its top
  // frame's, whichever frame asked -- or empty for one no page made. A page
  // still unloading asks as itself, so this tells what it sends then from
  // what the page replacing it asks for.
  std::string browsing_context;
};

// Told about each exchange once its records are handed to the writer.
using ExchangeRecordedCallback =
    base::RepeatingCallback<void(const WarcExchangeSummary&)>;

// Where one of a capture's range completions is: a whole file fetched because
// a page asked for only parts of it (see WarcRangeCompleter).
struct COMPONENT_EXPORT(NETWORK_SERVICE) WarcRangeCompletionStatus {
  enum class State {
    // Claimed for the capture, waiting its turn.
    kQueued,
    kFetching,
    // Over, and its records handed to the writer.
    kDone,
  };

  GURL url;
  State state = State::kQueued;

  // Body bytes received so far.
  uint64_t received_bytes = 0;

  // The body's size as the response declared it, once it has.
  std::optional<uint64_t> expected_bytes;

  // Once kDone, WARC-Truncated's reason when the recorded body ends early;
  // empty when the file is whole.
  std::string truncated_reason;
};

// Told where each of a capture's range completions is, from its claim on.
using RangeCompletionCallback =
    base::RepeatingCallback<void(const WarcRangeCompletionStatus&)>;

// Accumulates a single request/response exchange and emits the resulting pair
// of WARC records when it completes.
//
// A WARC record must state its block's exact length before the block itself, so
// the response body has to be complete before anything can be written. Bodies
// are therefore buffered, and `max_body_bytes` caps that buffer. Past the cap
// the body moves to a spill file where one is free (see EnableBodySpilling());
// where none is, it is truncated and the record is marked
// "WARC-Truncated: length", as the specification requires. Without that
// marking a truncated response would be indistinguishable from a complete
// one.
class COMPONENT_EXPORT(NETWORK_SERVICE) WarcExchangeRecorder {
 public:
  // `warcinfo_id` yields the record id of the warcinfo describing this
  // exchange's browsing context, which is stamped on every record so a reader
  // can attribute it. It is resolved when the records are emitted, not now, so
  // that an exchange which archives nothing does not leave behind a warcinfo
  // describing nothing.
  WarcExchangeRecorder(base::WeakPtr<warc::WarcWriter> writer,
                       size_t max_body_bytes,
                       base::RepeatingCallback<std::string()> warcinfo_id,
                       bool redact_credentials);

  WarcExchangeRecorder(const WarcExchangeRecorder&) = delete;
  WarcExchangeRecorder& operator=(const WarcExchangeRecorder&) = delete;

  // Emits the records if Finish() was never called, so that a load abandoned
  // part-way is still archived rather than silently dropped.
  ~WarcExchangeRecorder();

  // The URL this exchange targets. Must be set before Finish().
  void SetTargetUrl(const GURL& url);

  // The request exactly as it went to the wire, from
  // URLRequest::SetRequestHeadersCallback. `method` is needed because HTTP/2
  // and HTTP/3 carry no request line and it must be reconstructed.
  void SetRequestHeaders(const net::HttpRawRequestHeaders& headers,
                         const std::string& method);

  // The body the request carried, written after its headers in the request
  // record. Call after SetRequestHeaders(), whose Content-Type says how to
  // read it.
  //
  // What a page sends is often what chose the answer: an API that takes the
  // item it is asked for in a POST's body -- YouTube's player, a GraphQL
  // endpoint -- answers every item at the one URL, and an archive without
  // the bodies holds a dozen answers it cannot tell apart. Replay keys a POST
  // by its body for this (see warc::RequestKey()).
  //
  // When credentials are redacted, so are fields of the body that name them
  // -- a password, a PIN, a secret -- in a form or a JSON body; a multipart
  // body that carries one is not written at all, its parts being more than
  // can safely be rewritten.
  void SetRequestBody(std::string body);

  // The response headers, from URLRequest::SetResponseHeadersCallback. That
  // callback reports what the server actually sent, unlike
  // URLRequest::response_headers(), which on a revalidation returns headers
  // merged with the cached entry.
  void SetResponseHeaders(
      scoped_refptr<const net::HttpResponseHeaders> headers);

  // The endpoint the request actually reached, recorded as WARC-IP-Address so
  // the capture stays interpretable after DNS changes.
  void SetRemoteEndpoint(const net::IPEndPoint& endpoint);

  // The negotiated protocol ("http/1.1", "h2", "h3"), recorded because HTTP/2
  // and HTTP/3 header blocks are reconstructed rather than captured.
  void SetProtocol(const std::string& protocol);

  // Whether AddBodyBytes() will receive the payload in its wire form, still
  // carrying whatever transfer encoding the server applied.
  //
  // This must reflect what the network stack actually did for this response,
  // not what was asked of it: net declines to skip decoding in cases the
  // caller cannot predict, such as a response carrying `use-as-dictionary`.
  //
  // When false the body has already been decoded by the network stack, and a
  // recorded header block that claims an encoding is rewritten at emit time to
  // drop Content-Encoding and restate Content-Length. That loses byte
  // fidelity, but the alternative — storing a decoded payload beneath a header
  // claiming it is gzipped — yields a record no reader can correctly
  // interpret.
  void SetBodyIsWireFormat(bool is_wire_format);

  // Response body bytes, in order.
  void AddBodyBytes(base::span<const uint8_t> bytes);

  // Supplies a file to divert the body into once it outgrows the in-memory
  // ceiling, rather than truncating it there. A record must state its length
  // before its block, so without this a whole resource has to be buffered, and
  // a video cannot be.
  //
  // `spill_factory` returns nothing when no file is free, in which case the
  // body stays in memory under the usual cap. Only a body stored as it
  // arrived can spill -- one in wire form, or one that declared no encoding
  // for the network stack to undo. A decoded body has its header block
  // rewritten at emit time to restate its length, which would invalidate a
  // digest taken while the bytes streamed past.
  using SpillFactory =
      base::RepeatingCallback<std::unique_ptr<warc::WarcBodySpill>()>;
  void EnableBodySpilling(
      SpillFactory spill_factory,
      base::RepeatingCallback<void(base::File)> return_file);

  // Marks the body as ending early for a reason other than the size cap.
  // `reason` must be a value the specification defines: "time", "disconnect",
  // or "unspecified".
  void SetTruncated(const std::string& reason);

  // A record to write after the response record, pointing at it with
  // WARC-Concurrent-To: something made from this exchange, such as the
  // `dns:` record of the DNS answer a DNS-over-HTTPS response carried. It
  // takes the exchange's date, WARC-IP-Address and warcinfo unless `header`
  // gives its own, and is written only if the response is. `payload_offset`
  // is where in `block` its payload begins, as for warc::SerializeRecord().
  void AddConcurrentRecord(warc::RecordHeader header,
                           std::string block,
                           size_t payload_offset);

  // Writes the request and response records. Safe to call once; later calls do
  // nothing.
  void Finish();

  // Called with a summary of the exchange, made for `browsing_context` (see
  // WarcExchangeSummary), once its records are handed to the writer -- and
  // not at all when there was nothing to write.
  void SetOnRecorded(ExchangeRecordedCallback on_recorded,
                     const std::string& browsing_context);

  // Told about the response, with its body as stored, once its record is
  // handed to the writer: for whoever reads what a capture's responses say
  // -- WarcRecorder, for YouTube's segment maps. `content_coding` is the one
  // the stored body is in, none where the network stack decoded it. Not told
  // about a body spilled to disk, which holds no page and no stream response,
  // nor about a record the writer had no room for.
  using ResponseWrittenCallback =
      base::RepeatingCallback<void(const GURL& url,
                                   base::Time time,
                                   const std::string& record_id,
                                   int status_code,
                                   std::string_view content_coding,
                                   base::span<const uint8_t> body,
                                   const std::string& browsing_context)>;
  void SetOnResponseWritten(ResponseWrittenCallback on_response_written);

  bool body_truncated() const { return !truncated_reason_.empty(); }
  const std::string& truncated_reason() const { return truncated_reason_; }

  // `body`, a request body of `content_type`, with the values of the fields
  // that carry credentials replaced; nullopt if it carries one that cannot
  // be. Exposed for testing.
  static std::optional<std::string> RedactCredentialFields(
      std::string_view content_type,
      std::string body);

 private:
  // Writes the records, then reports them.
  void EmitRecords();

  // Hands the records to the writer. Returns whether there were any.
  bool WriteRecords();

  // Moves whatever is buffered to disk and starts hashing as bytes go past.
  // Returns false when no spill file was available.
  bool BeginSpill();

  // Queues the response record whose body is already on disk.
  void EmitSpilledResponseRecord(const warc::RecordHeader& header);

  // Whether the writer had no room for one of the records handed to it.
  bool dropped_ = false;

  base::WeakPtr<warc::WarcWriter> writer_;
  const size_t max_body_bytes_;
  const base::RepeatingCallback<std::string()> warcinfo_id_;

  // Whether cookies and authorization headers keep their values. Off by
  // default: recording is reachable from chrome://flags, and a stray archive
  // should not be a working credential.
  const bool redact_credentials_;

  GURL target_url_;
  base::Time date_;

  // For the summary; the records carry these in their header blocks.
  std::string method_;
  int status_code_ = 0;
  std::string mime_type_;
  ExchangeRecordedCallback on_recorded_;
  std::string browsing_context_;
  ResponseWrittenCallback on_response_written_;

  // The response's Content-Encoding, lower-cased; empty where it declared none.
  std::string content_coding_;
  std::string protocol_;
  std::string ip_address_;
  std::string truncated_reason_;

  // The reconstructed request block: request line plus header lines.
  std::string request_block_;
  bool has_request_headers_ = false;
  // The request's Content-Type, and the body written after its headers.
  std::string request_content_type_;
  std::string request_body_;

  // The response header block, in HTTP/1.1 wire form.
  std::string response_head_;
  bool has_response_headers_ = false;
  bool body_is_wire_format_ = false;

  std::vector<uint8_t> body_;

  // Set once the body has been diverted to disk. From then on `body_` stays
  // empty and the digests come from these, since the bytes are never all in
  // memory at once.
  std::unique_ptr<warc::WarcBodySpill> spill_;
  std::optional<crypto::hash::Hasher> block_hasher_;
  std::optional<crypto::hash::Hasher> payload_hasher_;

  SpillFactory spill_factory_;
  base::RepeatingCallback<void(base::File)> return_spill_file_;

  bool finished_ = false;
  struct ConcurrentRecord {
    warc::RecordHeader header;
    std::string block;
    size_t payload_offset = 0;
  };
  std::vector<ConcurrentRecord> concurrent_records_;
};

class COMPONENT_EXPORT(NETWORK_SERVICE) WarcRecorder {
 public:
  struct COMPONENT_EXPORT(NETWORK_SERVICE) Limits {
    // Ceiling on records queued but not yet written. Bodies are far larger than
    // the log entries this pattern is borrowed from, so a slow disk must be
    // allowed to shed load rather than grow memory without bound.
    size_t max_queued_bytes = 64u * 1024 * 1024;

    // How much of a response body is held in memory. A record must state its
    // length before its block, so a body has to be complete before it can be
    // written; this bounds what that costs.
    //
    // It is the only bound on a body, and it is deliberately not a size limit
    // on the resource. Past it the body goes to disk where a spill file is
    // available, which removes the limit rather than raising it -- bytes on
    // disk cost no memory -- and is truncated with "WARC-Truncated: length"
    // only where one is not.
    size_t max_body_bytes = 32u * 1024 * 1024;
  };

  // `file` must already be open for writing: the network service is sandboxed
  // and cannot open arbitrary paths, so the browser process opens it and passes
  // the handle across. `compression` selects the on-disk framing; see
  // warc::WarcWriter::Compression.
  // `redact_credentials` strips the values of cookie and authorization fields
  // from every record, which is the default; the archive says so in its
  // warcinfo, since the block digests then describe the redacted text rather
  // than what crossed the wire.
  WarcRecorder(base::File file,
               const Limits& limits,
               warc::WarcWriter::Compression compression,
               bool redact_credentials);

  WarcRecorder(const WarcRecorder&) = delete;
  WarcRecorder& operator=(const WarcRecorder&) = delete;

  ~WarcRecorder();

  // Returns a recorder for one exchange, or null while recording is paused.
  // `browsing_context` is the serialized top-level origin the request belongs
  // to, or empty for a request no page is responsible for -- the browser's own
  // background traffic. Its body spills to disk past the in-memory cap, as a
  // completion's does, when a spill file is free.
  //
  // Each distinct context gets a warcinfo record of its own, which is how the
  // format groups records inside one file. WARC 1.1 makes WARC-Warcinfo-ID
  // override the positional association a warcinfo otherwise implies ("the
  // WARC-Warcinfo-ID field value overrides any association with a previously
  // occurring warcinfo record"), so contexts may interleave freely -- which
  // they do, since a browser loads several pages at once.
  std::unique_ptr<WarcExchangeRecorder> CreateExchangeRecorder(
      const std::string& browsing_context);

  // Returns a recorder for a whole-resource fetch made to complete a resource
  // the page only requested ranges of. Like any exchange's, its body goes to
  // disk rather than memory once it grows past a threshold, so a completed
  // video costs the archive no more memory than a page subresource. It
  // belongs to the same browsing context as the ranged requests that prompted
  // it.
  std::unique_ptr<WarcExchangeRecorder> CreateCompletionRecorder(
      const std::string& browsing_context);

  // Adds a file to the pool large bodies spill into, one body to a file at a
  // time. The service is sandboxed and cannot open one itself, so the browser
  // opens them alongside the archive, exactly as it does the archive.
  void AddSpillFile(base::File file);

  // Writes the warcinfo record that heads a file, naming it in WARC-Filename.
  // Called before any exchange records reach that file: once when the session
  // starts, and again for each file a rotation opens.
  void WriteWarcinfo(const std::string& filename);

  // Closes the current archive and continues into `file`, which the browser
  // opens for the same reason it opens the first one -- the network service is
  // sandboxed. `filename` names the new file in its own warcinfo, so every
  // segment says what it is called wherever it later ends up.
  //
  // An invalid `file` stops recording instead: later records are discarded, and
  // no warcinfo is written since nothing would receive it.
  //
  // A rotation never splits an exchange. A request and its response are handed
  // to the writer together as one act, and a rotation takes its place in the
  // same queue, so a concurrent pair cannot end up straddling two files.
  //
  // `on_previous_file_complete` runs once the file being closed has been
  // written, flushed and closed -- not merely handed over. Until then the
  // segment is still being drained onto disk, so anything that reads it, such
  // as an index or a container built from it, has to wait for this.
  void Rotate(base::File file,
              const std::string& filename,
              base::OnceClosure on_previous_file_complete);

  // Receives the file a rotation should continue into, and the name to record
  // in its warcinfo. An invalid file declines, which stops recording.
  using NextFileCallback =
      base::OnceCallback<void(base::File file, const std::string& filename)>;

  // Rotates on its own once the file being written passes `max_file_bytes`,
  // asking `request_next_file` for each new file. Zero disables it, which is
  // the default: a session then records into the single file it was given.
  //
  // The threshold is soft, and cannot be otherwise. The size is read between
  // exchanges, the count it reads lags what is queued, and obtaining a file
  // means a round trip to the browser -- so a file passes the threshold and
  // keeps growing until the answer comes back. Records are never split or held
  // to make a file land on a boundary, because a WARC's value is that it is
  // complete, not that it is a particular size.
  void SetRotationPolicy(
      uint64_t max_file_bytes,
      base::RepeatingCallback<void(NextFileCallback)> request_next_file);

  // Pauses recording, or resumes it. While paused, nothing begun is recorded:
  // CreateExchangeRecorder() hands out no recorder, and no range is claimed
  // for completion. What began before -- an exchange already recording, a
  // completion already claimed -- is still written once it finishes, since
  // cutting it off would leave the archive with half of it. The archive stays
  // open throughout; resuming carries on in the same file.
  //
  // For a person archiving a tab who wants what comes next kept out of the
  // archive for a while -- a sign-in, a page that is nobody else's business
  // -- without ending the capture.
  void SetPaused(bool paused);
  bool paused() const { return paused_; }

  // Whether a complete copy of `url` still needs fetching for this capture,
  // claiming it if so. Never while paused. A page asks for dozens of ranges of
  // one file and the archive needs it whole only once; asking the capture
  // rather than whoever fetches means two captures each get their own copy.
  bool ClaimRangeCompletion(const GURL& url);

  // Writes one record of its own, outside any exchange: a `metadata` record
  // of a DNS lookup, say. It belongs to the warcinfo of `browsing_context`,
  // as an exchange's records do, unless `header` names one. Nothing is
  // written while paused. Returns whether the writer took it.
  bool WriteRecord(warc::RecordHeader header,
                   base::span<const uint8_t> block,
                   size_t payload_offset,
                   const std::string& browsing_context);

  // Tells `exchange_recorded` about every exchange recorded from now on --
  // each recorder this hands out reports through it.
  void SetExchangeRecordedCallback(ExchangeRecordedCallback exchange_recorded);

  // Tells `range_completion` where each of this capture's range completions
  // is, from now on: WarcRangeCompleter reports each one through
  // ReportRangeCompletion() as it is claimed, as it runs and once it is over.
  void SetRangeCompletionCallback(RangeCompletionCallback range_completion);
  void ReportRangeCompletion(const WarcRangeCompletionStatus& status);

  base::WeakPtr<WarcRecorder> GetWeakPtr() {
    return weak_factory_.GetWeakPtr();
  }

  warc::WarcWriter& writer_for_testing() { return *writer_; }

 private:
  std::unique_ptr<warc::WarcWriter> writer_;
  const Limits limits_;
  const bool redact_credentials_;

  // Name recorded in the file-level warcinfo record, repeated as `isPartOf` in
  // each context's own warcinfo.
  std::string filename_;

  // Warcinfo record id per browsing context, minted on first sight of one
  // within the current file. Rotation clears them, since the records they name
  // stay behind in the file being closed.
  std::map<std::string, std::string> context_warcinfo_ids_;

  // Asks for a new file if the current one has grown past the threshold.
  // Called where exchanges begin, which is the natural point at which no record
  // is part-written and the network sequence is already here.
  void MaybeRotate();

  // Continues into the file the request came back with, or stops if it
  // declined.
  void OnNextFile(base::File file, const std::string& filename);

  uint64_t max_file_bytes_ = 0;
  base::RepeatingCallback<void(NextFileCallback)> request_next_file_;

  bool paused_ = false;

  // Set while a request for the next file is outstanding. Without it the
  // threshold would be crossed on every exchange until the answer arrived, and
  // each one would ask again.
  bool awaiting_next_file_ = false;

  // Resolves, on demand, the warcinfo id describing `browsing_context`.
  base::RepeatingCallback<std::string()> WarcinfoResolver(
      const std::string& browsing_context);

  // Returns the warcinfo id describing `browsing_context`, writing that
  // warcinfo record the first time the context actually archives something.
  const std::string& WarcinfoIdForContext(const std::string& browsing_context);

  // The spill files not in use. A body takes one when it outgrows memory and
  // it comes back once that body's record is written, which is later than
  // the exchange ends -- so even bodies fetched one after another can find a
  // single file still busy. A body that finds none free stays in memory under
  // the usual cap.
  std::vector<base::File> spill_files_;

  // Lets `recorder` spill into the pool.
  void EnableSpilling(WarcExchangeRecorder& recorder);

  // URLs this capture has completed, is completing, or has queued.
  std::set<GURL> range_completions_;

  ExchangeRecordedCallback exchange_recorded_;

  // What the capture's YouTube streams and the pages naming them hold, read
  // from each response as it is written, for the segment maps written when
  // the capture ends: a map for each video, saying which response holds which
  // of its segments, so that the Wayback Machine -- which finds a capture by
  // its URL alone -- can play it (docs/wayback-video.md). Null once written.
  std::unique_ptr<warc::SabrMapBuilder> sabr_maps_ =
      std::make_unique<warc::SabrMapBuilder>();

  // Hands `body`, a response just written, to `sabr_maps_` where it is a
  // page naming a stream or one of a stream's responses.
  void OnResponseWritten(const GURL& url,
                         base::Time time,
                         const std::string& record_id,
                         int status_code,
                         std::string_view content_coding,
                         base::span<const uint8_t> body,
                         const std::string& browsing_context);

  // Writes the maps, as `resource` records, into the file being written.
  // Called as the archive ends, after the last response it will hold.
  void WriteSabrMaps();
  RangeCompletionCallback range_completion_;

  std::unique_ptr<warc::WarcBodySpill> TakeBodySpill();
  void ReturnSpillFile(base::File file);

  base::WeakPtrFactory<warc::WarcWriter> writer_weak_factory_;
  base::WeakPtrFactory<WarcRecorder> weak_factory_{this};
};

}  // namespace network

#endif  // SERVICES_NETWORK_WARC_RECORDER_H_
