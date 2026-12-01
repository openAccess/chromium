// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_WARC_PAGE_RECORDER_H_
#define CHROME_BROWSER_WARC_PAGE_RECORDER_H_

#include <optional>
#include <set>
#include <string>
#include <utility>

#include "base/files/file_path.h"
#include "base/memory/scoped_refptr.h"
#include "base/time/time.h"
#include "content/public/browser/web_contents_observer.h"
#include "content/public/browser/web_contents_user_data.h"
#include "url/gurl.h"

// Records the pages a --warc-output capture visited, as the "pages.jsonl" a
// WACZ requires beside the archives themselves.
//
// The archive can be built from the WARC files alone, but not this: a WARC
// says which resources were fetched, never which of them a person navigated to
// or what the result was called. Deriving it afterwards means guessing -- the
// tooling picks likely-looking HTML responses and uses the URL where the title
// belongs. Only the browser knows, so only the browser can write it.
//
// One of these is attached per tab. Under --warc-output each appends to the one
// file the session's capture shares; a tab archived on its own (see
// WarcTabCapture) writes to its own capture's instead.
namespace base {
class SequencedTaskRunner;
}  // namespace base

class WarcPageRecorder : public content::WebContentsObserver,
                         public content::WebContentsUserData<WarcPageRecorder> {
 public:
  WarcPageRecorder(const WarcPageRecorder&) = delete;
  WarcPageRecorder& operator=(const WarcPageRecorder&) = delete;

  ~WarcPageRecorder() override;

  // Attaches a recorder if this browser is capturing to a WARC. Costs nothing
  // when it is not, which is every ordinary run.
  static void MaybeCreateForWebContents(content::WebContents* web_contents);

  // Lists this tab's pages in `directory` from now on, or in the session's
  // capture again if `directory` is empty. The page waiting for its title is
  // written first, to wherever it was headed: it was loaded under that
  // capture.
  void SetCaptureDirectory(const base::FilePath& directory);

  // Lists no pages while `paused`, as while the tab's own capture is paused:
  // what they load is not in the archive, so the list would point at nothing.
  // The page waiting for its title was loaded before, and is written first.
  void SetPaused(bool paused);

  // The sequence page lists are written on. A task posted to it runs after
  // every page already handed to it is written, which is how whatever reads a
  // finished capture's list -- packaging it -- knows the list is complete.
  // Blocks shutdown, as the writes themselves do.
  static scoped_refptr<base::SequencedTaskRunner> FileSequence();

  // Page lists are written on one sequence for the life of the process. A test
  // gets a thread pool of its own, and the sequence made in an earlier test's
  // runs nothing; this has the next write make a new one.
  static void ResetFileSequenceForTesting();

 private:
  friend class content::WebContentsUserData<WarcPageRecorder>;

  explicit WarcPageRecorder(content::WebContents* web_contents);

  // content::WebContentsObserver:
  void DidRedirectNavigation(content::NavigationHandle* handle) override;
  void DidFinishNavigation(content::NavigationHandle* handle) override;
  void DidStopLoading() override;
  void TitleWasSet(content::NavigationEntry* entry) override;
  void WebContentsDestroyed() override;

  // Writes the page that was waiting for a title, if there is one.
  //
  // A page is written when it stops loading rather than when it commits,
  // because its title is not known at commit -- the document has not been
  // parsed yet. Anything that ends the wait writes what is known by then: the
  // next navigation, the tab closing, or the browser exiting.
  void WritePendingPage();

  // A page that has committed but is not written yet. Its URL and time are
  // fixed at commit, and the time is when the page was requested, so a slow
  // page is dated as its records are rather than when it finished.
  //
  // Its title is its own navigation entry's, kept as the page sets it. The
  // tab's title is not the page's: a tab whose page has none shows a URL
  // instead, and by the time the next page replaces this one, that URL is
  // the next page's.
  struct PendingPage {
    GURL url;
    base::Time at;
    std::string id;
    int entry_id;
    std::u16string title;
    // Reached within the document. Such a page stops loading as soon as its
    // address changes, before the site has given it its title, so it waits
    // for the next page, or the end of the capture, to be written.
    bool same_document = false;
    // And the document it was reached within, which a replay loads to reach
    // it as the capture did.
    GURL document;
  };
  std::optional<PendingPage> pending_;

  // When the main frame's navigation in flight last followed a redirect, by
  // navigation id: the date of the request its page will be recorded under.
  std::optional<std::pair<int64_t, base::Time>> last_redirect_;

  // The capture of this tab alone, if it has one. Empty means the session's.
  base::FilePath capture_directory_;

  bool paused_ = false;

  // The address, without its fragment, of the page the tab is on: what a
  // same-document navigation has to change to reach another page.
  GURL current_address_;

  // The address of the document the tab shows: where it last loaded one.
  GURL document_address_;

  // The addresses listed in the current capture's page list, each once: a
  // page gone back to is the page already listed.
  std::set<GURL> listed_;

  WEB_CONTENTS_USER_DATA_KEY_DECL();
};

#endif  // CHROME_BROWSER_WARC_PAGE_RECORDER_H_
