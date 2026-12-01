// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_WARC_PAGE_SCROLLER_H_
#define CHROME_BROWSER_WARC_PAGE_SCROLLER_H_

#include "base/functional/callback.h"
#include "base/memory/weak_ptr.h"
#include "base/time/time.h"
#include "base/timer/timer.h"
#include "base/values.h"
#include "content/public/browser/web_contents_observer.h"

// Reads the page a tab shows to its end, as a person would: down a screen at
// a time, at a reader's pace though a quick one, then back to the top.
//
// A page loads much of what it shows only as it is read -- images below the
// fold, the next stories of an endless front page -- and an archive holds only
// what was loaded. So whatever archives a page unattended reads it first, and
// a person archiving by hand can have it read for them.
//
// The scrolling is done by a script run in a world of its own, which the
// page's scripts can neither see nor change, and which scrolls at once rather
// than smoothly: a page asking for smooth scrolling would otherwise not have
// moved by the time it is asked how far it got.
class PageScroller : public content::WebContentsObserver {
 public:
  struct Result {
    // How many screens it went down.
    int screens = 0;
    // Whether it came to the end, rather than giving up: the page stopped
    // answering, went away, or went on past kMaxScreens.
    bool reached_end = false;
  };
  using Done = base::OnceCallback<void(Result)>;

  // How far an endless page is read before it is left; and how long a page
  // has to answer before it is taken to have gone as far as it will.
  static constexpr int kMaxScreens = 40;
  static constexpr base::TimeDelta kScreenInterval = base::Milliseconds(350);
  static constexpr base::TimeDelta kStepTimeout = base::Seconds(3);

  // `done` is run once, from a task of its own, so that whatever owns this
  // may destroy it there.
  PageScroller(content::WebContents* web_contents, Done done);
  PageScroller(const PageScroller&) = delete;
  PageScroller& operator=(const PageScroller&) = delete;
  ~PageScroller() override;

  void Start();

 private:
  void Step();
  void OnStepped(base::Value at_end);
  void Finish(bool reached_end);

  // content::WebContentsObserver:
  void PrimaryPageChanged(content::Page& page) override;
  void WebContentsDestroyed() override;

  Done done_;
  int screens_ = 0;
  base::OneShotTimer timer_;
  base::WeakPtrFactory<PageScroller> weak_factory_{this};
};

#endif  // CHROME_BROWSER_WARC_PAGE_SCROLLER_H_
