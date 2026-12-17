// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef COMPONENTS_WARC_SABR_MAP_H_
#define COMPONENTS_WARC_SABR_MAP_H_

#include <stddef.h>
#include <stdint.h>

#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "base/containers/span.h"
#include "base/time/time.h"
#include "components/warc/sabr.h"
#include "url/gurl.h"

namespace warc {

// A segment map says, for one YouTube video a capture recorded, which of the
// capture's responses holds which of its segments. YouTube's player streams
// with POSTs to one address (see sabr.h), and something that finds a capture
// by its URL and time alone -- the Wayback Machine, which ignores a request's
// body -- can't answer them. With the map it needn't: it fetches the
// responses the map names, each by its own URL and time, and plays the
// segments in them. A capture writes one map per video as a `resource`
// record when it ends. docs/wayback-video.md has the design.
//
// A video's responses are those of the streams its player responses name. A
// player response -- in the video's watch page, or the player API's answer
// -- gives the stream its player will use as `serverAbrStreamingUrl`, whose
// `id` every request of that stream carries, on whichever server it moves
// to. An ad, or the next video loaded ahead, has a player response and a
// stream of its own, and so is left out of this video's map without anything
// having to tell what it is.

// What a player response says of its video.
struct YouTubePlayer {
  YouTubePlayer();
  YouTubePlayer(const YouTubePlayer&);
  YouTubePlayer& operator=(const YouTubePlayer&);
  YouTubePlayer(YouTubePlayer&&);
  YouTubePlayer& operator=(YouTubePlayer&&);
  ~YouTubePlayer();

  std::string video_id;
  // The `id` of its `serverAbrStreamingUrl`.
  std::string stream_id;
  // Each format's MIME type with its codecs, as YouTube gives it
  // (`video/mp4; codecs="avc1.4d401e"`), by itag.
  std::map<int64_t, std::string> mime_types;
  // How long the video is, as its formats say, or its length in seconds
  // where they don't; 0 where nothing says.
  int64_t duration_ms = 0;
};

// The player responses in `text`, a response's body, decoded: the player
// API's answer, which is one, or a watch page, which holds one as its
// `ytInitialPlayerResponse`. Those naming no stream -- a video that can't be
// played, or is played some other way -- are left out.
std::vector<YouTubePlayer> ReadYouTubePlayers(std::string_view text);

// Where the map of `video_id` is filed: in the Internet Archive's own
// namespace, which resolves nowhere on the live web, beside the thumbnails
// Wayback's video shim takes from yt/img/<id>. Not at yt/<id>, the video's
// own address there: Wayback chooses among a URL's captures by time alone, so
// a map newer than the video would be served in the video's place.
std::string SabrMapUri(std::string_view video_id);

// A map's Content-Type: not application/json, which the YouTube indexer
// files under the fake URL's prefix as a video's metadata.
inline constexpr char kSabrMapContentType[] = "application/x-sabr-map+json";

// Gathers, as a capture records, what its maps are made of, and makes them.
class SabrMapBuilder {
 public:
  // What a response at a URL may be to a map.
  enum class Source {
    kNone,
    // A watch page, or the player API's answer: what names a video's streams.
    kPlayer,
    // A stream's response, holding segments.
    kStream,
  };
  static Source SourceOf(const GURL& url);

  SabrMapBuilder();
  SabrMapBuilder(const SabrMapBuilder&) = delete;
  SabrMapBuilder& operator=(const SabrMapBuilder&) = delete;
  ~SabrMapBuilder();

  // A response that may hold player responses (Source::kPlayer): `url`'s,
  // made at `time` for `browsing_context`, with its body decoded.
  void AddPlayers(const GURL& url,
                  base::Time time,
                  std::string_view body,
                  const std::string& browsing_context);

  // A stream's response (Source::kStream), as its record holds it: the
  // record's id and payload digest, and the body. One holding no segments --
  // the server telling the player to ask again later -- is passed over.
  void AddStreamResponse(const GURL& url,
                         base::Time time,
                         std::string_view record_id,
                         std::string_view payload_digest,
                         base::span<const uint8_t> body);

  struct Map {
    Map();
    Map(const Map&);
    Map& operator=(const Map&);
    Map(Map&&);
    Map& operator=(Map&&);
    ~Map();

    std::string video_id;
    // That of the page whose player response first named the video's stream.
    std::string browsing_context;
    std::string json;
  };

  // A map for each video a stream of which was recorded: its responses that
  // hold segments, in the order they were made.
  std::vector<Map> Build() const;

  bool empty() const { return players_.empty() && responses_.empty(); }

 private:
  // Where a player response was found, for the map's `page`.
  struct Found {
    YouTubePlayer player;
    std::string url;
    base::Time time;
    std::string browsing_context;
  };

  struct Response {
    Response();
    Response(const Response&);
    Response& operator=(const Response&);
    Response(Response&&);
    Response& operator=(Response&&);
    ~Response();

    std::string stream_id;
    std::string url;
    base::Time time;
    std::string record_id;
    std::string payload_digest;
    SabrResponse held;
  };

  // In the order they were found.
  std::vector<Found> players_;
  std::vector<Response> responses_;
};

}  // namespace warc

#endif  // COMPONENTS_WARC_SABR_MAP_H_
