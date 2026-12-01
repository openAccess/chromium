// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/wacz_replay/replay_opener.h"

#include <utility>

#include "base/files/file_path.h"
#include "base/no_destructor.h"

namespace wacz_replay {

namespace {

ArchiveOpener& Opener() {
  static base::NoDestructor<ArchiveOpener> opener;
  return *opener;
}

}  // namespace

void SetArchiveOpener(ArchiveOpener opener) {
  Opener() = std::move(opener);
}

void OpenArchiveIn(BrowserWindowInterface* browser,
                   const base::FilePath& path) {
  if (Opener()) {
    Opener().Run(browser, path);
  }
}

}  // namespace wacz_replay
