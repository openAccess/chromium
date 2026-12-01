// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/tab_page_log.h"

#include "base/no_destructor.h"
#include "base/observer_list.h"
#include "content/public/browser/navigation_controller.h"
#include "content/public/browser/navigation_entry.h"
#include "content/public/browser/navigation_handle.h"
#include "content/public/browser/navigation_handle_timing.h"
#include "content/public/browser/web_contents.h"

namespace {

base::ObserverList<TabPageLog::Observer>& Observers() {
  static base::NoDestructor<base::ObserverList<TabPageLog::Observer>> observers;
  return *observers;
}

// `ticks` on the wall clock, which is what the exchanges a page loaded are
// dated by.
base::Time ToTime(base::TimeTicks ticks) {
  if (ticks.is_null()) {
    return base::Time::Now();
  }
  return base::Time::Now() - (base::TimeTicks::Now() - ticks);
}

}  // namespace

// static
void TabPageLog::AddObserver(Observer* observer) {
  Observers().AddObserver(observer);
}

// static
void TabPageLog::RemoveObserver(Observer* observer) {
  Observers().RemoveObserver(observer);
}

// static
void TabPageLog::Start(content::WebContents* web_contents) {
  CreateForWebContents(web_contents);
  FromWebContents(web_contents)->logging_ = true;
}

TabPageLog::TabPageLog(content::WebContents* web_contents)
    : content::WebContentsObserver(web_contents),
      content::WebContentsUserData<TabPageLog>(*web_contents) {}

TabPageLog::~TabPageLog() = default;

void TabPageLog::Stop() {
  logging_ = false;
}

void TabPageLog::DidFinishNavigation(content::NavigationHandle* handle) {
  if (!logging_ || !handle->IsInPrimaryMainFrame() || !handle->HasCommitted()) {
    return;
  }
  // A same-document navigation mostly stays on the page it was on -- a jump
  // to an anchor, a tab of the page opened. But a site that runs as one
  // document goes from page to page by them: YouTube, from one video to the
  // next, changes its address and fetches what the next one needs, loading no
  // document. Another path or query is another page; a fragment alone is not.
  if (handle->IsSameDocument() &&
      (pages_.empty() ||
       handle->GetURL().GetWithoutRef() == pages_.back().url.GetWithoutRef())) {
    return;
  }
  // Only what an archive could hold: a new tab page is not a page of it.
  if (!handle->GetURL().SchemeIsHTTPOrHTTPS()) {
    return;
  }
  content::NavigationEntry* entry =
      web_contents()->GetController().GetLastCommittedEntry();
  Page page;
  page.number = ++page_count_;
  page.url = handle->GetURL();
  page.title = entry ? entry->GetTitle() : std::u16string();
  page.start = ToTime(handle->NavigationStart());
  page.committed =
      ToTime(handle->GetNavigationHandleTiming().navigation_commit_sent_time);
  // What the page was fetched as: the addresses its navigation went through.
  // One reached within the document had no request of its own, but while
  // archiving its document is fetched, at its own address (see
  // WarcTabCapture).
  if (handle->IsSameDocument()) {
    page.addresses.push_back(handle->GetURL().GetWithoutRef());
  } else {
    for (const GURL& address : handle->GetRedirectChain()) {
      page.addresses.push_back(address.GetWithoutRef());
    }
  }
  page.transition = handle->GetPageTransition();
  page.error_page = handle->IsErrorPage();
  latest_entry_id_ = entry ? entry->GetUniqueID() : 0;

  if (pages_.size() == kMaxPagesKept) {
    pages_.pop_front();
  }
  pages_.push_back(std::move(page));
  Notify(pages_.back());
}

void TabPageLog::TitleWasSet(content::NavigationEntry* entry) {
  if (!logging_ || pages_.empty() || !entry ||
      entry->GetUniqueID() != latest_entry_id_ ||
      entry->GetTitle() == pages_.back().title) {
    return;
  }
  pages_.back().title = entry->GetTitle();
  Notify(pages_.back());
}

void TabPageLog::Notify(const Page& page) {
  for (Observer& observer : Observers()) {
    observer.OnPageLogged(web_contents(), page);
  }
}

WEB_CONTENTS_USER_DATA_KEY_IMPL(TabPageLog);
