// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_WARC_SESSION_PACKAGER_H_
#define CHROME_BROWSER_WARC_SESSION_PACKAGER_H_

#include <memory>

#include "base/no_destructor.h"
#include "base/scoped_observation.h"
#include "chrome/browser/ui/browser_window/public/browser_collection_observer.h"

class BrowserCollection;
class ScopedKeepAlive;

// Packages a --warc-output capture as a WACZ when the browser's last window
// closes, as a tab's capture is packaged when it stops (see WarcTabCapture).
//
// A session's capture lasts as long as the browser's windows do. When the last
// one closes, recording stops, and once the network service has closed the
// archive, the capture's directory is packaged and its loose archives removed
// (see warc::PackageCapture()). The browser is kept up until that is done; a
// capture the user named a single file for has no directory, and is left as it
// is.
class WarcSessionPackager : public BrowserCollectionObserver {
 public:
  WarcSessionPackager(const WarcSessionPackager&) = delete;
  WarcSessionPackager& operator=(const WarcSessionPackager&) = delete;

  ~WarcSessionPackager() override;

  // Starts watching for the last window to close, if this browser was started
  // with --warc-output. Lives for the rest of the process.
  static void MaybeStart();

 private:
  friend class base::NoDestructor<WarcSessionPackager>;

  WarcSessionPackager();

  // BrowserCollectionObserver:
  void OnBrowserClosed(BrowserWindowInterface* browser) override;

  base::ScopedObservation<BrowserCollection, BrowserCollectionObserver>
      observation_{this};

  // Keeps the browser running from startup until the capture is packaged.
  // Handed on when recording stops.
  std::unique_ptr<ScopedKeepAlive> keep_alive_;
};

#endif  // CHROME_BROWSER_WARC_SESSION_PACKAGER_H_
