// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "third_party/blink/renderer/core/frame/farbling.h"

#include <array>
#include <string>
#include <string_view>

#include "base/command_line.h"
#include "base/compiler_specific.h"
#include "third_party/blink/renderer/core/execution_context/execution_context.h"
#include "third_party/blink/renderer/core/frame/local_dom_window.h"
#include "third_party/blink/renderer/platform/graphics/static_bitmap_image.h"
#include "third_party/blink/renderer/platform/graphics/unaccelerated_static_bitmap_image.h"
#include "third_party/blink/renderer/platform/network/blink_schemeful_site.h"
#include "third_party/blink/renderer/platform/storage/blink_storage_key.h"
#include "third_party/blink/renderer/platform/weborigin/security_origin.h"
#include "third_party/skia/include/core/SkBitmap.h"
#include "third_party/skia/include/core/SkImage.h"

namespace blink {

const char kFarblingKeySwitch[] = "farbling-key";

namespace {

// splitmix64's finalizer: every bit of the result depends on every bit of x.
uint64_t Mix(uint64_t x) {
  x += 0x9e3779b97f4a7c15ull;
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
  return x ^ (x >> 31);
}

// FNV-1a over `bytes`, from `state`.
uint64_t Hash(std::string_view bytes, uint64_t state = 0xcbf29ce484222325ull) {
  for (const char c : bytes) {
    state ^= static_cast<unsigned char>(c);
    state *= 0x100000001b3ull;
  }
  return state;
}

std::optional<uint64_t> ReadKey() {
  const base::CommandLine& command_line =
      *base::CommandLine::ForCurrentProcess();
  const std::string key = command_line.GetSwitchValueASCII(kFarblingKeySwitch);
  if (key.empty()) {
    return std::nullopt;
  }
  return Mix(Hash(key));
}

// The key, read once in each process.
const std::optional<uint64_t>& Key() {
  static const std::optional<uint64_t> key = ReadKey();
  return key;
}

// The site a context's readings are varied for: its top-level document's,
// for a window; its own, for a worker. Written the same way for both, as a
// schemeful site is: scheme://registrable-domain, or scheme://host where
// there is no registrable domain (an IP address, "localhost"), and never
// with the port.
String SiteOf(const ExecutionContext& context) {
  if (const auto* window = DynamicTo<LocalDOMWindow>(context)) {
    return window->GetStorageKey().GetTopLevelSite().Serialize();
  }
  const SecurityOrigin* origin = context.GetSecurityOrigin();
  if (!origin) {
    return String();
  }
  if (origin->IsOpaque()) {
    return origin->ToString();
  }
  const String domain = origin->RegistrableDomain();
  return origin->Protocol() + "://" +
         (domain.empty() ? origin->Host() : domain);
}

}  // namespace

std::optional<uint64_t> FarblingSeed(const ExecutionContext* context) {
  const std::optional<uint64_t>& key = Key();
  if (!key || !context) {
    return std::nullopt;
  }
  return Mix(Hash(SiteOf(*context).Utf8(), *key));
}

uint64_t FarblingValue(uint64_t seed, uint64_t salt) {
  return Mix(seed ^ Mix(salt));
}

unsigned FarbledHardwareConcurrency(const ExecutionContext* context,
                                    unsigned true_count) {
  const std::optional<uint64_t> seed = FarblingSeed(context);
  if (!seed || true_count <= 2) {
    return true_count;
  }
  // 2 to true_count, each as likely.
  constexpr uint64_t kSalt = 1;
  return 2 +
         static_cast<unsigned>(FarblingValue(*seed, kSalt) % (true_count - 1));
}

std::optional<gfx::Size> FarbledScreenSize(const ExecutionContext* context,
                                           const gfx::Size& window) {
  if (!FarblingSeed(context)) {
    return std::nullopt;
  }
  // Common screens' sizes, smallest first.
  static constexpr std::array<gfx::Size, 11> kCommon = {
      gfx::Size(1280, 720),  gfx::Size(1366, 768),  gfx::Size(1440, 900),
      gfx::Size(1536, 864),  gfx::Size(1600, 900),  gfx::Size(1680, 1050),
      gfx::Size(1920, 1080), gfx::Size(1920, 1200), gfx::Size(2560, 1440),
      gfx::Size(2560, 1600), gfx::Size(3840, 2160)};
  for (const gfx::Size& size : kCommon) {
    if (size.width() >= window.width() && size.height() >= window.height()) {
      return size;
    }
  }
  return window;
}

void FarblePixels(const ExecutionContext* context,
                  base::span<uint8_t> pixels,
                  bool premultiplied) {
  const std::optional<uint64_t> seed = FarblingSeed(context);
  if (!seed) {
    return;
  }
  // xorshift64*, from the site's seed: one draw a pixel.
  constexpr uint64_t kSalt = 2;
  uint64_t state = FarblingValue(*seed, kSalt) | 1;
  for (size_t at = 0; at + 4 <= pixels.size(); at += 4) {
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    const uint64_t draw = state * 0x2545f4914f6cdd1dull;
    // One pixel in eight.
    if ((draw >> 61) != 0) {
      continue;
    }
    const uint8_t alpha = pixels[at + 3];
    if (alpha == 0) {
      continue;
    }
    uint8_t& channel = pixels[at + static_cast<size_t>((draw >> 32) % 3)];
    const uint8_t flipped = channel ^ 1;
    channel = premultiplied && flipped > alpha ? channel - 1 : flipped;
  }
}

void FarbleSamples(const ExecutionContext* context, base::span<float> samples) {
  const std::optional<uint64_t> seed = FarblingSeed(context);
  if (!seed) {
    return;
  }
  // 1 - 10^-4 to 1 + 10^-4, in steps of 10^-7.
  constexpr uint64_t kSalt = 3;
  const int64_t steps =
      static_cast<int64_t>(FarblingValue(*seed, kSalt) % 2001) - 1000;
  const float factor = 1.0f + static_cast<float>(steps) * 1e-7f;
  for (float& sample : samples) {
    sample *= factor;
  }
}

scoped_refptr<StaticBitmapImage> FarbledImage(
    const ExecutionContext* context,
    scoped_refptr<StaticBitmapImage> image) {
  if (!image || !FarblingSeed(context)) {
    return image;
  }
  const sk_sp<SkImage> source =
      image->MakeUnaccelerated()->PaintImageForCurrentFrame().GetSwSkImage();
  if (!source || (source->colorType() != kRGBA_8888_SkColorType &&
                  source->colorType() != kBGRA_8888_SkColorType)) {
    return image;
  }
  SkBitmap bitmap;
  if (!bitmap.tryAllocPixels(source->imageInfo()) ||
      !source->readPixels(bitmap.pixmap(), 0, 0)) {
    return image;
  }
  // tryAllocPixels() packs the rows.
  FarblePixels(
      context,
      UNSAFE_BUFFERS(base::span(static_cast<uint8_t*>(bitmap.getPixels()),
                                bitmap.computeByteSize())),
      source->alphaType() == kPremul_SkAlphaType);
  bitmap.setImmutable();
  return UnacceleratedStaticBitmapImage::Create(
      SkImages::RasterFromBitmap(bitmap));
}

}  // namespace blink
