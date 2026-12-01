// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_WACZ_REPLAY_REPLAY_OPENER_H_
#define CHROME_BROWSER_WACZ_REPLAY_REPLAY_OPENER_H_

#include "base/functional/callback.h"

class BrowserWindowInterface;

namespace base {
class FilePath;
}  // namespace base

namespace wacz_replay {

// Opens the archive at a path in a new replay tab of a browser window.
using ArchiveOpener =
    base::RepeatingCallback<void(BrowserWindowInterface* browser,
                                 const base::FilePath& path)>;

// How the UI that offers to open an archive -- the archive side panel --
// reaches replay. Replay lives in //chrome/browser, which depends on the
// panel and so cannot be depended on by it; //chrome/browser installs the
// opener when it starts instead (see wacz_replay::OpenArchive()).
void SetArchiveOpener(ArchiveOpener opener);

// Opens `path` in a new replay tab of `browser`. Does nothing until an opener
// is installed.
void OpenArchiveIn(BrowserWindowInterface* browser, const base::FilePath& path);

}  // namespace wacz_replay

#endif  // CHROME_BROWSER_WACZ_REPLAY_REPLAY_OPENER_H_
