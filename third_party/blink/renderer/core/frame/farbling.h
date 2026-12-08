// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef THIRD_PARTY_BLINK_RENDERER_CORE_FRAME_FARBLING_H_
#define THIRD_PARTY_BLINK_RENDERER_CORE_FRAME_FARBLING_H_

#include <stdint.h>

#include <optional>

#include "base/containers/span.h"
#include "base/memory/scoped_refptr.h"
#include "third_party/blink/renderer/core/core_export.h"
#include "ui/gfx/geometry/size.h"

namespace blink {

class ExecutionContext;
class StaticBitmapImage;

// Varies what a page reads of the machine it runs on, as Brave does
// ("farbling"): the readings sites use to recognise a machine -- the number of
// processors, a canvas read back, the plugins -- come out differently from one
// site to the next and from one start of the browser to the next, while a site
// sees the same for the whole session, so that its pages agree with each
// other.
//
// The browser gives every page process a key, made new at each start
// (--farbling-key, passed on by content). Without one, nothing is varied. A
// site's seed is that key mixed with the site of the page's top-level
// document, or for a worker, its own site.

// The switch the key comes in.
CORE_EXPORT extern const char kFarblingKeySwitch[];

// The seed for `context`'s site; nullopt when nothing is to be varied.
CORE_EXPORT std::optional<uint64_t> FarblingSeed(
    const ExecutionContext* context);

// A value derived from `seed` for one use, named by `salt`: the same for the
// same seed and salt, unrelated to any other.
CORE_EXPORT uint64_t FarblingValue(uint64_t seed, uint64_t salt);

// The number of processors `context` is told of: as Brave tells it, a number
// from 2 to the true one. The true one where there are 2 or fewer, or where
// nothing is varied.
CORE_EXPORT unsigned FarbledHardwareConcurrency(const ExecutionContext* context,
                                                unsigned true_count);

// Faint noise in `pixels` (8-bit, four channels, alpha last, rows packed) that
// a page reads back from a canvas: in about one pixel in eight, the lowest
// bit of one color channel flipped -- never alpha, never in a pixel with no
// alpha, and never past alpha where colors are premultiplied by it. The same
// pixels flipped for a site all session; nothing changed where nothing is
// varied.
CORE_EXPORT void FarblePixels(const ExecutionContext* context,
                              base::span<uint8_t> pixels,
                              bool premultiplied);

// The screen's size `context` is told of, for a window `window` big: a common
// screen's that fits the window (the smallest), rather than the display's.
// Nullopt where nothing is varied.
CORE_EXPORT std::optional<gfx::Size> FarbledScreenSize(
    const ExecutionContext* context,
    const gfx::Size& window);

// Audio a page reads back, scaled by a factor within one part in 10,000 of 1,
// the same for a site all session: inaudible, but enough to change what a
// script sums from it. Nothing changed where nothing is varied.
CORE_EXPORT void FarbleSamples(const ExecutionContext* context,
                               base::span<float> samples);

// `image` with FarblePixels() applied, for a page reading a canvas back as an
// encoded image (toDataURL(), toBlob(), convertToBlob()). The image as it is
// where nothing is varied, or where its pixels aren't 8-bit.
CORE_EXPORT scoped_refptr<StaticBitmapImage> FarbledImage(
    const ExecutionContext* context,
    scoped_refptr<StaticBitmapImage> image);

}  // namespace blink

#endif  // THIRD_PARTY_BLINK_RENDERER_CORE_FRAME_FARBLING_H_
