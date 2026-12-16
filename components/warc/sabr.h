// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef COMPONENTS_WARC_SABR_H_
#define COMPONENTS_WARC_SABR_H_

#include <stddef.h>
#include <stdint.h>

#include <map>
#include <optional>
#include <string_view>
#include <vector>

#include "base/containers/span.h"

namespace warc {

// YouTube's player gets its video by POSTing to one address again and again
// (its server-driven adaptive streaming, "SABR"). Each request says, as a
// protobuf, where the player is in the video and which segments of each
// format it holds. Each response is a UMP stream: parts, each a type and a
// size, among them the segments the server chose to send, each after a
// header naming its format, its number and the time it covers.
//
// A capture holds the responses its player was given, for the parts of the
// video it played and the two minutes or so it read ahead of them. Replayed,
// a request is answered with the captured response holding what the player
// needs where it now is (ChooseSabrResponse()) -- not with the next one the
// capture had -- so that a player skipping ahead or back is given that part
// of the video, as the server would have given it.
//
// Nothing here knows more of either format than that. What is not understood
// is passed over; what does not read at all is no SABR stream.

// A segment of one format, as a response's media header describes it.
struct SabrSegment {
  // The format, by YouTube's number for it ("itag").
  int64_t itag = 0;
  // The segment's number in its format, counting from 1. An initialization
  // segment -- what a format needs before any other of its segments can be
  // played -- has none.
  int64_t sequence = 0;
  bool init = false;
  int64_t start_ms = 0;
  int64_t duration_ms = 0;
};

// What one response of a stream holds.
struct SabrResponse {
  SabrResponse();
  SabrResponse(const SabrResponse&);
  SabrResponse& operator=(const SabrResponse&);
  SabrResponse(SabrResponse&&);
  SabrResponse& operator=(SabrResponse&&);
  ~SabrResponse();

  // Its segments, in the order it holds them: none in a response telling the
  // player to ask again later.
  std::vector<SabrSegment> segments;
  // Where each format ends, by itag, where the response says: a format's
  // metadata comes with its first segments.
  std::map<int64_t, int64_t> format_ends_ms;
};

// What `body` -- a response -- holds, or nullopt where it is not a UMP
// stream.
std::optional<SabrResponse> ReadSabrResponse(base::span<const uint8_t> body);

// Segments `first` to `last` of one format, held by a player, covering
// `start_ms` for `duration_ms`.
struct SabrBufferedRange {
  int64_t itag = 0;
  int64_t start_ms = 0;
  int64_t duration_ms = 0;
  int64_t first = 0;
  int64_t last = 0;
};

// What a request says of the player that sent it.
struct SabrPlayer {
  SabrPlayer();
  SabrPlayer(const SabrPlayer&);
  SabrPlayer& operator=(const SabrPlayer&);
  SabrPlayer(SabrPlayer&&);
  SabrPlayer& operator=(SabrPlayer&&);
  ~SabrPlayer();

  // Where it is in the video.
  int64_t time_ms = 0;
  // The formats it plays: none until it has been given its first segments.
  std::vector<int64_t> formats;
  // What it holds of them.
  std::vector<SabrBufferedRange> buffered;
};

// The player `body` -- a request's -- describes, or nullopt where it is not
// such a request.
std::optional<SabrPlayer> ReadSabrPlayer(std::string_view body);

// How far ahead of where it is a player is given more: the read-ahead the
// server asks players for, once a playback has settled.
inline constexpr int64_t kSabrReadAheadMs = 120'000;

// Of `responses` -- what each captured response of a stream holds, in the
// order the capture made them -- the one to answer `player` with:
// - a player beginning (holding nothing, playing no format yet), the first
//   holding initialization segments, as a playback begins;
// - otherwise, of the segments it lacks next where it is in each format it
//   plays, the earliest, while less than kSabrReadAheadMs ahead of it. Where
//   no response holds the part it is in, it lacks what comes after what it
//   holds there: a stream's start can be filed under another server's
//   address, where YouTube's server sent the player after its first
//   request. And where that response holds a format the player has not
//   begun, without the format's initialization segment, it is given the
//   response holding that instead: where the capture's server switched it;
// - a player holding enough, the last response holding no segments: what
//   the server answered once a playback had settled and the player had all it
//   wanted for now, which tells it to ask again later.
//
// Nullopt where the player waits on part of the video the capture never had:
// nothing in the archive can give it that, and it is better told so than
// given a response holding something else, which it would ask for again.
// A player at or past where a format ends waits on nothing more of it: the
// formats of a video end apart, a few milliseconds from one another, and a
// player at the end of the last holds nothing of the others there.
std::optional<size_t> ChooseSabrResponse(
    const SabrPlayer& player,
    const std::vector<SabrResponse>& responses);

}  // namespace warc

#endif  // COMPONENTS_WARC_SABR_H_
