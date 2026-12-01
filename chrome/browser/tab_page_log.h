// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_TAB_PAGE_LOG_H_
#define CHROME_BROWSER_TAB_PAGE_LOG_H_

#include <stddef.h>

#include <string>
#include <vector>

#include "base/containers/circular_deque.h"
#include "base/observer_list_types.h"
#include "base/time/time.h"
#include "content/public/browser/web_contents_observer.h"
#include "content/public/browser/web_contents_user_data.h"
#include "ui/base/page_transition_types.h"
#include "url/gurl.h"

// The pages a tab went to while it was archived, or replayed: the addresses
// typed into it and the links followed, so that what it loaded can be shown
// page by page.
//
// What the network service writes into a capture, and what a replay asks its
// archive for, say nothing of the page they were for -- they are requests, and
// a page is a navigation. But each is dated, and so is each page: when its
// navigation began, and when the page was committed to, from which on what
// the tab asks for is the new page's. Between the two only the navigation's
// own requests are the new page's; the page before is still running, and
// what it asks for meanwhile is its own. That is close rather than exact:
// what a page sends as it unloads, once the next has been committed to,
// counts as the next's.
class TabPageLog : public content::WebContentsObserver,
                   public content::WebContentsUserData<TabPageLog> {
 public:
  struct Page {
    // Counts the tab's pages from 1, in the order they began.
    int number = 0;
    GURL url;
    // The page's own title, as it last set it; empty until it sets one.
    std::u16string title;
    // When its navigation began, and when the tab was told to commit to it.
    base::Time start;
    base::Time committed;
    // What the navigation asked for on the way: the addresses it was
    // redirected from, and the page's own, each without its fragment, as a
    // request would ask for it.
    std::vector<GURL> addresses;
    // How it was arrived at: typed, a link followed, back...
    ui::PageTransition transition = ui::PAGE_TRANSITION_LINK;
    // Whether what it showed was an error page rather than the site's.
    bool error_page = false;
  };

  // Told about every tab's pages, on the UI thread.
  class Observer : public base::CheckedObserver {
   public:
    // `page` began in `web_contents`, or changed -- set its title.
    virtual void OnPageLogged(content::WebContents* web_contents,
                              const Page& page) {}
  };

  // The most pages kept. Older ones are dropped, and with them the grouping
  // of what they loaded.
  static constexpr size_t kMaxPagesKept = 1000;

  static void AddObserver(Observer* observer);
  static void RemoveObserver(Observer* observer);

  // Starts logging the pages `web_contents` goes to from now on, if it is not
  // logging them already -- or again, after Stop(), adding to those it has.
  static void Start(content::WebContents* web_contents);

  TabPageLog(const TabPageLog&) = delete;
  TabPageLog& operator=(const TabPageLog&) = delete;
  ~TabPageLog() override;

  // Stops logging pages, as when the tab stops archiving or pauses. Those
  // logged are kept to show.
  void Stop();

  // The latest pages, oldest first.
  const base::circular_deque<Page>& pages() const { return pages_; }

 private:
  friend class content::WebContentsUserData<TabPageLog>;

  explicit TabPageLog(content::WebContents* web_contents);

  // content::WebContentsObserver:
  void DidFinishNavigation(content::NavigationHandle* handle) override;
  void TitleWasSet(content::NavigationEntry* entry) override;

  void Notify(const Page& page);

  bool logging_ = true;
  base::circular_deque<Page> pages_;
  int page_count_ = 0;

  // The navigation entry the latest page committed to, whose title is the
  // page's.
  int latest_entry_id_ = 0;

  WEB_CONTENTS_USER_DATA_KEY_DECL();
};

#endif  // CHROME_BROWSER_TAB_PAGE_LOG_H_
