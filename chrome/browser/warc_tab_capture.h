// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_WARC_TAB_CAPTURE_H_
#define CHROME_BROWSER_WARC_TAB_CAPTURE_H_

#include <stddef.h>
#include <stdint.h>

#include <list>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "base/containers/circular_deque.h"
#include "base/files/file_path.h"
#include "base/memory/weak_ptr.h"
#include "base/observer_list_types.h"
#include "base/time/time.h"
#include "base/timer/timer.h"
#include "base/unguessable_token.h"
#include "chrome/browser/warc_page_scroller.h"
#include "content/public/browser/storage_partition_config.h"
#include "content/public/browser/web_contents_observer.h"
#include "content/public/browser/web_contents_user_data.h"
#include "mojo/public/cpp/bindings/receiver.h"
#include "services/network/public/mojom/network_service.mojom.h"
#include "url/gurl.h"

class ScopedKeepAlive;

namespace base {
class CommandLine;
}  // namespace base

namespace network {
class SimpleURLLoader;
}  // namespace network

// Archives one tab to a WARC capture of its own, without --warc-output and
// without recording anything else the browser does.
//
// The network service records a request into a capture when the request is
// marked with that capture's id. The browser marks a tab's navigations and the
// factories its frames load through (ChromeContentBrowserClient::
// GetWarcCaptureId asks this class), so the archive holds what the tab loaded
// and nothing from the tabs beside it. Much of what a tab loads is loaded by
// no frame, though: a worker's script and what the worker fetches, a service
// worker and everything a page it controls asks for through it. For those the
// tab's storage partition is marked (see below), which is named for the
// capture, so that its network context records into the capture whatever is
// loaded in it.
//
// Each capture gets a directory of its own, named as a --warc-output capture
// is, holding its archive and its page list while it runs. It goes inside the
// --warc-output directory when one was given, and otherwise in a "WARC"
// directory under the default downloads directory. When the capture stops --
// or the tab closes, or the browser does -- the archive is packaged as a WACZ
// in that directory, named for it, and the loose archive removed (see
// warc::PackageCapture()). The browser stays up until that is done, so that
// quitting in the middle of a capture still leaves a WACZ.
//
// A capture starts from nothing: the tab is replaced by one in a storage
// partition of its own, in memory and empty -- no cookies, no site storage, no
// cache, no renderer that has loaded anything -- which then loads the page
// afresh. Replay begins from the same nothing, so the page's scripts take the
// same path in both; captured with the profile's own state, a site that
// remembered a visitor took a path at capture that replay, knowing no one,
// could not follow, and asked for what had never been fetched. The tab stays
// in that partition until it closes, archiving or not, and is signed in to
// nothing it was not signed in to there.
//
// The network service reports each exchange it writes, and the capture keeps
// them, so that what is going into the archive can be shown as it happens.
//
// An archive goes on in a new WARC file once the one it is writing passes
// --warc-max-file-size bytes (kDefaultMaxWarcBytes when not given), all of
// them packaged into its one WACZ.
class WarcTabCapture : public content::WebContentsObserver,
                       public content::WebContentsUserData<WarcTabCapture>,
                       public network::mojom::WarcCaptureObserver,
                       public network::mojom::WarcOutputProvider {
 public:
  // One exchange the capture wrote, as the network service reported it.
  struct Exchange {
    Exchange();
    Exchange(const Exchange&);
    Exchange& operator=(const Exchange&);
    ~Exchange();

    GURL url;
    std::string method;
    // 0 when the archive holds the request alone.
    int status_code = 0;
    std::string mime_type;
    uint64_t body_bytes = 0;
    bool truncated = false;
    // WARC-Truncated's reason, empty when the body is whole.
    std::string truncated_reason;
    // Whether the write queue had no room for one of its records.
    bool dropped = false;
    base::Time time;
    // The origin of the page it was made for (see
    // network::mojom::WarcRecordedExchange).
    std::string browsing_context;
  };

  // A whole file fetched because a page read only parts of it, and how far
  // that has got (network::mojom::WarcRangeCompletion).
  struct WholeFile {
    WholeFile();
    WholeFile(const WholeFile&);
    WholeFile& operator=(const WholeFile&);
    ~WholeFile();

    GURL url;
    // Over, and in the archive -- whole unless `truncated_reason` says why
    // not.
    bool done = false;
    uint64_t received_bytes = 0;
    // As the response declared it; unknown until it has.
    std::optional<uint64_t> expected_bytes;
    std::string truncated_reason;
  };

  // The size past which an archive goes on in a new WARC file, when
  // --warc-max-file-size does not say.
  static constexpr uint64_t kDefaultMaxWarcBytes = 1'000'000'000;

  // The size past which an archive goes on in a new WARC file:
  // --warc-max-file-size, in bytes, or kDefaultMaxWarcBytes. 0 is one file.
  static uint64_t MaxWarcBytes(const base::CommandLine& command_line);

  // Told about every tab's capture, on the UI thread. A tab's WebContents is
  // replaced when it starts archiving, so an observer of one tab compares
  // against whatever the tab holds now rather than keeping a WebContents.
  class Observer : public base::CheckedObserver {
   public:
    // `web_contents` started or stopped archiving, or its capture moved on --
    // its directory became known, or recording began.
    virtual void OnCaptureChanged(content::WebContents* web_contents) {}

    // The capture of `web_contents` wrote `exchange`.
    virtual void OnExchangeRecorded(content::WebContents* web_contents,
                                    const Exchange& exchange) {}

    // A capture that stopped was saved: what was in `directory` is now in
    // `saved_directory` -- renamed for the capture's name, if it was given
    // one -- and packaged as `wacz`, which is empty if the capture had to be
    // left as loose files. The tab may be gone by now.
    virtual void OnCaptureSaved(const base::FilePath& directory,
                                const base::FilePath& saved_directory,
                                const base::FilePath& wacz) {}
  };

  // How long Visit() waits for a page to finish loading before it reads what
  // there is, and how long it waits once it has read to the end.
  static constexpr base::TimeDelta kVisitLoadTimeout = base::Seconds(30);
  static constexpr base::TimeDelta kVisitSettleTime = base::Seconds(3);

  // A page reached within the document -- YouTube's next video -- was never
  // fetched as a document, so a replay could not be opened at it, only clicked
  // through to from the page it began on. Once the tab has stayed at such an
  // address for kDocumentFetchDelay -- long enough to be a page rather than a
  // passing state of one -- its document is fetched in the tab's partition,
  // and so archived, as it would have been had it been navigated to. At most
  // kMaxDocumentFetches times a capture, each address once.
  static constexpr base::TimeDelta kDocumentFetchDelay = base::Seconds(2);
  static constexpr size_t kMaxDocumentFetches = 200;

  // How many of the most recent exchanges a capture keeps to show. The count
  // and size below cover every exchange, kept or not.
  static constexpr size_t kMaxExchangesKept = 10000;

  WarcTabCapture(const WarcTabCapture&) = delete;
  WarcTabCapture& operator=(const WarcTabCapture&) = delete;

  ~WarcTabCapture() override;

  // Whether `web_contents` is being archived on its own.
  static bool IsCapturing(content::WebContents* web_contents);

  // Makes the tab that archives what `web_contents` shows, from an empty state
  // (see above), and starts archiving it. The caller puts the returned tab in
  // place of `web_contents`; it loads the page once its capture has started.
  // A tab showing a page that is not on the web -- a new tab page, say -- is
  // replaced all the same, so that whatever is browsed to from it starts
  // empty too.
  //
  // `signed_in` starts it with the person's archiving sign-ins instead (see
  // warc_signins): signed in to the sites they signed in to for archiving,
  // and to nothing else.
  static std::unique_ptr<content::WebContents> StartInEmptyState(
      content::WebContents* web_contents,
      bool signed_in = false);

  // Makes the tab, as StartInEmptyState() does, that archives a list of
  // pages: it visits `urls` in turn (see Visit()), and once it has visited
  // the last, stops archiving and saves the archive. `urls` must not be
  // empty.
  static std::unique_ptr<content::WebContents> StartVisiting(
      content::WebContents* web_contents,
      std::vector<GURL> urls,
      bool signed_in = false);

  // Stops archiving `web_contents` and closes its archive, if it is being
  // archived. A whole file still being fetched for it (WholeFile) is waited
  // for first, with the capture paused, so that the archive holds it:
  // finishing() meanwhile. Stopping it again, or closing the tab, closes the
  // archive at once, without what is still to come.
  static void Stop(content::WebContents* web_contents);

  // The capture `web_contents` records into, if it is being archived on its
  // own. Null-safe, since a navigation can be asked about before it has a tab.
  static std::optional<base::UnguessableToken> GetCaptureId(
      content::WebContents* web_contents);

  // The storage partition a tab archived into `capture_id` is made in: in
  // memory, its own, and named for the capture, so that what is loaded there
  // can be told apart by partition alone.
  static content::StoragePartitionConfig CapturePartition(
      content::BrowserContext* browser_context,
      const base::UnguessableToken& capture_id);

  // The capture that `config` was made for by CapturePartition(), if it was.
  // Says nothing of whether that capture is still running: once it stops, the
  // network service records its id's requests as unmarked.
  static std::optional<base::UnguessableToken> CaptureIdOfPartition(
      const content::StoragePartitionConfig& config);

  static void AddObserver(Observer* observer);
  static void RemoveObserver(Observer* observer);

  // Renames a capture already saved -- its WACZ at `wacz`, in `directory` --
  // as SetName() names one being made: the WACZ's title becomes `name`, and
  // it and its directory are renamed for it. Observers hear OnCaptureSaved()
  // once it is done, with where the capture is now, which is where it was if
  // it could not be renamed.
  static void RenameSaved(const base::FilePath& directory,
                          const base::FilePath& wacz,
                          const std::string& name);

  // `name` as the name of a file or a directory: trimmed, cut short, and with
  // what a file system refuses -- a path separator above all -- replaced, nor
  // beginning with a dot, which would hide it. Empty if nothing usable is
  // left.
  static std::string FileNameForName(const std::string& name);

  // Different for each capture the browser starts, so that something showing
  // one can tell when it has been replaced by another.
  int serial() const { return serial_; }

  // The capture's directory, empty until its files are open.
  const base::FilePath& directory() const { return directory_; }

  // Whether the network service is recording yet. Until it is, the tab waits
  // to load what it was started on.
  bool started() const { return started_; }

  // Pauses archiving, or resumes it. While paused, the tab browses as before,
  // in its own partition, but what it loads is not written -- only what was
  // already loading -- and the pages it goes to are not listed. The archive
  // stays open, and resuming carries on in it.
  void SetPaused(bool paused);
  bool paused() const { return paused_; }

  // Stopped, and waiting for its whole files to be in before it closes
  // (Stop()). Paused meanwhile; SetPaused() does nothing.
  bool finishing() const { return finishing_; }

  // The whole files it has fetched, is fetching or has queued, in the order
  // the pages first read them; and how many of them are not in yet.
  const std::vector<WholeFile>& whole_files() const { return whole_files_; }
  size_t whole_files_pending() const;

  // Visits `urls` in turn, after any it was given before, as a reader would:
  // loads each, waits for it to finish loading -- or kVisitLoadTimeout --
  // scrolls down it a screen at a time to its end, so that what a page loads
  // only as it is read is loaded and archived too, scrolls back to the top,
  // and waits kVisitSettleTime for what it loads late before going on. While
  // archiving is paused it goes on to no other page.
  void Visit(std::vector<GURL> urls);

  // Of the pages Visit() was given: how many it has finished with, how many
  // there are, and the one it is on -- empty between pages and once done.
  bool visiting_list() const { return visit_phase_ != VisitPhase::kIdle; }

  // Whether it was started with the archiving sign-ins.
  bool signed_in() const { return signed_in_; }
  size_t visits_done() const { return visits_done_; }
  size_t visit_total() const { return visit_total_; }
  const GURL& visiting() const { return visiting_; }

  // What the archive is to be called: the WACZ's title, and the name of it
  // and of its directory once packaged. Empty until given one, which leaves
  // both named as the directory was made, "chrdl-<time>".
  void SetName(const std::string& name);
  const std::string& name() const { return name_; }

  // The most recent exchanges, oldest first.
  const base::circular_deque<Exchange>& exchanges() const { return exchanges_; }
  size_t exchange_count() const { return exchange_count_; }
  uint64_t body_bytes() const { return body_bytes_; }

  // A capture's directory and its files, opened off the UI thread.
  struct OpenedCapture;

 private:
  friend class content::WebContentsUserData<WarcTabCapture>;

  WarcTabCapture(content::WebContents* web_contents,
                 const base::UnguessableToken& capture_id);

  // Starts archiving `web_contents` into `capture_id`, a tab made by
  // StartInEmptyState() in that capture's partition.
  static void Start(content::WebContents* web_contents,
                    const base::UnguessableToken& capture_id);

  // Hands the opened files to the network service. Static so that a tab that
  // stopped archiving, or closed, while they were opening still gets them
  // closed off the UI thread.
  static void OnCaptureOpened(base::WeakPtr<WarcTabCapture> self,
                              std::optional<OpenedCapture> opened);

  void OnCaptureStarted();

  // Loads the page a tab made by StartInEmptyState() is waiting to show, if it
  // still is.
  void LoadInitialUrl();

  // Makes the tab a capture starts in, in a partition of its own and its
  // first SiteInstance's site fixed for `url`, the first page it is to show.
  static std::unique_ptr<content::WebContents> MakeCaptureTab(
      content::WebContents* web_contents,
      const GURL& url,
      bool signed_in);

  // The sign-ins are in the tab's partition: it can load once recording has
  // begun too.
  void OnSignInsCopied();

  // Loads what the tab is to show first -- the page it was started on, or the
  // first of a list -- once both recording has begun and any sign-ins are in.
  void BeginLoading();

  // The steps of Visit(): on to the next page, or done; the page has loaded,
  // or given up waiting, and is read to its end; and once it has been, a
  // moment's wait.
  void VisitNext();
  void OnVisitLoaded();
  void OnVisitScrolled(PageScroller::Result result);

  // Writes the page waiting for its title, closes the archive, and packages
  // it once it is closed.
  void Finish();

  // Stop() with whole files still to come: pauses the capture and the tab's
  // page list, and waits. OnRangeCompletion() stops it once the last is in.
  void WaitForWholeFiles();

  // Fetches the document of the page at `address`, reached within the
  // document, if the tab is still on it (see kDocumentFetchDelay).
  void FetchDocument(const GURL& address);
  void OnDocumentFetched(network::SimpleURLLoader* loader,
                         std::optional<std::string> body);

  // content::WebContentsObserver:
  void DidFinishNavigation(content::NavigationHandle* handle) override;
  void DidStopLoading() override;
  void WebContentsDestroyed() override;

  // network::mojom::WarcCaptureObserver:
  void OnExchangeRecorded(
      network::mojom::WarcRecordedExchangePtr exchange) override;
  void OnRangeCompletion(
      network::mojom::WarcRangeCompletionPtr completion) override;

  // network::mojom::WarcOutputProvider: the capture's next WARC file, once
  // the one it is writing has passed MaxWarcBytes().
  void ProvideNextFile(ProvideNextFileCallback callback) override;

  static void NotifyCaptureChanged(content::WebContents* web_contents);

  // Stops `web_contents`'s capture, if it is still the one numbered `serial`:
  // from a task of its own, for what the capture itself calls.
  static void StopSoon(content::WebContents* web_contents, int serial);

  const base::UnguessableToken capture_id_;
  const int serial_;

  // Empty until the capture's files are open.
  base::FilePath directory_;
  // What its WARC files are named for, and how many it has opened after the
  // first.
  std::string archive_stem_;
  int archives_rotated_ = 0;

  bool started_ = false;
  bool finished_ = false;
  // Stopped, and waiting for its whole files (Stop()).
  bool finishing_ = false;
  std::vector<WholeFile> whole_files_;
  bool signed_in_ = false;
  // Started signed in, and the sign-ins are still being given to the tab.
  bool awaiting_signins_ = false;
  bool paused_ = false;
  std::string name_;

  // Keeps the browser running from the start of the capture until it is
  // packaged, should the last window close first. Handed on when the capture
  // stops, to be let go once the WACZ is written.
  std::unique_ptr<ScopedKeepAlive> keep_alive_;

  base::circular_deque<Exchange> exchanges_;
  size_t exchange_count_ = 0;
  uint64_t body_bytes_ = 0;

  // Hears from the network service until the capture stops.
  mojo::Receiver<network::mojom::WarcCaptureObserver> observer_receiver_{this};
  // Asked for the next WARC file, while the capture runs.
  mojo::Receiver<network::mojom::WarcOutputProvider> output_receiver_{this};

  // The page the tab is to load, which it does not until its requests will be
  // recorded. Empty for a tab that had nothing to show.
  std::optional<GURL> initial_url_;

  // Where Visit() is with a page.
  enum class VisitPhase {
    kIdle,
    // Paused before the next page.
    kWaiting,
    kLoading,
    kScrolling,
    kSettling,
  };
  VisitPhase visit_phase_ = VisitPhase::kIdle;
  base::circular_deque<GURL> to_visit_;
  size_t visits_done_ = 0;
  size_t visit_total_ = 0;
  GURL visiting_;
  // The page being visited has been navigated to, so that its loading
  // stopping is its own and not the page before's.
  bool visit_navigated_ = false;
  std::unique_ptr<PageScroller> scroller_;
  // Made by StartVisiting(): stops once the last page is visited.
  bool stop_when_visited_ = false;
  base::OneShotTimer visit_timer_;

  // The address, without its fragment, the tab is at; and the documents of
  // pages reached within a document, waiting to be fetched, being fetched
  // and fetched.
  GURL current_address_;
  base::OneShotTimer document_fetch_timer_;
  std::list<std::unique_ptr<network::SimpleURLLoader>> document_loaders_;
  std::set<GURL> documents_fetched_;

  base::WeakPtrFactory<WarcTabCapture> weak_factory_{this};

  WEB_CONTENTS_USER_DATA_KEY_DECL();
};

#endif  // CHROME_BROWSER_WARC_TAB_CAPTURE_H_
