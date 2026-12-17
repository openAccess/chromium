// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "components/warc/sabr_map.h"

#include <optional>
#include <string>
#include <vector>

#include "base/containers/span.h"
#include "base/json/json_reader.h"
#include "base/strings/strcat.h"
#include "base/strings/string_number_conversions.h"
#include "base/time/time.h"
#include "base/values.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "url/gurl.h"

namespace warc {
namespace {

std::string Varint(uint64_t value) {
  std::string out;
  do {
    uint8_t byte = value & 0x7f;
    value >>= 7;
    out.push_back(static_cast<char>(value ? byte | 0x80 : byte));
  } while (value);
  return out;
}

std::string Field(int number, uint64_t value) {
  return Varint(static_cast<uint64_t>(number) << 3) + Varint(value);
}
std::string Field(int number, const std::string& bytes) {
  return Varint((static_cast<uint64_t>(number) << 3) | 2) +
         Varint(bytes.size()) + bytes;
}

// Every size here is under 128, which UMP writes as one byte.
std::string Part(uint64_t type, const std::string& payload) {
  return std::string(1, static_cast<char>(type)) +
         std::string(1, static_cast<char>(payload.size())) + payload;
}

constexpr int64_t kVideo = 134;
constexpr int64_t kAudio = 251;

// A segment as a response carries it: its header, its bytes, its end.
std::string Segment(int header_id,
                    int64_t itag,
                    int64_t sequence,
                    int64_t start_ms = 0,
                    int64_t duration_ms = 0) {
  const bool init = sequence == 0;
  std::string header = Field(1, header_id) + Field(3, itag) +
                       Field(8, init ? 1 : 0) +
                       (init ? "" : Field(9, sequence)) + Field(11, start_ms) +
                       Field(12, duration_ms);
  return Part(20, header) + Part(21, Varint(header_id) + "bytes") +
         Part(22, Varint(header_id));
}

// Where a format ends, as its format metadata says.
std::string FormatEnd(int64_t itag, int64_t end_ms) {
  return Part(42, Field(2, Field(1, itag)) + Field(3, end_ms));
}

std::string PlayerResponse(const std::string& video_id,
                           const std::string& stream_id) {
  return base::StrCat(
      {R"({"responseContext":{"note":"a } in a string, and a \" too"},)",
       R"("videoDetails":{"videoId":")", video_id,
       R"(","lengthSeconds":"20"},)",
       R"("streamingData":{"serverAbrStreamingUrl":"https://rr1---sn-a.googlevideo.com/videoplayback?expire=1&id=)",
       stream_id, R"(&sabr=1",)", R"("adaptiveFormats":[)",
       R"({"itag":134,"mimeType":"video/mp4; codecs=\"avc1.4d401e\"","approxDurationMs":"19998"},)",
       R"({"itag":251,"mimeType":"audio/webm; codecs=\"opus\"","approxDurationMs":"20021"}]}})"});
}

std::string WatchPage(const std::string& player_response) {
  return base::StrCat(
      {"<html><script>if (window.ytInitialPlayerResponse) {}</script>",
       "<script nonce=\"x\">var ytInitialPlayerResponse = ", player_response,
       ";var meta = document.createElement('meta');</script></html>"});
}

GURL StreamUrl(const std::string& host,
               const std::string& stream_id,
               int request) {
  return GURL(base::StrCat(
      {"https://", host, ".googlevideo.com/videoplayback?expire=1&id=",
       stream_id, "&sabr=1&rn=", base::NumberToString(request)}));
}

base::Time At(int second) {
  return base::Time::FromSecondsSinceUnixEpoch(1797374000 + second);
}

base::DictValue ParsedMap(const SabrMapBuilder::Map& map) {
  std::optional<base::DictValue> parsed =
      base::JSONReader::ReadDict(map.json, base::JSON_PARSE_RFC);
  EXPECT_TRUE(parsed) << map.json;
  return parsed ? std::move(*parsed) : base::DictValue();
}

TEST(SabrMapTest, ReadsTheWatchPagesPlayerResponse) {
  const std::vector<YouTubePlayer> players =
      ReadYouTubePlayers(WatchPage(PlayerResponse("--55EC6w55o", "o-AB")));
  ASSERT_EQ(1u, players.size());
  EXPECT_EQ("--55EC6w55o", players[0].video_id);
  EXPECT_EQ("o-AB", players[0].stream_id);
  EXPECT_EQ(20021, players[0].duration_ms);
  ASSERT_EQ(2u, players[0].mime_types.size());
  EXPECT_EQ("video/mp4; codecs=\"avc1.4d401e\"", players[0].mime_types.at(134));
  EXPECT_EQ("audio/webm; codecs=\"opus\"", players[0].mime_types.at(251));
}

TEST(SabrMapTest, ReadsThePlayerApisAnswer) {
  const std::vector<YouTubePlayer> players =
      ReadYouTubePlayers(" \n" + PlayerResponse("57dutNUFflg", "o-CD"));
  ASSERT_EQ(1u, players.size());
  EXPECT_EQ("57dutNUFflg", players[0].video_id);
  EXPECT_EQ("o-CD", players[0].stream_id);
}

TEST(SabrMapTest, PassesOverPlayersNamingNoStream) {
  EXPECT_TRUE(ReadYouTubePlayers(
                  R"({"videoDetails":{"videoId":"abc"},"streamingData":{}})")
                  .empty());
  EXPECT_TRUE(ReadYouTubePlayers("<html>no player here</html>").empty());
  EXPECT_TRUE(
      ReadYouTubePlayers("var ytInitialPlayerResponse = {\"cut\": \"sho")
          .empty());
}

TEST(SabrMapTest, KnowsWhatAResponseMayBe) {
  using Source = SabrMapBuilder::Source;
  EXPECT_EQ(Source::kStream,
            SabrMapBuilder::SourceOf(StreamUrl("rr3---sn-x", "o-AB", 1)));
  EXPECT_EQ(Source::kNone,
            SabrMapBuilder::SourceOf(GURL(
                "https://rr3---sn-x.googlevideo.com/videoplayback?id=o-AB")));
  EXPECT_EQ(Source::kPlayer, SabrMapBuilder::SourceOf(
                                 GURL("https://www.youtube.com/watch?v=abc")));
  EXPECT_EQ(
      Source::kPlayer,
      SabrMapBuilder::SourceOf(GURL(
          "https://www.youtube.com/youtubei/v1/player?prettyPrint=false")));
  EXPECT_EQ(Source::kNone, SabrMapBuilder::SourceOf(
                               GURL("https://www.youtube.com/youtubei/v1/"
                                    "player/ad_break?prettyPrint=false")));
  EXPECT_EQ(Source::kNone,
            SabrMapBuilder::SourceOf(GURL("https://example.com/watch?v=abc")));
}

TEST(SabrMapTest, FilesAMapBesideTheThumbnails) {
  EXPECT_EQ("http://wayback-fakeurl.archive.org/yt/sabr/--55EC6w55o",
            SabrMapUri("--55EC6w55o"));
}

// A visit: the page names its stream, which begins on one server and moves to
// another; an ad plays from a stream of its own; and the server once answers
// with no segments.
TEST(SabrMapTest, MapsTheStreamsThePageNamed) {
  SabrMapBuilder builder;
  builder.AddPlayers(GURL("https://www.youtube.com/watch?v=--55EC6w55o"), At(0),
                     WatchPage(PlayerResponse("--55EC6w55o", "o-AB")),
                     "https://www.youtube.com");
  builder.AddPlayers(GURL("https://www.youtube.com/youtubei/v1/player"), At(1),
                     PlayerResponse("57dutNUFflg", "o-AD"),
                     "https://www.youtube.com");

  const std::string first = Segment(1, kAudio, 0) + Segment(2, kVideo, 0) +
                            Segment(3, kAudio, 1, 0, 10000) +
                            Segment(4, kVideo, 1, 0, 5000) +
                            FormatEnd(kAudio, 20021) + FormatEnd(kVideo, 19998);
  const std::string ad = Segment(1, 135, 0) + Segment(2, 135, 1, 0, 5000);
  const std::string later =
      Segment(1, kVideo, 2, 5000, 5000) + Segment(2, kAudio, 2, 10000, 10021);
  builder.AddStreamResponse(StreamUrl("rr3---sn-a", "o-AD", 1), At(1),
                            "<urn:uuid:ad>", "sha1:AD", base::as_byte_span(ad));
  builder.AddStreamResponse(StreamUrl("rr3---sn-a", "o-AB", 1), At(2),
                            "<urn:uuid:one>", "sha1:ONE",
                            base::as_byte_span(first));
  // Telling the player to ask again later.
  builder.AddStreamResponse(StreamUrl("rr2---sn-b", "o-AB", 2), At(3),
                            "<urn:uuid:wait>", "sha1:WAIT",
                            base::as_byte_span(Part(35, Field(1, 1000))));
  builder.AddStreamResponse(StreamUrl("rr2---sn-b", "o-AB", 3), At(4),
                            "<urn:uuid:three>", "sha1:THREE",
                            base::as_byte_span(later));

  const std::vector<SabrMapBuilder::Map> maps = builder.Build();
  // The ad's stream was recorded, so it is mapped, as its own video.
  ASSERT_EQ(2u, maps.size());
  EXPECT_EQ("--55EC6w55o", maps[0].video_id);
  EXPECT_EQ("https://www.youtube.com", maps[0].browsing_context);
  EXPECT_EQ("57dutNUFflg", maps[1].video_id);

  const base::DictValue map = ParsedMap(maps[0]);
  EXPECT_EQ(1, map.FindInt("version"));
  EXPECT_EQ("--55EC6w55o", *map.FindString("video_id"));
  EXPECT_EQ("https://www.youtube.com/watch?v=--55EC6w55o",
            *map.FindStringByDottedPath("page.url"));
  EXPECT_EQ("20261215223320", *map.FindStringByDottedPath("page.timestamp"));
  EXPECT_EQ(20021, map.FindInt("duration_ms"));

  const base::ListValue* formats = map.FindList("formats");
  ASSERT_TRUE(formats);
  ASSERT_EQ(2u, formats->size());
  EXPECT_EQ(134, (*formats)[0].GetDict().FindInt("itag"));
  EXPECT_EQ("video/mp4; codecs=\"avc1.4d401e\"",
            *(*formats)[0].GetDict().FindString("mime"));
  EXPECT_EQ(19998, (*formats)[0].GetDict().FindInt("ends_ms"));
  EXPECT_EQ(251, (*formats)[1].GetDict().FindInt("itag"));

  // Neither the ad's response nor the empty one; the stream on both servers.
  const base::ListValue* responses = map.FindList("responses");
  ASSERT_TRUE(responses);
  ASSERT_EQ(2u, responses->size());
  const base::DictValue& one = (*responses)[0].GetDict();
  EXPECT_EQ(StreamUrl("rr3---sn-a", "o-AB", 1).spec(), *one.FindString("url"));
  EXPECT_EQ("20261215223322", *one.FindString("timestamp"));
  EXPECT_EQ("urn:uuid:one", *one.FindString("record"));
  EXPECT_EQ("sha1:ONE", *one.FindString("digest"));
  const base::ListValue* segments = one.FindList("segments");
  ASSERT_TRUE(segments);
  ASSERT_EQ(4u, segments->size());
  EXPECT_EQ(base::Value(base::ListValue().Append(251).Append(0)),
            (*segments)[0]);
  EXPECT_EQ(base::Value(
                base::ListValue().Append(134).Append(1).Append(0).Append(5000)),
            (*segments)[3]);
  EXPECT_EQ(StreamUrl("rr2---sn-b", "o-AB", 3).spec(),
            *(*responses)[1].GetDict().FindString("url"));

  const base::DictValue* covered = map.FindDict("covered");
  ASSERT_TRUE(covered);
  EXPECT_EQ(base::Value(base::ListValue().Append(
                base::ListValue().Append(0).Append(10000))),
            *covered->Find("134"));
  EXPECT_EQ(base::Value(base::ListValue().Append(
                base::ListValue().Append(0).Append(20021))),
            *covered->Find("251"));
}

TEST(SabrMapTest, SaysWhereAPartialCaptureBreaksOff) {
  SabrMapBuilder builder;
  builder.AddPlayers(GURL("https://www.youtube.com/watch?v=--55EC6w55o"), At(0),
                     WatchPage(PlayerResponse("--55EC6w55o", "o-AB")),
                     "https://www.youtube.com");
  // Segment 3 never came; and the audio's initialization segment never did.
  const std::string body =
      Segment(1, kVideo, 0) + Segment(2, kVideo, 1, 0, 5000) +
      Segment(3, kVideo, 2, 5000, 5000) + Segment(4, kVideo, 4, 15000, 5000) +
      Segment(5, kAudio, 1, 0, 10000);
  builder.AddStreamResponse(StreamUrl("rr3---sn-a", "o-AB", 1), At(1),
                            "<urn:uuid:one>", "sha1:ONE",
                            base::as_byte_span(body));

  const std::vector<SabrMapBuilder::Map> maps = builder.Build();
  ASSERT_EQ(1u, maps.size());
  const base::DictValue map = ParsedMap(maps[0]);
  // Nothing says where the formats end, so the player response does.
  EXPECT_EQ(20021, map.FindInt("duration_ms"));
  const base::DictValue* covered = map.FindDict("covered");
  ASSERT_TRUE(covered);
  EXPECT_EQ(
      base::Value(base::ListValue()
                      .Append(base::ListValue().Append(0).Append(10000))
                      .Append(base::ListValue().Append(15000).Append(20000))),
      *covered->Find("134"));
  EXPECT_FALSE(covered->Find("251"));
}

TEST(SabrMapTest, MakesNoMapWithoutTheStream) {
  SabrMapBuilder builder;
  builder.AddPlayers(GURL("https://www.youtube.com/watch?v=--55EC6w55o"), At(0),
                     WatchPage(PlayerResponse("--55EC6w55o", "o-AB")),
                     "https://www.youtube.com");
  // A stream no page named: not this video's, and nobody else's either.
  builder.AddStreamResponse(
      StreamUrl("rr3---sn-a", "o-ZZ", 1), At(1), "<urn:uuid:one>", "sha1:ONE",
      base::as_byte_span(Segment(1, kVideo, 0) + Segment(2, kVideo, 1, 0, 5)));
  EXPECT_TRUE(builder.Build().empty());
}

// A page reloaded names a new stream; the map takes both.
TEST(SabrMapTest, TakesEveryStreamOfAVisit) {
  SabrMapBuilder builder;
  builder.AddPlayers(GURL("https://www.youtube.com/watch?v=--55EC6w55o"), At(0),
                     WatchPage(PlayerResponse("--55EC6w55o", "o-AB")),
                     "https://www.youtube.com");
  builder.AddPlayers(GURL("https://www.youtube.com/watch?v=--55EC6w55o"),
                     At(30), WatchPage(PlayerResponse("--55EC6w55o", "o-EF")),
                     "https://www.youtube.com");
  builder.AddStreamResponse(
      StreamUrl("rr3---sn-a", "o-EF", 1), At(31), "<urn:uuid:two>", "sha1:TWO",
      base::as_byte_span(Segment(1, kVideo, 0) + Segment(2, kVideo, 1, 0, 5)));
  builder.AddStreamResponse(
      StreamUrl("rr3---sn-a", "o-AB", 1), At(1), "<urn:uuid:one>", "sha1:ONE",
      base::as_byte_span(Segment(1, kVideo, 0) + Segment(2, kVideo, 1, 0, 5)));

  const std::vector<SabrMapBuilder::Map> maps = builder.Build();
  ASSERT_EQ(1u, maps.size());
  const base::DictValue map = ParsedMap(maps[0]);
  // The first page's time; the responses by when they were made.
  EXPECT_EQ("20261215223320", *map.FindStringByDottedPath("page.timestamp"));
  const base::ListValue* responses = map.FindList("responses");
  ASSERT_TRUE(responses);
  ASSERT_EQ(2u, responses->size());
  EXPECT_EQ("urn:uuid:one", *(*responses)[0].GetDict().FindString("record"));
  EXPECT_EQ("urn:uuid:two", *(*responses)[1].GetDict().FindString("record"));
}

}  // namespace
}  // namespace warc
