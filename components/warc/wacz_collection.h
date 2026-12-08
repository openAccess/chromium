// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef COMPONENTS_WARC_WACZ_COLLECTION_H_
#define COMPONENTS_WARC_WACZ_COLLECTION_H_

#include <stdint.h>

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/files/file.h"
#include "base/memory/scoped_refptr.h"
#include "components/warc/cdxj.h"
#include "components/warc/sabr.h"
#include "components/warc/wacz_reader.h"
#include "net/http/http_response_headers.h"
#include "url/gurl.h"

namespace warc {

struct ParsedRecord;

// An archived response, as it was stored.
struct ArchivedResponse {
  ArchivedResponse();
  ArchivedResponse(const ArchivedResponse&) = delete;
  ArchivedResponse& operator=(const ArchivedResponse&) = delete;
  ArchivedResponse(ArchivedResponse&&);
  ArchivedResponse& operator=(ArchivedResponse&&);
  ~ArchivedResponse();

  scoped_refptr<net::HttpResponseHeaders> headers;

  // The entity body, decoded. The archive stores what arrived on the wire --
  // a gzipped response is stored gzipped, which is what the digests cover --
  // but replay does not pass through the network service, so nothing between
  // here and the page would decode it. The headers are corrected to match, so
  // what a caller gets is what the page saw when it was captured.
  std::vector<uint8_t> body;

  // When this was captured, as the index records it.
  std::string timestamp;

  // The URL it was captured for, as the index records it. Not always the one
  // asked for: a capture of another URL filed under the same key, or the
  // closest capture of a subresource, may answer instead.
  std::string url;
};

// What a page asked for: as much of the request as decides which capture
// answers it.
struct ReplayRequest {
  ReplayRequest();
  ReplayRequest(const ReplayRequest&);
  ReplayRequest& operator=(const ReplayRequest&);
  ReplayRequest(ReplayRequest&&);
  ReplayRequest& operator=(ReplayRequest&&);
  ~ReplayRequest();

  GURL url;
  std::string method = "GET";

  // What a POST or PUT sent, and what it said it was. Null when the body is
  // not known here (see RequestKey()).
  std::string content_type;
  std::optional<std::string> body;

  // Whether a capture of the same resource asked for in other words may
  // answer when there is none of it (see FindClosestCapture()).
  //
  // Not for a page: a visit to a page the archive does not hold should land
  // on one saying so, not on whichever page lay nearest. What a page fetches
  // as it loads is another matter. Asked for the moment it was captured, it
  // would have had the answer stored; it misses only because its request
  // carries something new each time.
  //
  // A page or a frame may carry something new too, and is answered by a
  // capture differing from it only in that (see
  // FindCaptureIgnoringVisitValues()) whether or not this is set.
  bool accept_closest = false;
};

// Why an archive holds nothing that answers a request -- which says whether
// the capture or the replay is the one to look at.
enum class MissReason {
  // Not known, or not a miss.
  kUnknown,
  // Nothing was captured from the request's host. Most often a page reaching,
  // on replay, somewhere it did not reach when captured: an ad picked anew, a
  // host chosen as the page runs.
  kHostNotCaptured,
  // The host was captured, but nothing at the request's URL path: the capture
  // never saw this resource asked for.
  kPathNotCaptured,
  // The path was captured by the request's method, but with another query --
  // and the request is one that only a capture of its own URL answers, a page
  // or a frame (see ReplayRequest::accept_closest), with a query differing in
  // more than what a load makes for itself.
  kOtherQuery,
  // The path was captured, but only by other methods: a POST where the
  // capture holds GETs, say.
  kOtherMethod,
  // A capture answers the request, but it holds part of the resource only,
  // and not the bytes asked for.
  kRangeNotHeld,
  // The index lists a capture that would answer the request, but its record
  // could not be read -- or the archive could not be read at all.
  kUnreadable,
};

// Why a request missed, and the capture that came nearest to answering it.
struct MissExplanation {
  MissExplanation();
  MissExplanation(const MissExplanation&);
  MissExplanation& operator=(const MissExplanation&);
  MissExplanation(MissExplanation&&);
  MissExplanation& operator=(MissExplanation&&);
  ~MissExplanation();

  MissReason reason = MissReason::kUnknown;

  // The nearest capture, where there is one: the URL it was captured for,
  // the method it was asked by, and when, as the index writes a time. Empty
  // for a host or a path never captured.
  std::string url;
  std::string method;
  std::string timestamp;
};

// The 14 digits an index keys a capture time by, from either that or the
// RFC 3339 a page list writes ("2026-09-10T20:13:54Z"). The two halves of a
// WACZ spell a time differently, so anything replaying a page from the page
// list has to pass its time through this or it will look for a capture at no
// time at all and be given the earliest one instead.
std::string ToIndexTimestamp(std::string_view time);

// One page a capture visited, from the list a WACZ carries.
struct PageEntry {
  std::string url;
  std::string timestamp;
  std::string title;
  // For a page a site reached within a document -- YouTube going from video
  // to video -- the address of the document it was reached within, which is
  // where a replay has to begin to reach it as the capture did; empty for a
  // page loaded as a document of its own.
  std::string document_url;
  // "dark" or "light": the color scheme it was captured in, or empty where
  // the list does not say.
  std::string color_scheme;
};

// The pages a WACZ says it captured, or an empty list if it names none or
// cannot be read.
//
// Separate from opening a collection because it is a smaller question than
// being ready to answer for one: this reads the container's directory and one
// small entry, where opening reads and sorts the whole index. It is also the
// question that comes first, since until a browser knows which of an
// archive's URLs were pages there is nothing for it to land on.
std::vector<PageEntry> ReadPageList(base::File file);

// A WACZ opened for reading: the index held in memory, the archives read
// where they lie.
//
// This is what a replay serves from. A request arrives, and the collection
// answers it out of the archive or says it has nothing -- which is the whole
// of replay, less the plumbing that carries the answer to a renderer.
class WaczCollection {
 public:
  WaczCollection(const WaczCollection&) = delete;
  WaczCollection& operator=(const WaczCollection&) = delete;

  WaczCollection(WaczCollection&&);
  WaczCollection& operator=(WaczCollection&&);

  ~WaczCollection();

  // Opens `file` and reads its index and page list. Returns nullopt if it is
  // not a container this can read, or holds no index.
  static std::optional<WaczCollection> Open(base::File file);

  // The response stored for `url` at the capture nearest `timestamp`, or
  // nullopt if the archive does not hold it.
  //
  // Nothing here falls back to the network, because there is nothing to fall
  // back to: a collection knows only what it holds. A caller that wants the
  // live web has to go and ask for it, deliberately and somewhere else.
  //
  // `timestamp` may be written either way a WACZ writes one; it is passed
  // through ToIndexTimestamp() so that a page's own time can be handed
  // straight back.
  //
  // A capture of the whole resource is preferred to a nearer capture of part
  // of it -- a 206 -- which is served only where there is nothing else.
  //
  // A page or a frame is answered from a capture in which the site let the
  // visitor in over a nearer one in which it turned them away: a 401, 403 or
  // 429, a sign-in wall or a bot check. A bot check reloads the page once it
  // is satisfied, and live the reload is let in; replayed, it asks again at
  // the same moment, and given the same refusal would reload without end. A
  // page the site only ever refused is served as refused, and anything else
  // it said about a page -- a 404 above all -- as it said it.
  //
  // A revisit record -- a capture that found a payload the archive already
  // held -- is answered with its own headers and that payload. One whose
  // payload the archive does not hold answers nothing.
  std::optional<ArchivedResponse> Lookup(const GURL& url,
                                         std::string_view timestamp);

  // As above, for a request by any method. A request other than a GET is
  // found by what it sent as well as its URL (see RequestKey()). A HEAD the
  // capture never made is answered by a GET of the same URL, whose headers
  // are what the HEAD would have been told; leaving out the body is for the
  // caller.
  std::optional<ArchivedResponse> Lookup(const ReplayRequest& request,
                                         std::string_view timestamp);

  // Why Lookup() finds nothing for `request` at `timestamp`, from what the
  // index holds of its host and its path. Asked of a request that Lookup()
  // does answer, says kUnreadable, since then only reading it could fail.
  //
  // A miss is a fact about the archive, and does not say whether the capture
  // or the replay fell short. This does: a host or path never captured is the
  // capture's; one captured in other words is the replay's to match.
  MissExplanation ExplainMiss(const ReplayRequest& request,
                              std::string_view timestamp) const;

  // The pages the capture visited. Replay has to start somewhere, and this is
  // the only record of which URLs were pages rather than the images and
  // scripts that hung off them.
  const std::vector<PageEntry>& pages() const { return pages_; }

  // The moment a visit to `url` should start at: the time of the first page
  // the list names at `url` whose capture the site answered with a success.
  // Failing that, the first page at `url`; failing that, empty, which a lookup
  // takes as the earliest capture.
  //
  // Not simply the first page at `url`, because a capture lists every page
  // the browser landed on, and some of those were the site turning a visitor
  // away for a moment -- a bot check that answers 401 and reloads the same
  // URL once it is satisfied. Live, that is a step on the way in, and the
  // visit is the page it let the browser into, at that page's time.
  std::string LandingMoment(const GURL& url) const;

  // pages(), with each page reached within a document given the document it
  // was reached within (PageEntry::document_url): as the list says, or for a
  // list made before it said, as the index shows. Such a page's own document
  // was fetched on its own, two seconds after the page was reached, where a
  // page loaded as a document was fetched as it was reached; so a page whose
  // document is that much later than it was reached within the last page of
  // its origin that was loaded as a document.
  std::vector<PageEntry> PagesWithDocuments() const;

  // Every entry in the index, sorted as the index is.
  const std::vector<CdxjEntry>& index() const { return index_; }

 private:
  WaczCollection();

  // Of the captures of `key`'s path by the same method -- a POST or PUT's --
  // the one whose body, and address, agree most with `request`'s, field by
  // field (see BodyFields()), a field counting the more the fewer captures
  // share it; the nearest `moment` of those that agree as well. Null where
  // the request has no body, or no capture says what its body was; and,
  // `only_if_cut`, where the request's body was not cut short in its key.
  //
  // What a page sends differs in more than what it asks for -- the window's
  // size, the time -- so a request answered by its body is seldom answered
  // by its key alone. YouTube asks for its video by POSTing where its player
  // is and what it has buffered; field by field, each request finds the one
  // the capture made in the same place, and the player goes on.
  //
  // A request of a stream (see NextInStream()) is answered in the stream's
  // order; `stream_ended` is set when the stream has had all the capture had,
  // and nothing more is to answer it.
  const CdxjEntry* FindByBody(const ReplayRequest& request,
                              std::string_view key,
                              std::string_view moment,
                              bool only_if_cut,
                              bool& stream_ended);

  // The fields of `capture`'s body and address, read once.
  const std::vector<std::string>& CapturedFields(const CdxjEntry& capture);

  // The segments `capture`'s response holds, where it is a response of
  // YouTube's stream (see ReadSabrSegments()); nullopt where it is not. Read
  // once.
  const std::optional<std::vector<SabrSegment>>& SabrSegmentsOf(
      const CdxjEntry& capture);

  // Of `candidates`, those of the stream `request` is part of -- the same
  // address but for a count, one request after another -- the next of them
  // in the order the capture made them; null when it has had them all.
  // Sets `is_stream` when there is such a stream.
  //
  // A stream's requests ask for what follows what came before, and each says
  // what the player has, in more fields than can be matched one by one: the
  // player is never quite where it was. But what follows the response the
  // capture had is the response the capture had next, and a player given the
  // same responses asks in the same order. YouTube streams its video so,
  // counting each request ("rn").
  //
  // Unless the stream says where its player is: YouTube's does, and is
  // answered by where (see ChooseSabrResponse()), since a player that skips
  // ahead or back asks for what no next response in the capture's order
  // holds. Null then where the player waits on what the capture never had.
  const CdxjEntry* NextInStream(const ReplayRequest& request,
                                std::string_view key,
                                const std::vector<const CdxjEntry*>& candidates,
                                bool& is_stream);

  // The response `entry` points at, read out of its archive. A revisit is
  // answered by the response it refers to (see ReadRevisit()).
  std::optional<ArchivedResponse> Read(const CdxjEntry& entry);

  // The record `entry` points at, out of its gzip member where the archive is
  // gzipped.
  std::optional<std::vector<uint8_t>> ReadRecordBytes(const CdxjEntry& entry);

  // The response a revisit record stands for: its own headers, with the
  // payload of the response it says was the same.
  //
  // A capture that meets a payload it already holds -- a crawler revisiting
  // an unchanged page, a browser fetching one file under two URLs -- writes a
  // revisit, the headers the site sent this time and a pointer to the record
  // holding the payload, rather than store it twice. Webrecorder's tools do
  // it whenever they see the same bytes again.
  std::optional<ArchivedResponse> ReadRevisit(const CdxjEntry& entry,
                                              const ParsedRecord& revisit);

  // The capture holding the payload of the revisit at `entry`: one of the
  // URL the revisit names, failing that its own URL, nearest the time it
  // names and with its payload digest; failing those, any response in the
  // archive with that digest. Null where the archive holds none.
  const CdxjEntry* FindRevisited(const CdxjEntry& entry,
                                 const ParsedRecord& revisit) const;

  std::optional<WaczReader> reader_;
  std::vector<CdxjEntry> index_;
  std::vector<PageEntry> pages_;

  // The archives by the name the index calls them, so an entry's `filename`
  // finds the container entry holding it.
  std::map<std::string, const WaczReader::Entry*, std::less<>> archives_;

  // CapturedFields(), by entry.
  std::map<const CdxjEntry*, std::vector<std::string>> captured_fields_;

  // SabrSegmentsOf(), by entry.
  std::map<const CdxjEntry*, std::optional<std::vector<SabrSegment>>>
      sabr_segments_;

  // Where each stream is (see NextInStream()): the count the last request
  // gave, and the next of its captures to answer with.
  struct StreamPosition {
    int64_t last_count = -1;
    size_t next = 0;
  };
  std::map<std::string, StreamPosition> streams_;
};

}  // namespace warc

#endif  // COMPONENTS_WARC_WACZ_COLLECTION_H_
