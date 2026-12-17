// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "components/warc/sabr_map.h"

#include <algorithm>
#include <optional>
#include <set>
#include <utility>

#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/numerics/safe_conversions.h"
#include "base/strings/strcat.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"
#include "base/values.h"
#include "components/warc/warc_record.h"

namespace warc {

namespace {

// The value of `name` in a URL's query, as it is written there; empty where
// the query has none. The values read here -- a stream's id, `sabr=1` -- are
// never escaped.
std::string_view QueryValue(std::string_view query, std::string_view name) {
  for (std::string_view pair : base::SplitStringPiece(
           query, "&", base::KEEP_WHITESPACE, base::SPLIT_WANT_NONEMPTY)) {
    const size_t equals = pair.find('=');
    if (pair.substr(0, equals) == name) {
      return equals == std::string_view::npos ? std::string_view()
                                              : pair.substr(equals + 1);
    }
  }
  return std::string_view();
}

// The JSON object beginning at `text[start]`, which is its `{`: up to the
// brace closing it, minding strings, in which a brace is only a character.
// Nullopt where it doesn't close.
std::optional<std::string_view> ObjectAt(std::string_view text, size_t start) {
  int depth = 0;
  bool in_string = false;
  bool escaped = false;
  for (size_t i = start; i < text.size(); ++i) {
    const char c = text[i];
    if (in_string) {
      if (escaped) {
        escaped = false;
      } else if (c == '\\') {
        escaped = true;
      } else if (c == '"') {
        in_string = false;
      }
      continue;
    }
    if (c == '"') {
      in_string = true;
    } else if (c == '{') {
      ++depth;
    } else if (c == '}' && --depth == 0) {
      return text.substr(start, i - start + 1);
    }
  }
  return std::nullopt;
}

// A number YouTube writes as a string ("approxDurationMs": "230964").
int64_t NumberText(const base::DictValue& dict, std::string_view name) {
  int64_t value = 0;
  const std::string* text = dict.FindString(name);
  return text && base::StringToInt64(*text, &value) ? value : 0;
}

// What a player response says of its video; nullopt where it names no stream.
std::optional<YouTubePlayer> ReadPlayer(const base::DictValue& response) {
  YouTubePlayer player;
  const std::string* video_id =
      response.FindStringByDottedPath("videoDetails.videoId");
  const std::string* stream_url =
      response.FindStringByDottedPath("streamingData.serverAbrStreamingUrl");
  if (!video_id || video_id->empty() || !stream_url) {
    return std::nullopt;
  }
  const GURL url(*stream_url);
  player.video_id = *video_id;
  player.stream_id = std::string(QueryValue(url.query(), "id"));
  if (player.stream_id.empty()) {
    return std::nullopt;
  }

  if (const base::ListValue* formats =
          response.FindListByDottedPath("streamingData.adaptiveFormats")) {
    for (const base::Value& value : *formats) {
      const base::DictValue* format = value.GetIfDict();
      if (!format) {
        continue;
      }
      const std::optional<int> itag = format->FindInt("itag");
      const std::string* mime_type = format->FindString("mimeType");
      if (itag && mime_type) {
        player.mime_types.emplace(*itag, *mime_type);
      }
      player.duration_ms =
          std::max(player.duration_ms, NumberText(*format, "approxDurationMs"));
    }
  }
  if (player.duration_ms == 0) {
    if (const base::DictValue* details = response.FindDict("videoDetails")) {
      player.duration_ms = NumberText(*details, "lengthSeconds") * 1000;
    }
  }
  return player;
}

std::string Quoted(std::string_view text) {
  return base::WriteJson(base::Value(text)).value_or("\"\"");
}

// The 14 digits an index keys a capture by, which is how Wayback is asked for
// one: the record's WARC-Date to the second.
std::string IndexTimestamp(base::Time time) {
  std::string digits;
  for (char c : FormatWarcDate(time)) {
    if (base::IsAsciiDigit(c) && digits.size() < 14) {
      digits.push_back(c);
    }
  }
  return digits;
}

}  // namespace

YouTubePlayer::YouTubePlayer() = default;
YouTubePlayer::YouTubePlayer(const YouTubePlayer&) = default;
YouTubePlayer& YouTubePlayer::operator=(const YouTubePlayer&) = default;
YouTubePlayer::YouTubePlayer(YouTubePlayer&&) = default;
YouTubePlayer& YouTubePlayer::operator=(YouTubePlayer&&) = default;
YouTubePlayer::~YouTubePlayer() = default;

SabrMapBuilder::Map::Map() = default;
SabrMapBuilder::Map::Map(const Map&) = default;
SabrMapBuilder::Map& SabrMapBuilder::Map::operator=(const Map&) = default;
SabrMapBuilder::Map::Map(Map&&) = default;
SabrMapBuilder::Map& SabrMapBuilder::Map::operator=(Map&&) = default;
SabrMapBuilder::Map::~Map() = default;

SabrMapBuilder::Response::Response() = default;
SabrMapBuilder::Response::Response(const Response&) = default;
SabrMapBuilder::Response& SabrMapBuilder::Response::operator=(const Response&) =
    default;
SabrMapBuilder::Response::Response(Response&&) = default;
SabrMapBuilder::Response& SabrMapBuilder::Response::operator=(Response&&) =
    default;
SabrMapBuilder::Response::~Response() = default;

std::vector<YouTubePlayer> ReadYouTubePlayers(std::string_view text) {
  std::vector<YouTubePlayer> players;
  const auto read = [&](std::string_view json) {
    std::optional<base::DictValue> response =
        base::JSONReader::ReadDict(json, base::JSON_PARSE_RFC);
    if (!response) {
      return;
    }
    if (std::optional<YouTubePlayer> player = ReadPlayer(*response)) {
      players.push_back(std::move(*player));
    }
  };

  // The player API's answer is the player response, whole.
  const std::string_view trimmed =
      base::TrimWhitespaceASCII(text, base::TRIM_LEADING);
  if (trimmed.starts_with('{')) {
    read(trimmed);
    return players;
  }

  // A watch page sets it in a script: `var ytInitialPlayerResponse = {...};`.
  // The name turns up elsewhere in the page too, read rather than set.
  constexpr std::string_view kName = "ytInitialPlayerResponse";
  for (size_t at = text.find(kName); at != std::string_view::npos;
       at = text.find(kName, at + kName.size())) {
    size_t i = at + kName.size();
    while (i < text.size() && text[i] == ' ') {
      ++i;
    }
    if (i == text.size() || text[i] != '=') {
      continue;
    }
    ++i;
    while (i < text.size() && text[i] == ' ') {
      ++i;
    }
    if (i == text.size() || text[i] != '{') {
      continue;
    }
    if (std::optional<std::string_view> json = ObjectAt(text, i)) {
      read(*json);
    }
  }
  return players;
}

std::string SabrMapUri(std::string_view video_id) {
  return base::StrCat(
      {"http://wayback-fakeurl.archive.org/yt/sabr/", video_id});
}

// static
SabrMapBuilder::Source SabrMapBuilder::SourceOf(const GURL& url) {
  if (!url.SchemeIsHTTPOrHTTPS()) {
    return Source::kNone;
  }
  const std::string_view path = url.path();
  if (url.DomainIs("googlevideo.com") && path == "/videoplayback" &&
      QueryValue(url.query(), "sabr") == "1") {
    return Source::kStream;
  }
  if (url.DomainIs("youtube.com") || url.DomainIs("youtube-nocookie.com")) {
    if (path == "/youtubei/v1/player" || path == "/watch" ||
        path.starts_with("/shorts/") || path.starts_with("/live/")) {
      return Source::kPlayer;
    }
  }
  return Source::kNone;
}

SabrMapBuilder::SabrMapBuilder() = default;
SabrMapBuilder::~SabrMapBuilder() = default;

void SabrMapBuilder::AddPlayers(const GURL& url,
                                base::Time time,
                                std::string_view body,
                                const std::string& browsing_context) {
  for (YouTubePlayer& player : ReadYouTubePlayers(body)) {
    players_.push_back({std::move(player), url.spec(), time, browsing_context});
  }
}

void SabrMapBuilder::AddStreamResponse(const GURL& url,
                                       base::Time time,
                                       std::string_view record_id,
                                       std::string_view payload_digest,
                                       base::span<const uint8_t> body) {
  const std::string_view stream_id = QueryValue(url.query(), "id");
  if (stream_id.empty()) {
    return;
  }
  std::optional<SabrResponse> held = ReadSabrResponse(body);
  if (!held || held->segments.empty()) {
    return;
  }
  Response response;
  response.stream_id = std::string(stream_id);
  response.url = url.spec();
  response.time = time;
  // Without the angle brackets WARC-Record-ID wraps it in.
  response.record_id =
      std::string(base::TrimString(record_id, "<>", base::TRIM_ALL));
  response.payload_digest = std::string(payload_digest);
  response.held = std::move(*held);
  responses_.push_back(std::move(response));
}

std::vector<SabrMapBuilder::Map> SabrMapBuilder::Build() const {
  // Each video's player responses, in the order they were found.
  std::vector<std::string> videos;
  std::map<std::string, std::vector<const Found*>> found_for;
  for (const Found& found : players_) {
    auto [it, inserted] = found_for.try_emplace(found.player.video_id);
    if (inserted) {
      videos.push_back(found.player.video_id);
    }
    it->second.push_back(&found);
  }

  std::vector<Map> maps;
  for (const std::string& video_id : videos) {
    const std::vector<const Found*>& found = found_for[video_id];
    std::set<std::string> streams;
    const Found* page = found.front();
    std::map<int64_t, std::string> mime_types;
    int64_t player_duration_ms = 0;
    for (const Found* f : found) {
      streams.insert(f->player.stream_id);
      if (f->time < page->time) {
        page = f;
      }
      mime_types.insert(f->player.mime_types.begin(),
                        f->player.mime_types.end());
      player_duration_ms = std::max(player_duration_ms, f->player.duration_ms);
    }

    std::vector<const Response*> held;
    for (const Response& response : responses_) {
      if (streams.contains(response.stream_id)) {
        held.push_back(&response);
      }
    }
    if (held.empty()) {
      continue;
    }
    // In the order they were made: they are recorded as each ends, and a
    // stream's requests overlap.
    std::ranges::stable_sort(held, {}, &Response::time);

    // Each format's segments, by number, from the first response holding
    // each, and whether its initialization segment was held.
    std::map<int64_t, std::map<int64_t, std::pair<int64_t, int64_t>>> segments;
    std::set<int64_t> initialized;
    std::map<int64_t, int64_t> ends_ms;
    for (const Response* response : held) {
      for (const SabrSegment& segment : response->held.segments) {
        if (segment.init) {
          initialized.insert(segment.itag);
          segments[segment.itag];
        } else {
          segments[segment.itag].try_emplace(segment.sequence, segment.start_ms,
                                             segment.duration_ms);
        }
      }
      for (const auto& [itag, end_ms] : response->held.format_ends_ms) {
        ends_ms[itag] = std::max(ends_ms[itag], end_ms);
      }
    }

    int64_t duration_ms = 0;
    for (const auto& [itag, end_ms] : ends_ms) {
      duration_ms = std::max(duration_ms, end_ms);
    }
    if (duration_ms == 0) {
      duration_ms = player_duration_ms;
    }

    std::string json =
        base::StrCat({"{\"version\":1,\n\"video_id\":", Quoted(video_id),
                      ",\n\"page\":{\"url\":", Quoted(page->url),
                      ",\"timestamp\":", Quoted(IndexTimestamp(page->time)),
                      "},\n\"duration_ms\":", base::NumberToString(duration_ms),
                      ",\n\"formats\":["});
    bool first = true;
    for (const auto& [itag, unused] : segments) {
      base::StrAppend(
          &json, {first ? "" : ",", "{\"itag\":", base::NumberToString(itag)});
      first = false;
      if (auto mime = mime_types.find(itag); mime != mime_types.end()) {
        base::StrAppend(&json, {",\"mime\":", Quoted(mime->second)});
      }
      if (auto end = ends_ms.find(itag); end != ends_ms.end()) {
        base::StrAppend(&json,
                        {",\"ends_ms\":", base::NumberToString(end->second)});
      }
      json += "}";
    }

    json += "],\n\"responses\":[";
    first = true;
    for (const Response* response : held) {
      base::StrAppend(
          &json, {first ? "\n" : ",\n", "{\"url\":", Quoted(response->url),
                  ",\"timestamp\":", Quoted(IndexTimestamp(response->time)),
                  ",\"record\":", Quoted(response->record_id), ",\"digest\":",
                  Quoted(response->payload_digest), ",\"segments\":["});
      first = false;
      bool first_segment = true;
      for (const SabrSegment& segment : response->held.segments) {
        base::StrAppend(&json, {first_segment ? "[" : ",[",
                                base::NumberToString(segment.itag)});
        first_segment = false;
        if (segment.init) {
          json += ",0]";
        } else {
          base::StrAppend(&json,
                          {",", base::NumberToString(segment.sequence), ",",
                           base::NumberToString(segment.start_ms), ",",
                           base::NumberToString(segment.duration_ms), "]"});
        }
      }
      json += "]}";
    }

    // The spans of each format that play: from its initialization segment,
    // through segments numbered one after another.
    json += "],\n\"covered\":{";
    first = true;
    for (const auto& [itag, numbered] : segments) {
      if (!initialized.contains(itag) || numbered.empty()) {
        continue;
      }
      base::StrAppend(
          &json, {first ? "\"" : ",\"", base::NumberToString(itag), "\":["});
      first = false;
      std::vector<std::pair<int64_t, int64_t>> spans;
      int64_t previous = 0;
      for (const auto& [number, timing] : numbered) {
        const auto& [start_ms, span_ms] = timing;
        if (spans.empty() || number != previous + 1) {
          spans.emplace_back(start_ms, start_ms + span_ms);
        } else {
          spans.back().second = start_ms + span_ms;
        }
        previous = number;
      }
      bool first_span = true;
      for (const auto& [start_ms, end_ms] : spans) {
        base::StrAppend(
            &json, {first_span ? "[" : ",[", base::NumberToString(start_ms),
                    ",", base::NumberToString(end_ms), "]"});
        first_span = false;
      }
      json += "]";
    }
    json += "}}\n";

    Map map;
    map.video_id = video_id;
    map.browsing_context = page->browsing_context;
    map.json = std::move(json);
    maps.push_back(std::move(map));
  }
  return maps;
}

}  // namespace warc
