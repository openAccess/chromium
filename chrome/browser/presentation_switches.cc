// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/presentation_switches.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include "base/command_line.h"
#include "base/no_destructor.h"
#include "base/rand_util.h"
#include "base/strings/strcat.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_split.h"
#include "content/public/common/content_switches.h"

namespace {

// Read by blink's core/frame/farbling.cc, which content can't depend on, so
// spelled out here as content spells it out to pass it on.
constexpr char kFarblingKey[] = "farbling-key";

constexpr char kNetworkInformationApi[] = "NetworkInformationApi";

// Made new at each start, so that what a site is told changes from one to
// the next.
const std::string& FarblingKey() {
  static const base::NoDestructor<std::string> key(
      base::HexEncode(base::RandBytesAsVector(16)));
  return *key;
}

}  // namespace

void AddPresentationSwitches(base::CommandLine* command_line) {
  if (!command_line->HasSwitch(kFarblingKey)) {
    command_line->AppendSwitchASCII(kFarblingKey, FarblingKey());
  }
  const std::string disabled =
      command_line->GetSwitchValueASCII(switches::kDisableBlinkFeatures);
  const std::vector<std::string_view> features = base::SplitStringPiece(
      disabled, ",", base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY);
  if (!std::ranges::contains(features, kNetworkInformationApi)) {
    command_line->AppendSwitchASCII(
        switches::kDisableBlinkFeatures,
        disabled.empty()
            ? std::string(kNetworkInformationApi)
            : base::StrCat({disabled, ",", kNetworkInformationApi}));
  }
}
