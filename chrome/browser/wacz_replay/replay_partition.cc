// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/wacz_replay/replay_partition.h"

#include <memory>

#include "base/supports_user_data.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/storage_partition.h"
#include "content/public/browser/web_contents.h"

namespace wacz_replay {

bool IsReplayPartition(const content::StoragePartitionConfig& config) {
  return config.partition_domain() == kPartitionDomain;
}

bool IsReplayTab(content::WebContents* web_contents) {
  return IsReplayPartition(
      web_contents->GetPrimaryMainFrame()->GetStoragePartition()->GetConfig());
}

namespace {

// Where a replay tab keeps the color scheme it shows its pages in.
const void* const kCapturedColorSchemeKey = &kCapturedColorSchemeKey;

struct CapturedColorSchemeData : base::SupportsUserData::Data {
  explicit CapturedColorSchemeData(bool dark) : dark(dark) {}
  bool dark;
};

}  // namespace

void SetCapturedColorScheme(content::WebContents* web_contents,
                            std::optional<bool> dark) {
  if (CapturedColorScheme(web_contents) == dark) {
    return;
  }
  if (dark) {
    web_contents->SetUserData(kCapturedColorSchemeKey,
                              std::make_unique<CapturedColorSchemeData>(*dark));
  } else {
    web_contents->RemoveUserData(kCapturedColorSchemeKey);
  }
  web_contents->OnWebPreferencesChanged();
}

std::optional<bool> CapturedColorScheme(content::WebContents* web_contents) {
  const auto* data = static_cast<const CapturedColorSchemeData*>(
      web_contents ? web_contents->GetUserData(kCapturedColorSchemeKey)
                   : nullptr);
  return data ? std::optional<bool>(data->dark) : std::nullopt;
}

}  // namespace wacz_replay
