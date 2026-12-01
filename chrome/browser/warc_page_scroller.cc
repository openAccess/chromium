// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/warc_page_scroller.h"

#include <utility>

#include "base/functional/bind.h"
#include "base/task/sequenced_task_runner.h"
#include "chrome/common/chrome_isolated_world_ids.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/web_contents.h"

namespace {

// Scrolls down most of a screen and says whether that was the end of the
// page: it did not move, or the bottom of the screen is at the bottom of the
// page.
constexpr char16_t kStepScript[] = uR"((() => {
  const page = document.scrollingElement || document.documentElement;
  if (!page) return true;
  const before = page.scrollTop;
  window.scrollBy({top: Math.max(200, Math.floor(innerHeight * 0.8)),
                   behavior: 'instant'});
  return page.scrollTop === before ||
         page.scrollTop + innerHeight >= page.scrollHeight - 2;
})())";

constexpr char16_t kToTopScript[] =
    u"window.scrollTo({top: 0, behavior: 'instant'})";

}  // namespace

PageScroller::PageScroller(content::WebContents* web_contents, Done done)
    : content::WebContentsObserver(web_contents), done_(std::move(done)) {}

PageScroller::~PageScroller() = default;

void PageScroller::Start() {
  Step();
}

void PageScroller::Step() {
  content::RenderFrameHost* frame =
      web_contents() ? web_contents()->GetPrimaryMainFrame() : nullptr;
  if (!frame || !frame->IsRenderFrameLive()) {
    Finish(/*reached_end=*/false);
    return;
  }
  if (screens_ >= kMaxScreens) {
    Finish(/*reached_end=*/false);
    return;
  }
  ++screens_;
  frame->ExecuteJavaScriptInIsolatedWorld(
      kStepScript,
      base::BindOnce(&PageScroller::OnStepped, weak_factory_.GetWeakPtr()),
      ISOLATED_WORLD_ID_CHROME_INTERNAL);
  // A page too busy to answer has gone as far as it will.
  timer_.Start(FROM_HERE, kStepTimeout,
               base::BindOnce(&PageScroller::Finish, base::Unretained(this),
                              /*reached_end=*/false));
}

void PageScroller::OnStepped(base::Value at_end) {
  if (!done_) {
    return;
  }
  timer_.Stop();
  if (at_end.is_bool() && !at_end.GetBool()) {
    timer_.Start(FROM_HERE, kScreenInterval,
                 base::BindOnce(&PageScroller::Step, base::Unretained(this)));
    return;
  }
  Finish(/*reached_end=*/true);
}

void PageScroller::Finish(bool reached_end) {
  if (!done_) {
    return;
  }
  timer_.Stop();
  weak_factory_.InvalidateWeakPtrs();
  if (content::RenderFrameHost* frame =
          web_contents() ? web_contents()->GetPrimaryMainFrame() : nullptr;
      frame && frame->IsRenderFrameLive()) {
    frame->ExecuteJavaScriptInIsolatedWorld(kToTopScript, base::NullCallback(),
                                            ISOLATED_WORLD_ID_CHROME_INTERNAL);
  }
  Result result;
  result.screens = screens_;
  result.reached_end = reached_end;
  base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE, base::BindOnce(std::move(done_), result));
}

void PageScroller::PrimaryPageChanged(content::Page& page) {
  // Another page: this one was read as far as it got.
  Finish(/*reached_end=*/false);
}

void PageScroller::WebContentsDestroyed() {
  Finish(/*reached_end=*/false);
  Observe(nullptr);
}
