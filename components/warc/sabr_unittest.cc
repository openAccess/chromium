// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "components/warc/sabr.h"

#include <map>
#include <string>
#include <utility>
#include <vector>

#include "base/containers/span.h"
#include "testing/gtest/include/gtest/gtest.h"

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

// A protobuf field: `number` with a varint, or with bytes (a message).
std::string Field(int number, uint64_t value) {
  return Varint(static_cast<uint64_t>(number) << 3) + Varint(value);
}
std::string Field(int number, const std::string& bytes) {
  return Varint((static_cast<uint64_t>(number) << 3) | 2) +
         Varint(bytes.size()) + bytes;
}

// A number as UMP writes one: as few bytes as hold it.
std::string UmpNumber(uint64_t value) {
  std::string out;
  if (value < (1u << 7)) {
    out.push_back(static_cast<char>(value));
  } else if (value < (1u << 14)) {
    out.push_back(static_cast<char>(0x80 | (value & 0x3f)));
    out.push_back(static_cast<char>(value >> 6));
  } else if (value < (1u << 21)) {
    out.push_back(static_cast<char>(0xc0 | (value & 0x1f)));
    out.push_back(static_cast<char>((value >> 5) & 0xff));
    out.push_back(static_cast<char>(value >> 13));
  } else if (value < (1u << 28)) {
    out.push_back(static_cast<char>(0xe0 | (value & 0x0f)));
    out.push_back(static_cast<char>((value >> 4) & 0xff));
    out.push_back(static_cast<char>((value >> 12) & 0xff));
    out.push_back(static_cast<char>(value >> 20));
  } else {
    out.push_back(static_cast<char>(0xf0));
    for (int i = 0; i < 4; ++i) {
      out.push_back(static_cast<char>((value >> (8 * i)) & 0xff));
    }
  }
  return out;
}

std::string Part(uint64_t type, const std::string& payload) {
  return UmpNumber(type) + UmpNumber(payload.size()) + payload;
}

constexpr uint64_t kMediaHeader = 20;
constexpr uint64_t kMedia = 21;
constexpr uint64_t kMediaEnd = 22;
constexpr uint64_t kNextRequestPolicy = 35;

constexpr int64_t kAudio = 251;
constexpr int64_t kVideo = 397;

std::string MediaHeader(int header_id, const SabrSegment& segment) {
  return Field(1, header_id) + Field(2, std::string("abcdefghijk")) +
         Field(3, segment.itag) + Field(8, segment.init ? 1 : 0) +
         (segment.init ? "" : Field(9, segment.sequence)) +
         Field(11, segment.start_ms) + Field(12, segment.duration_ms) +
         Field(13, Field(1, segment.itag) + Field(2, 1796537872966423u));
}

// A response as YouTube's server writes one: a policy, then each segment's
// header, its bytes, and its end.
std::string Response(const std::vector<SabrSegment>& segments) {
  std::string out = Part(kNextRequestPolicy, Field(1, 120000) + Field(4, 2000));
  int header_id = 0;
  for (const SabrSegment& segment : segments) {
    const std::string id = Varint(header_id);
    out += Part(kMediaHeader, MediaHeader(header_id, segment)) +
           Part(kMedia, id + "segment bytes") + Part(kMediaEnd, id);
    ++header_id;
  }
  return out;
}

SabrSegment Init(int64_t itag) {
  return {.itag = itag, .init = true};
}
SabrSegment Segment(int64_t itag,
                    int64_t sequence,
                    int64_t start_ms,
                    int64_t duration_ms) {
  return {.itag = itag,
          .sequence = sequence,
          .start_ms = start_ms,
          .duration_ms = duration_ms};
}

std::string FormatId(int64_t itag) {
  return Field(1, itag) + Field(2, 1796537872966423u) + Field(3, std::string());
}

// A request as YouTube's player writes one.
std::string Request(int64_t time_ms,
                    const std::vector<int64_t>& formats,
                    const std::vector<SabrBufferedRange>& buffered) {
  std::string out = Field(1, Field(18, 657) + Field(23, 5034927) +
                                 Field(28, time_ms) + Field(40, 3));
  for (int64_t itag : formats) {
    out += Field(2, FormatId(itag));
  }
  for (const SabrBufferedRange& range : buffered) {
    out += Field(3, Field(1, FormatId(range.itag)) + Field(2, range.start_ms) +
                        Field(3, range.duration_ms) + Field(4, range.first) +
                        Field(5, range.last));
  }
  return out + Field(5, std::string("\x0a\x04config")) +
         Field(19, Field(1, std::string("context")));
}

constexpr uint64_t kFormatMetadata = 42;

// A format's metadata, as it comes with its first segments: where it ends.
std::string FormatMetadata(int64_t itag, int64_t end_ms, int64_t last) {
  return Part(kFormatMetadata, Field(1, std::string("abcdefghijk")) +
                                   Field(2, FormatId(itag)) + Field(3, end_ms) +
                                   Field(4, last) +
                                   Field(5, std::string("video/mp4")) +
                                   Field(9, end_ms) + Field(10, 1000));
}

void ExpectSegment(const SabrSegment& expected, const SabrSegment& actual) {
  EXPECT_EQ(expected.itag, actual.itag);
  EXPECT_EQ(expected.init, actual.init);
  EXPECT_EQ(expected.sequence, actual.sequence);
  EXPECT_EQ(expected.start_ms, actual.start_ms);
  EXPECT_EQ(expected.duration_ms, actual.duration_ms);
}

TEST(SabrTest, ReadsTheSegmentsAResponseHolds) {
  const std::vector<SabrSegment> segments = {
      Init(kAudio), Init(kVideo), Segment(kAudio, 1, 0, 10001),
      Segment(kVideo, 1, 0, 3104), Segment(kVideo, 2, 3103, 5773)};
  const std::string body = Response(segments);
  std::optional<SabrResponse> read = ReadSabrResponse(base::as_byte_span(body));
  ASSERT_TRUE(read.has_value());
  ASSERT_EQ(segments.size(), read->segments.size());
  for (size_t i = 0; i < segments.size(); ++i) {
    ExpectSegment(segments[i], read->segments[i]);
  }
}

// A header that names its format only by its FormatId.
TEST(SabrTest, ReadsAFormatNamedOnlyByItsFormatId) {
  const std::string body =
      Part(kMediaHeader, Field(9, 4) + Field(11, 30001) + Field(12, 10000) +
                             Field(13, FormatId(kAudio)));
  std::optional<SabrResponse> read = ReadSabrResponse(base::as_byte_span(body));
  ASSERT_TRUE(read.has_value());
  ASSERT_EQ(1u, read->segments.size());
  ExpectSegment(Segment(kAudio, 4, 30001, 10000), read->segments.front());
}

// Each format's metadata says where it ends; metadata that doesn't read is
// passed over.
TEST(SabrTest, ReadsWhereEachFormatEnds) {
  const std::string body =
      FormatMetadata(kAudio, 454141, 46) + FormatMetadata(kVideo, 454121, 85) +
      Part(kFormatMetadata, "\xff\xff") +
      Response({Init(kAudio), Segment(kAudio, 1, 0, 10001)});
  std::optional<SabrResponse> read = ReadSabrResponse(base::as_byte_span(body));
  ASSERT_TRUE(read.has_value());
  EXPECT_EQ((std::map<int64_t, int64_t>{{kAudio, 454141}, {kVideo, 454121}}),
            read->format_ends_ms);
  EXPECT_EQ(2u, read->segments.size());
}

// What a server says when the player has enough: when to ask again, and
// nothing else.
TEST(SabrTest, AResponseHoldingNoSegmentsHoldsNone) {
  const std::string body = Response({});
  std::optional<SabrResponse> read = ReadSabrResponse(base::as_byte_span(body));
  ASSERT_TRUE(read.has_value());
  EXPECT_TRUE(read->segments.empty());
}

// Types and sizes in every length UMP writes them in.
TEST(SabrTest, ReadsNumbersOfEveryLength) {
  const std::string header = MediaHeader(0, Segment(kVideo, 7, 60000, 5000));
  const std::string body = Part(5, std::string(100, 'a')) +
                           Part(300, std::string(200, 'b')) +
                           Part(20000, std::string(20000, 'c')) +
                           Part(3000000, std::string(2200000, 'd')) +
                           Part(300000000, "e") + Part(kMediaHeader, header);
  std::optional<SabrResponse> read = ReadSabrResponse(base::as_byte_span(body));
  ASSERT_TRUE(read.has_value());
  ASSERT_EQ(1u, read->segments.size());
  ExpectSegment(Segment(kVideo, 7, 60000, 5000), read->segments.front());
}

TEST(SabrTest, WhatIsNotAUmpStreamHoldsNothing) {
  for (const std::string& body :
       {std::string(), std::string("chunk 0"),
        // A part longer than what is left of the body.
        Part(kNextRequestPolicy, "policy").substr(0, 5),
        // A header that does not read.
        Part(kMediaHeader, "\xff\xff")}) {
    EXPECT_FALSE(ReadSabrResponse(base::as_byte_span(body)).has_value())
        << body;
  }
}

TEST(SabrTest, ReadsWhereThePlayerIsAndWhatItHolds) {
  const std::string body = Request(175806, {kAudio, kVideo},
                                   {{kAudio, 0, 300001, 1, 30},
                                    {kVideo, 0, 8875, 1, 2},
                                    {kVideo, 3103, 292492, 2, 55}});
  std::optional<SabrPlayer> player = ReadSabrPlayer(body);
  ASSERT_TRUE(player.has_value());
  EXPECT_EQ(175806, player->time_ms);
  EXPECT_EQ((std::vector<int64_t>{kAudio, kVideo}), player->formats);
  ASSERT_EQ(3u, player->buffered.size());
  EXPECT_EQ(kVideo, player->buffered[2].itag);
  EXPECT_EQ(3103, player->buffered[2].start_ms);
  EXPECT_EQ(292492, player->buffered[2].duration_ms);
  EXPECT_EQ(2, player->buffered[2].first);
  EXPECT_EQ(55, player->buffered[2].last);
}

// A player beginning plays no format yet and holds nothing; its time is
// zero, which a protobuf may leave out.
TEST(SabrTest, ReadsAPlayerBeginning) {
  std::optional<SabrPlayer> player =
      ReadSabrPlayer(Field(1, Field(18, 640)) + Field(5, std::string("x")));
  ASSERT_TRUE(player.has_value());
  EXPECT_EQ(0, player->time_ms);
  EXPECT_TRUE(player->formats.empty());
  EXPECT_TRUE(player->buffered.empty());
}

// A buffered range naming its format by number, not by FormatId.
TEST(SabrTest, ReadsAFormatGivenAsANumber) {
  std::optional<SabrPlayer> player = ReadSabrPlayer(
      Field(1, Field(28, 5000)) + Field(3, Field(1, kAudio) + Field(5, 2)));
  ASSERT_TRUE(player.has_value());
  ASSERT_EQ(1u, player->buffered.size());
  EXPECT_EQ(kAudio, player->buffered[0].itag);
  EXPECT_EQ(2, player->buffered[0].last);
}

TEST(SabrTest, WhatIsNotARequestDescribesNoPlayer) {
  const std::string request = Request(5000, {kAudio}, {});
  for (const std::string& body : {std::string(), std::string("hello"),
                                  // No player state.
                                  Field(5, std::string("config")),
                                  // Cut short.
                                  request.substr(0, request.size() - 3)}) {
    EXPECT_FALSE(ReadSabrPlayer(body).has_value()) << body;
  }
}

// A capture of 150 seconds of a video, read ahead as a player reads ahead:
// audio in 10-second segments, video in 5-second ones. The first response
// holds both formats' initialization segments and the first 10 seconds; each
// response after holds the next 10 seconds of each, and each is followed by
// one telling the player to ask again later. So the media for seconds
// [10k, 10k + 10) is in response 2k.
class SabrChoiceTest : public testing::Test {
 protected:
  void SetUp() override {
    responses_.push_back(
        Holds({Init(kAudio), Init(kVideo), Segment(kAudio, 1, 0, 10000),
               Segment(kVideo, 1, 0, 5000), Segment(kVideo, 2, 5000, 5000)}));
    responses_.push_back(SabrResponse());
    for (int k = 1; k < 15; ++k) {
      responses_.push_back(
          Holds({Segment(kAudio, k + 1, k * 10000, 10000),
                 Segment(kVideo, 2 * k + 1, k * 10000, 5000),
                 Segment(kVideo, 2 * k + 2, k * 10000 + 5000, 5000)}));
      responses_.push_back(SabrResponse());
    }
  }

  static SabrResponse Holds(std::vector<SabrSegment> segments) {
    SabrResponse response;
    response.segments = std::move(segments);
    return response;
  }

  // A player at `time_ms`, holding the audio and video of seconds
  // [`from_s`, `to_s`), both multiples of 10.
  static SabrPlayer Holding(int64_t time_ms, int from_s, int to_s) {
    SabrPlayer player;
    player.time_ms = time_ms;
    player.formats = {kAudio, kVideo};
    if (to_s > from_s) {
      player.buffered = {{kAudio, from_s * 1000, (to_s - from_s) * 1000,
                          from_s / 10 + 1, to_s / 10},
                         {kVideo, from_s * 1000, (to_s - from_s) * 1000,
                          from_s / 5 + 1, to_s / 5}};
    }
    return player;
  }

  std::optional<size_t> Choose(const SabrPlayer& player) const {
    return ChooseSabrResponse(player, responses_);
  }

  std::vector<SabrResponse> responses_;
};

TEST_F(SabrChoiceTest, APlayerBeginningIsGivenTheBeginning) {
  EXPECT_EQ(0u, Choose(SabrPlayer()));
}

TEST_F(SabrChoiceTest, APlayerPlayingOnIsGivenWhatComesNext) {
  EXPECT_EQ(2u, Choose(Holding(3000, 0, 10)));
  EXPECT_EQ(4u, Choose(Holding(12000, 0, 20)));
}

// Skipped to 1:43, holding the first 20 seconds: the capture's next
// response would hold seconds 20 to 30, which is no use to it.
TEST_F(SabrChoiceTest, APlayerSkippingAheadIsGivenWhereItSkippedTo) {
  EXPECT_EQ(20u, Choose(Holding(103000, 0, 20)));
  // Given that, it holds 1:40 to 1:50 as well, and goes on from there.
  SabrPlayer player = Holding(105000, 0, 20);
  player.buffered.push_back({kAudio, 100000, 10000, 11, 11});
  player.buffered.push_back({kVideo, 100000, 10000, 21, 22});
  EXPECT_EQ(22u, Choose(player));
}

TEST_F(SabrChoiceTest, APlayerSkippingBackIsGivenWhereItSkippedTo) {
  EXPECT_EQ(4u, Choose(Holding(21000, 70, 100)));
}

// Of the segments the player lacks next in each format, the earliest. Given
// the video of 1:40 to 1:50 but not the audio, it lacks the audio at 1:40
// (in response 20) before the video at 1:50 (in response 22).
TEST_F(SabrChoiceTest, TheFormatLackingTheEarliestIsServedFirst) {
  SabrPlayer player = Holding(103000, 0, 20);
  player.buffered.push_back({kVideo, 100000, 10000, 21, 22});
  EXPECT_EQ(20u, Choose(player));
}

// Holding two minutes ahead and more, it is told to ask again later -- by
// the last such response, said once the playback had settled.
TEST_F(SabrChoiceTest, APlayerHoldingEnoughIsToldToAskLater) {
  EXPECT_EQ(29u, Choose(Holding(10000, 0, 140)));
  // And so it is, holding all the capture has.
  EXPECT_EQ(29u, Choose(Holding(145000, 0, 150)));
}

// The capture holds 2:30 of a 10-minute video. A player that skips to 3:20
// waits on what no response holds.
TEST_F(SabrChoiceTest, APlayerWaitingOnWhatWasNeverCapturedIsGivenNothing) {
  responses_[0].format_ends_ms = {{kAudio, 600000}, {kVideo, 600000}};
  EXPECT_FALSE(Choose(Holding(200000, 0, 150)).has_value());
  EXPECT_FALSE(Choose(Holding(200000, 0, 20)).has_value());
}

// The video ends at 2:30, its formats apart: the video 20 ms before the
// audio. A player at the audio's end holds nothing of the video there, and
// no capture covers it; but the video has ended, and the player waits on
// nothing. It is told to ask later.
TEST_F(SabrChoiceTest, APlayerAtTheEndOfTheVideoIsDone) {
  responses_[28].segments[2].duration_ms = 4980;
  SabrPlayer player;
  player.time_ms = 150000;
  player.formats = {kAudio, kVideo};
  player.buffered = {{kAudio, 0, 150000, 1, 15}, {kVideo, 0, 149980, 1, 30}};
  // Not knowing where the video ends, it can't tell.
  EXPECT_FALSE(Choose(player).has_value());
  responses_[0].format_ends_ms = {{kAudio, 150000}, {kVideo, 149980}};
  EXPECT_EQ(29u, Choose(player));
}

// A player reports a run of video twice, the runs overlapping; it holds the
// two together.
TEST_F(SabrChoiceTest, RunsReportedOverlappingAreHeldTogether) {
  SabrPlayer player;
  player.time_ms = 3000;
  player.formats = {kAudio, kVideo};
  player.buffered = {{kAudio, 0, 20000, 1, 2},
                     {kVideo, 0, 10000, 1, 2},
                     {kVideo, 5000, 15000, 2, 4}};
  // Lacking audio 3 and video 5, both at 0:20.
  EXPECT_EQ(4u, Choose(player));
}

// A format the player does not play -- the capture's player switched to
// another for a while -- is no format to give it.
TEST_F(SabrChoiceTest, OnlyTheFormatsThePlayerPlaysCount) {
  responses_.push_back(Holds({Segment(398, 1, 100000, 5000)}));
  SabrPlayer player = Holding(103000, 0, 20);
  EXPECT_EQ(20u, Choose(player));
}

// YouTube's server sends a player on to another server after its first
// request, and the capture files the rest of the stream under that one's
// address: so the responses answering a player there start at 0:10, and none
// holds where it is. It holds the first 10 seconds, though, and goes on from
// the end of them.
TEST_F(SabrChoiceTest, APlayerWhoseStreamBeganElsewhereGoesOnFromWhatItHolds) {
  responses_.erase(responses_.begin(), responses_.begin() + 2);
  EXPECT_EQ(0u, Choose(Holding(3000, 0, 10)));
  EXPECT_EQ(2u, Choose(Holding(12000, 0, 20)));
}

// The capture's server switched the video to another format at 0:20, as
// YouTube's does when it judges the connection can take more, sending that
// format's initialization segment with its first segments there and never
// again.
TEST_F(SabrChoiceTest, AFormatThePlayerHasNotBegunComesWithItsBeginning) {
  constexpr int64_t kSharperVideo = 398;
  for (size_t i = 4; i < responses_.size(); i += 2) {
    for (SabrSegment& segment : responses_[i].segments) {
      if (segment.itag == kVideo) {
        segment.itag = kSharperVideo;
      }
    }
  }
  responses_[4].segments.insert(responses_[4].segments.begin(),
                                Init(kSharperVideo));
  // Skipped to 1:43 before the switch, it would be given the new format's
  // segments there, which it cannot play without the beginning; it is given
  // the switch.
  EXPECT_EQ(4u, Choose(Holding(103000, 0, 20)));
  // Having begun the format, it is given where it skipped to.
  SabrPlayer player = Holding(103000, 0, 20);
  player.formats.push_back(kSharperVideo);
  EXPECT_EQ(20u, Choose(player));
  // Playing on to the switch, it is given the switch as the capture's was.
  EXPECT_EQ(4u, Choose(Holding(15000, 0, 20)));
}

}  // namespace
}  // namespace warc
