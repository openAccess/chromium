// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "components/warc/sabr.h"

#include <algorithm>
#include <limits>
#include <map>
#include <utility>

#include "base/containers/span.h"
#include "base/memory/raw_ptr_exclusion.h"

namespace warc {

namespace {

// The UMP part holding a segment's header. Its segment's bytes follow in
// parts of their own, which replay hands over as captured and need not read.
constexpr uint64_t kMediaHeaderPart = 20;
// The UMP part describing a format, with its first segments: among the rest,
// where it ends.
constexpr uint64_t kFormatMetadataPart = 42;

// A protobuf message's fields, one at a time. Only what the wire format
// itself says: a field's number, and its value as a number or as bytes.
class ProtoFields {
 public:
  explicit ProtoFields(base::span<const uint8_t> bytes) : bytes_(bytes) {}

  // Reads the next field. False at the end of the message, and where it does
  // not read as one -- which ok() then says.
  bool Next() {
    if (at_ == bytes_.size()) {
      return false;
    }
    const std::optional<uint64_t> key = Varint();
    if (!key || (*key >> 3) == 0 ||
        (*key >> 3) > static_cast<uint64_t>(std::numeric_limits<int>::max())) {
      return Fail();
    }
    number_ = static_cast<int>(*key >> 3);
    value_ = 0;
    bytes_value_ = {};
    switch (*key & 7) {
      case 0: {
        const std::optional<uint64_t> value = Varint();
        if (!value) {
          return Fail();
        }
        value_ = *value;
        kind_ = Kind::kNumber;
        return true;
      }
      case 1:
        return Skip(8);
      case 2: {
        const std::optional<uint64_t> size = Varint();
        if (!size || *size > bytes_.size() - at_) {
          return Fail();
        }
        bytes_value_ = bytes_.subspan(at_, static_cast<size_t>(*size));
        at_ += static_cast<size_t>(*size);
        kind_ = Kind::kBytes;
        return true;
      }
      case 5:
        return Skip(4);
      default:
        // Groups, long gone from the format, and what never was in it.
        return Fail();
    }
  }

  bool ok() const { return ok_; }
  int number() const { return number_; }
  bool is_number() const { return kind_ == Kind::kNumber; }
  bool is_bytes() const { return kind_ == Kind::kBytes; }
  int64_t number_value() const { return static_cast<int64_t>(value_); }
  base::span<const uint8_t> bytes_value() const { return bytes_value_; }

 private:
  std::optional<uint64_t> Varint() {
    uint64_t value = 0;
    for (int shift = 0; shift < 64 && at_ < bytes_.size(); shift += 7) {
      const uint8_t byte = bytes_[at_++];
      value |= static_cast<uint64_t>(byte & 0x7f) << shift;
      if (!(byte & 0x80)) {
        return value;
      }
    }
    return std::nullopt;
  }

  bool Skip(size_t size) {
    if (size > bytes_.size() - at_) {
      return Fail();
    }
    at_ += size;
    // A fixed-size number, which nothing here reads.
    kind_ = Kind::kFixed;
    return true;
  }

  bool Fail() {
    ok_ = false;
    return false;
  }

  enum class Kind { kNumber, kBytes, kFixed };

  // A reader lives on the stack, no longer than the bytes it reads.
  RAW_PTR_EXCLUSION base::span<const uint8_t> bytes_;
  size_t at_ = 0;
  bool ok_ = true;
  int number_ = 0;
  Kind kind_ = Kind::kFixed;
  uint64_t value_ = 0;
  RAW_PTR_EXCLUSION base::span<const uint8_t> bytes_value_;
};

// The format a FormatId message names. Read as a number too, where a
// message gives the format in place of one.
std::optional<int64_t> FormatOf(const ProtoFields& field) {
  if (field.is_number()) {
    return field.number_value();
  }
  ProtoFields format(field.bytes_value());
  while (format.Next()) {
    if (format.number() == 1 && format.is_number()) {
      return format.number_value();
    }
  }
  return std::nullopt;
}

// A number in UMP's own encoding: the first byte's leading ones say how many
// bytes follow, and the rest of it holds the lowest bits.
std::optional<uint64_t> UmpNumber(base::span<const uint8_t> bytes, size_t& at) {
  if (at >= bytes.size()) {
    return std::nullopt;
  }
  const uint8_t first = bytes[at];
  const size_t size = first < 0x80   ? 1
                      : first < 0xc0 ? 2
                      : first < 0xe0 ? 3
                      : first < 0xf0 ? 4
                                     : 5;
  if (size > bytes.size() - at) {
    return std::nullopt;
  }
  const auto byte = [&](size_t i) -> uint64_t { return bytes[at + i]; };
  uint64_t value = 0;
  switch (size) {
    case 1:
      value = first;
      break;
    case 2:
      value = (first & 0x3f) + 64 * byte(1);
      break;
    case 3:
      value = (first & 0x1f) + 32 * (byte(1) + 256 * byte(2));
      break;
    case 4:
      value = (first & 0x0f) + 16 * (byte(1) + 256 * (byte(2) + 256 * byte(3)));
      break;
    default:
      value = byte(1) + 256 * (byte(2) + 256 * (byte(3) + 256 * byte(4)));
      break;
  }
  at += size;
  return value;
}

// The segment a media header describes; nullopt where it names no format.
std::optional<SabrSegment> ReadMediaHeader(base::span<const uint8_t> part) {
  SabrSegment segment;
  bool has_format = false;
  ProtoFields fields(part);
  while (fields.Next()) {
    switch (fields.number()) {
      case 3:
        if (fields.is_number()) {
          segment.itag = fields.number_value();
          has_format = true;
        }
        break;
      case 8:
        segment.init = fields.is_number() && fields.number_value() != 0;
        break;
      case 9:
        if (fields.is_number()) {
          segment.sequence = fields.number_value();
        }
        break;
      case 11:
        if (fields.is_number()) {
          segment.start_ms = fields.number_value();
        }
        break;
      case 12:
        if (fields.is_number()) {
          segment.duration_ms = fields.number_value();
        }
        break;
      case 13:
        // The format again, as a FormatId, where the number is left out.
        if (!has_format && fields.is_bytes()) {
          if (std::optional<int64_t> itag = FormatOf(fields)) {
            segment.itag = *itag;
            has_format = true;
          }
        }
        break;
    }
  }
  if (!fields.ok() || !has_format) {
    return std::nullopt;
  }
  return segment;
}

// Where the format a format metadata part describes ends, by its itag and
// the time; nullopt where it does not say.
std::optional<std::pair<int64_t, int64_t>> ReadFormatEnd(
    base::span<const uint8_t> part) {
  std::optional<int64_t> itag;
  std::optional<int64_t> end_ms;
  ProtoFields fields(part);
  while (fields.Next()) {
    if (fields.number() == 2 && fields.is_bytes()) {
      itag = FormatOf(fields);
    } else if (fields.number() == 3 && fields.is_number()) {
      end_ms = fields.number_value();
    }
  }
  if (!fields.ok() || !itag || !end_ms) {
    return std::nullopt;
  }
  return std::make_pair(*itag, *end_ms);
}

// A segment the capture holds, and the first response holding it.
struct Held {
  int64_t start_ms = 0;
  int64_t duration_ms = 0;
  size_t response = 0;
};

}  // namespace

SabrResponse::SabrResponse() = default;
SabrResponse::SabrResponse(const SabrResponse&) = default;
SabrResponse& SabrResponse::operator=(const SabrResponse&) = default;
SabrResponse::SabrResponse(SabrResponse&&) = default;
SabrResponse& SabrResponse::operator=(SabrResponse&&) = default;
SabrResponse::~SabrResponse() = default;

SabrPlayer::SabrPlayer() = default;
SabrPlayer::SabrPlayer(const SabrPlayer&) = default;
SabrPlayer& SabrPlayer::operator=(const SabrPlayer&) = default;
SabrPlayer::SabrPlayer(SabrPlayer&&) = default;
SabrPlayer& SabrPlayer::operator=(SabrPlayer&&) = default;
SabrPlayer::~SabrPlayer() = default;

std::optional<SabrResponse> ReadSabrResponse(base::span<const uint8_t> body) {
  if (body.empty()) {
    return std::nullopt;
  }
  SabrResponse response;
  size_t at = 0;
  while (at < body.size()) {
    const std::optional<uint64_t> type = UmpNumber(body, at);
    const std::optional<uint64_t> size =
        type ? UmpNumber(body, at) : std::nullopt;
    if (!size || *size > body.size() - at) {
      return std::nullopt;
    }
    const base::span<const uint8_t> part =
        body.subspan(at, static_cast<size_t>(*size));
    at += static_cast<size_t>(*size);
    if (*type == kMediaHeaderPart) {
      std::optional<SabrSegment> segment = ReadMediaHeader(part);
      if (!segment) {
        return std::nullopt;
      }
      response.segments.push_back(*segment);
    } else if (*type == kFormatMetadataPart) {
      // Read for where the format ends, and passed over where it does not
      // say: a response is no less a response for that.
      if (std::optional<std::pair<int64_t, int64_t>> end =
              ReadFormatEnd(part)) {
        response.format_ends_ms.insert(*end);
      }
    }
  }
  return response;
}

std::optional<SabrPlayer> ReadSabrPlayer(std::string_view body) {
  const base::span<const uint8_t> bytes = base::as_byte_span(body);
  SabrPlayer player;
  bool has_state = false;
  ProtoFields fields(bytes);
  while (fields.Next()) {
    if (fields.number() == 1 && fields.is_bytes()) {
      // The player's state, where it is among the rest.
      ProtoFields state(fields.bytes_value());
      while (state.Next()) {
        if (state.number() == 28 && state.is_number()) {
          player.time_ms = state.number_value();
        }
      }
      if (!state.ok()) {
        return std::nullopt;
      }
      has_state = true;
    } else if (fields.number() == 2 && fields.is_bytes()) {
      if (std::optional<int64_t> itag = FormatOf(fields)) {
        player.formats.push_back(*itag);
      }
    } else if (fields.number() == 3 && fields.is_bytes()) {
      SabrBufferedRange range;
      bool has_format = false;
      ProtoFields buffered(fields.bytes_value());
      while (buffered.Next()) {
        switch (buffered.number()) {
          case 1:
            if (std::optional<int64_t> itag = FormatOf(buffered)) {
              range.itag = *itag;
              has_format = true;
            }
            break;
          case 2:
            range.start_ms = buffered.is_number() ? buffered.number_value() : 0;
            break;
          case 3:
            range.duration_ms =
                buffered.is_number() ? buffered.number_value() : 0;
            break;
          case 4:
            range.first = buffered.is_number() ? buffered.number_value() : 0;
            break;
          case 5:
            range.last = buffered.is_number() ? buffered.number_value() : 0;
            break;
        }
      }
      if (!buffered.ok()) {
        return std::nullopt;
      }
      if (has_format && range.first <= range.last) {
        player.buffered.push_back(range);
      }
    }
  }
  if (!fields.ok() || !has_state) {
    return std::nullopt;
  }
  return player;
}

std::optional<size_t> ChooseSabrResponse(
    const SabrPlayer& player,
    const std::vector<SabrResponse>& responses) {
  // A player beginning is given what one begins with.
  if (player.formats.empty() && player.buffered.empty()) {
    for (size_t i = 0; i < responses.size(); ++i) {
      if (std::ranges::any_of(responses[i].segments, &SabrSegment::init)) {
        return i;
      }
    }
  }

  // Each segment the capture holds, by format and number; and where each
  // format ends, where the capture says.
  std::map<int64_t, std::map<int64_t, Held>> captured;
  std::map<int64_t, int64_t> ends;
  for (size_t i = 0; i < responses.size(); ++i) {
    ends.insert(responses[i].format_ends_ms.begin(),
                responses[i].format_ends_ms.end());
    for (const SabrSegment& segment : responses[i].segments) {
      if (!segment.init) {
        captured[segment.itag].try_emplace(
            segment.sequence, Held{segment.start_ms, segment.duration_ms, i});
      }
    }
  }
  // The formats the player plays, of those; all of them, where it plays
  // none the capture holds.
  std::vector<int64_t> formats;
  for (const auto& [itag, segments] : captured) {
    if (std::ranges::find(player.formats, itag) != player.formats.end()) {
      formats.push_back(itag);
    }
  }
  if (formats.empty()) {
    for (const auto& [itag, segments] : captured) {
      formats.push_back(itag);
    }
  }

  const int64_t now = player.time_ms;
  // The segment it lacks next, by when it starts and the response holding
  // it: the earliest of every format's, and of those it needs soon.
  std::optional<std::pair<int64_t, size_t>> next;
  std::optional<std::pair<int64_t, size_t>> soon;
  // Whether, in some format, it holds nothing where it is, and the capture
  // holds nothing there either.
  bool stranded = false;
  for (int64_t itag : formats) {
    const std::map<int64_t, Held>& segments = captured[itag];
    std::vector<SabrBufferedRange> holds;
    for (const SabrBufferedRange& range : player.buffered) {
      if (range.itag == itag) {
        holds.push_back(range);
      }
    }
    const auto here = std::ranges::find_if(segments, [&](const auto& entry) {
      return entry.second.start_ms <= now &&
             now < entry.second.start_ms + entry.second.duration_ms;
    });
    int64_t sequence = 0;
    if (here != segments.end()) {
      sequence = here->first;
    } else {
      // Nothing captured covers where it is. If it holds that part anyway,
      // it goes on from the end of what it holds: the capture may have filed
      // the stream's start under another server's address, where YouTube's
      // server sent the player after its first request. Otherwise, fine if
      // the format has ended there; if not, it is waiting on what was never
      // captured.
      const auto held = std::ranges::find_if(holds, [&](const auto& range) {
        return range.start_ms <= now &&
               now <= range.start_ms + range.duration_ms;
      });
      if (held == holds.end()) {
        const auto end = ends.find(itag);
        stranded |= !(end != ends.end() && now >= end->second);
        continue;
      }
      if (held->last == std::numeric_limits<int64_t>::max()) {
        continue;
      }
      sequence = held->last + 1;
    }
    // From the segment where it is, past what it holds. Each range holds
    // a run of segments, and runs may overlap: a player reports some twice.
    for (bool moved = true; moved;) {
      moved = false;
      for (const SabrBufferedRange& range : holds) {
        if (range.first <= sequence && sequence <= range.last &&
            range.last < std::numeric_limits<int64_t>::max()) {
          sequence = range.last + 1;
          moved = true;
        }
      }
    }
    const auto lacking = segments.find(sequence);
    if (lacking == segments.end()) {
      // It holds all the capture has, from where it is on.
      continue;
    }
    const std::pair<int64_t, size_t> candidate{lacking->second.start_ms,
                                               lacking->second.response};
    next = next ? std::min(*next, candidate) : candidate;
    if (candidate.first - now < kSabrReadAheadMs) {
      soon = soon ? std::min(*soon, candidate) : candidate;
    }
  }

  // A response holding a format the player has not begun, without that
  // format's initialization segment, is one it cannot play: the capture's
  // server switched its player to the format earlier, sending the
  // initialization segment once, there. So the player is given that first,
  // as the capture's was.
  const auto begun = [&](size_t chosen) {
    for (const SabrSegment& segment : responses[chosen].segments) {
      const auto is_its_init = [&](const SabrSegment& other) {
        return other.init && other.itag == segment.itag;
      };
      if (segment.init ||
          std::ranges::find(player.formats, segment.itag) !=
              player.formats.end() ||
          std::ranges::any_of(responses[chosen].segments, is_its_init)) {
        continue;
      }
      for (size_t i = 0; i < responses.size(); ++i) {
        if (std::ranges::any_of(responses[i].segments, is_its_init)) {
          return i;
        }
      }
    }
    return chosen;
  };

  if (soon) {
    return begun(soon->second);
  }
  if (stranded) {
    return std::nullopt;
  }
  for (size_t i = responses.size(); i-- > 0;) {
    if (responses[i].segments.empty()) {
      return i;
    }
  }
  // A capture with no such response: the next thing it lacks, early.
  if (next) {
    return begun(next->second);
  }
  return std::nullopt;
}

}  // namespace warc
