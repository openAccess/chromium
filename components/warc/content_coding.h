// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef COMPONENTS_WARC_CONTENT_CODING_H_
#define COMPONENTS_WARC_CONTENT_CODING_H_

#include <stdint.h>

#include <optional>
#include <string>
#include <string_view>

#include "base/containers/span.h"

namespace warc {

// `body` decoded from `coding`, its response's Content-Encoding. A capture
// keeps a body as it travelled, so anything reading what it says -- replay,
// handing it to a page; a capture, reading a page for what it played --
// decodes it first.
//
// The codings are those a browser asks for, and so the ones a capture of a
// real site holds: gzip (and x-gzip), brotli ("br") and zstd, each decoded
// with the library the network service would have used. No coding, or
// "identity", is the body as it is. A body with none is none in any coding.
//
// Nullopt for any other coding, and for a body that stops short of the end of
// its stream: a truncated capture, not a whole body.
std::optional<std::string> DecodeContentCoding(std::string_view coding,
                                               base::span<const uint8_t> body);

}  // namespace warc

#endif  // COMPONENTS_WARC_CONTENT_CODING_H_
