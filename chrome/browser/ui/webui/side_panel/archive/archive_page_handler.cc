// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/ui/webui/side_panel/archive/archive_page_handler.h"

#include <stdint.h>

#include <algorithm>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include "base/files/file.h"
#include "base/files/file_path.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/json/json_writer.h"
#include "base/no_destructor.h"
#include "base/numerics/safe_conversions.h"
#include "base/path_service.h"
#include "base/strings/strcat.h"
#include "base/strings/string_util.h"
#include "base/strings/stringprintf.h"
#include "base/strings/utf_string_conversions.h"
#include "base/task/thread_pool.h"
#include "base/timer/timer.h"
#include "chrome/browser/platform_util.h"
#include "chrome/browser/profiles/profile.h"
#include "chrome/browser/ui/browser_window/public/browser_window_interface.h"
#include "chrome/browser/ui/select_file_policy/chrome_select_file_policy.h"
#include "chrome/browser/ui/tabs/tab_enums.h"
#include "chrome/browser/ui/tabs/tab_strip_model.h"
#include "chrome/browser/ui/webui/side_panel/archive/archive_agent_queries.h"
#include "chrome/browser/ui/webui/side_panel/archive/archive_side_panel_ui.h"
#include "chrome/browser/ui/webui/top_chrome/top_chrome_web_ui_controller.h"
#include "chrome/browser/ui/webui/webui_embedding_context.h"
#include "chrome/browser/wacz_replay/replay_opener.h"
#include "chrome/browser/wacz_replay/replay_partition.h"
#include "chrome/browser/warc_signins.h"
#include "chrome/browser/warc_url_list.h"
#include "chrome/common/chrome_isolated_world_ids.h"
#include "chrome/common/chrome_paths.h"
#include "chrome/grit/generated_resources.h"
#include "components/tabs/public/tab_interface.h"
#include "components/warc/cdxj.h"
#include "components/warc/wacz_collection.h"
#include "content/public/browser/navigation_controller.h"
#include "content/public/browser/navigation_handle.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/visibility.h"
#include "content/public/browser/web_contents.h"
#include "content/public/browser/web_contents_observer.h"
#include "content/public/browser/web_ui.h"
#include "content/public/common/referrer.h"
#include "net/base/net_errors.h"
#include "ui/base/base_window.h"
#include "ui/base/l10n/l10n_util.h"
#include "ui/base/page_transition_types.h"
#include "ui/shell_dialogs/selected_file_info.h"
#include "url/origin.h"

namespace {

using archive_side_panel::mojom::AgentEvent;
using archive_side_panel::mojom::AgentEventKind;
using archive_side_panel::mojom::Arrival;
using archive_side_panel::mojom::CaptureState;
using archive_side_panel::mojom::CaptureStatus;
using archive_side_panel::mojom::CaptureStatusPtr;
using archive_side_panel::mojom::Exchange;
using archive_side_panel::mojom::ExchangePtr;
using archive_side_panel::mojom::MissReason;
using archive_side_panel::mojom::VisitedPage;
using archive_side_panel::mojom::VisitedPagePtr;

// Where the dialog asking which archive to open starts: wherever the last one
// was chosen from, or else where a tab's capture is written when nothing says
// otherwise, which is where its WACZ ends up.
base::FilePath& LastArchiveDirectory() {
  static base::NoDestructor<base::FilePath> directory;
  return *directory;
}

base::FilePath ArchiveDialogDirectory() {
  if (!LastArchiveDirectory().empty()) {
    return LastArchiveDirectory();
  }
  base::FilePath downloads;
  if (base::PathService::Get(chrome::DIR_DEFAULT_DOWNLOADS, &downloads)) {
    return downloads.AppendASCII("WARC");
  }
  return base::FilePath();
}

WarcTabCapture* CaptureOf(content::WebContents* contents) {
  return contents ? WarcTabCapture::FromWebContents(contents) : nullptr;
}

double ToMs(base::Time time) {
  return time.is_null() ? 0 : time.InMillisecondsFSinceUnixEpoch();
}

CaptureStatusPtr CaptureStatusOf(WarcTabCapture* capture) {
  CaptureStatusPtr status = CaptureStatus::New();
  if (!capture) {
    status->state = CaptureState::kNotArchiving;
    return status;
  }
  status->state = capture->finishing()  ? CaptureState::kFinishing
                  : !capture->started() ? CaptureState::kStarting
                  : capture->paused()   ? CaptureState::kPaused
                                        : CaptureState::kArchiving;
  status->capture_number = capture->serial();
  status->directory = capture->directory().AsUTF8Unsafe();
  status->name = capture->name();
  status->visits_done = base::saturated_cast<uint32_t>(capture->visits_done());
  status->visit_total = base::saturated_cast<uint32_t>(capture->visit_total());
  status->visiting = capture->visiting().spec();
  status->signed_in = capture->signed_in();
  status->exchange_count =
      base::saturated_cast<uint32_t>(capture->exchange_count());
  status->body_bytes = static_cast<double>(capture->body_bytes());
  status->whole_files_pending =
      base::saturated_cast<uint32_t>(capture->whole_files_pending());
  return status;
}

// A replay tab's status. `log` is null for one that has asked for nothing yet.
CaptureStatusPtr ReplayStatusOf(ReplayLog* log) {
  CaptureStatusPtr status = CaptureStatus::New();
  status->state = CaptureState::kReplaying;
  if (!log) {
    return status;
  }
  status->capture_number = log->serial();
  status->directory = log->archive().AsUTF8Unsafe();
  status->exchange_count = base::saturated_cast<uint32_t>(log->request_count());
  status->body_bytes = static_cast<double>(log->body_bytes());
  status->missing_count = base::saturated_cast<uint32_t>(log->missing_count());
  status->moment_ms = ToMs(log->moment());
  return status;
}

ExchangePtr ToMojom(const WarcTabCapture::Exchange& exchange, size_t index) {
  ExchangePtr result = Exchange::New();
  result->index = base::saturated_cast<uint32_t>(index);
  result->url = exchange.url.spec();
  result->method = exchange.method;
  result->status_code = exchange.status_code;
  result->mime_type = exchange.mime_type;
  result->body_bytes = static_cast<double>(exchange.body_bytes);
  result->truncated = exchange.truncated;
  result->time_ms = ToMs(exchange.time);
  result->browsing_context = exchange.browsing_context;
  return result;
}

MissReason ToMojom(warc::MissReason reason) {
  switch (reason) {
    case warc::MissReason::kUnknown:
      return MissReason::kUnknown;
    case warc::MissReason::kHostNotCaptured:
      return MissReason::kHostNotCaptured;
    case warc::MissReason::kPathNotCaptured:
      return MissReason::kPathNotCaptured;
    case warc::MissReason::kOtherQuery:
      return MissReason::kOtherQuery;
    case warc::MissReason::kOtherMethod:
      return MissReason::kOtherMethod;
    case warc::MissReason::kRangeNotHeld:
      return MissReason::kRangeNotHeld;
    case warc::MissReason::kUnreadable:
      return MissReason::kUnreadable;
  }
  return MissReason::kUnknown;
}

ExchangePtr ToMojom(const warc::ReplayOutcome& request, size_t index) {
  ExchangePtr result = Exchange::New();
  result->index = base::saturated_cast<uint32_t>(index);
  result->url = request.url.spec();
  result->method = request.method;
  result->status_code = request.status_code;
  result->mime_type = request.mime_type;
  result->body_bytes = static_cast<double>(request.body_bytes);
  result->time_ms = ToMs(request.time);
  result->missing = request.missing;
  if (request.missing) {
    result->miss_reason = ToMojom(request.miss.reason);
    result->nearest_url = request.miss.url;
    result->nearest_method = request.miss.method;
    result->nearest_captured_ms =
        ToMs(warc::ParseIndexTimestamp(request.miss.timestamp));
  }
  if (request.net_error != net::OK) {
    result->error = net::ErrorToShortString(request.net_error);
  }
  result->destination = request.destination;
  if (!request.captured_url.is_empty()) {
    result->captured_url = request.captured_url.spec();
  }
  result->captured_ms = ToMs(request.captured);
  return result;
}

Arrival ArrivalOf(ui::PageTransition transition) {
  // The qualifiers first: going back to a typed page is going back, and a
  // page that sent the tab on did so however the tab came to it.
  if (transition & ui::PAGE_TRANSITION_FORWARD_BACK) {
    return Arrival::kBackForward;
  }
  if (transition & ui::PAGE_TRANSITION_CLIENT_REDIRECT) {
    return Arrival::kRedirect;
  }
  if (transition & ui::PAGE_TRANSITION_FROM_ADDRESS_BAR) {
    return Arrival::kTyped;
  }
  switch (ui::PageTransitionStripQualifier(transition)) {
    case ui::PAGE_TRANSITION_TYPED:
    case ui::PAGE_TRANSITION_GENERATED:
    case ui::PAGE_TRANSITION_KEYWORD:
      return Arrival::kTyped;
    case ui::PAGE_TRANSITION_LINK:
      return Arrival::kLink;
    case ui::PAGE_TRANSITION_FORM_SUBMIT:
      return Arrival::kForm;
    case ui::PAGE_TRANSITION_RELOAD:
      return Arrival::kReload;
    case ui::PAGE_TRANSITION_AUTO_BOOKMARK:
      return Arrival::kBookmark;
    // What a tab that starts archiving, or replaying, loads first.
    case ui::PAGE_TRANSITION_AUTO_TOPLEVEL:
      return Arrival::kStart;
    default:
      return Arrival::kOther;
  }
}

VisitedPagePtr ToMojom(const TabPageLog::Page& page) {
  VisitedPagePtr result = VisitedPage::New();
  result->number = base::saturated_cast<uint32_t>(page.number);
  result->url = page.url.spec();
  result->title = base::UTF16ToUTF8(page.title);
  result->start_ms = ToMs(page.start);
  result->committed_ms = ToMs(page.committed);
  for (const GURL& address : page.addresses) {
    result->addresses.push_back(address.spec());
  }
  result->arrival = ArrivalOf(page.transition);
  result->error_page = page.error_page;
  return result;
}

std::vector<VisitedPagePtr> PagesOf(content::WebContents* contents) {
  std::vector<VisitedPagePtr> pages;
  if (TabPageLog* log =
          contents ? TabPageLog::FromWebContents(contents) : nullptr) {
    for (const TabPageLog::Page& page : log->pages()) {
      pages.push_back(ToMojom(page));
    }
  }
  return pages;
}

}  // namespace

// Opens, in a replay tab, a page a site reached within a document, as the
// capture reached it: loads the document, and once it has loaded -- and any
// reload it does of itself is done -- changes the address within it, as the
// site's own links do, by the history API a site that runs as one document
// listens to. The site then asks the archive for what the page needs, as it
// did when it was captured, with the code it ran then.
//
// A page reached within a document has a document of its own in the archive
// too, fetched on its own while it was captured. But a site may answer that
// fetch with other code than the session ran -- YouTube with another build
// of its player -- which then asks for what the session never loaded.
class ArchivePageHandler::InPlaceOpener : public content::WebContentsObserver {
 public:
  // Changes the address within the document as the site's own links do.
  //
  // Most sites that run as one document follow the history API: an address
  // pushed, and a popstate, is a page to show. YouTube does not, for an entry
  // it did not make -- it loads the address afresh, as a document -- so it is
  // asked as its own links ask it, with the navigation event its app listens
  // for, naming the page as its links name it: a video, a Short, a search,
  // or for anything else the address alone.
  static constexpr char kChangeAddressScript[] = R"((address) => {
    const target = new URL(address, location.href);
    const app = document.querySelector('ytd-app');
    if (app && /(^|\.)youtube\.com$/.test(location.hostname)) {
      const meta = {url: target.pathname + target.search};
      const endpoint = {commandMetadata: {webCommandMetadata: meta}};
      const video = target.searchParams.get('v');
      const short = target.pathname.match(/^\/shorts\/([^/?#]+)/);
      if (target.pathname === '/watch' && video) {
        meta.webPageType = 'WEB_PAGE_TYPE_WATCH';
        meta.rootVe = 3832;
        endpoint.watchEndpoint = {videoId: video};
      } else if (short) {
        meta.webPageType = 'WEB_PAGE_TYPE_SHORTS';
        meta.rootVe = 37414;
        endpoint.reelWatchEndpoint = {videoId: short[1]};
      } else if (target.pathname === '/results') {
        meta.webPageType = 'WEB_PAGE_TYPE_SEARCH';
        meta.rootVe = 4724;
        endpoint.searchEndpoint = {
          query: target.searchParams.get('search_query') || '',
        };
      }
      app.dispatchEvent(new CustomEvent(
          'yt-navigate', {bubbles: true, composed: true, detail: {endpoint}}));
      return;
    }
    history.pushState({}, '', target.href);
    dispatchEvent(new PopStateEvent('popstate', {state: {}}));
  })";

  // How long the document has to be still before the address is changed, and
  // how long it may take to load before it is changed anyway.
  static constexpr base::TimeDelta kSettle = base::Milliseconds(1500);
  static constexpr base::TimeDelta kGiveUp = base::Seconds(20);

  InPlaceOpener(content::WebContents* contents,
                const GURL& document,
                const GURL& page)
      : content::WebContentsObserver(contents), page_(page) {
    contents->GetController().LoadURL(document, content::Referrer(),
                                      ui::PAGE_TRANSITION_TYPED, std::string());
    give_up_.Start(
        FROM_HERE, kGiveUp,
        base::BindOnce(&InPlaceOpener::ChangeAddress, base::Unretained(this)));
  }

 private:
  // content::WebContentsObserver:
  void DidStartNavigation(content::NavigationHandle* handle) override {
    // The document reloading itself -- YouTube does, to render in the theme
    // the browser prefers: wait for that one.
    if (handle->IsInPrimaryMainFrame() && !handle->IsSameDocument()) {
      settle_.Stop();
    }
  }

  void DidStopLoading() override {
    if (done_) {
      return;
    }
    settle_.Start(
        FROM_HERE, kSettle,
        base::BindOnce(&InPlaceOpener::ChangeAddress, base::Unretained(this)));
  }

  void ChangeAddress() {
    if (done_ || !web_contents()) {
      return;
    }
    done_ = true;
    settle_.Stop();
    give_up_.Stop();
    content::RenderFrameHost* frame = web_contents()->GetPrimaryMainFrame();
    if (!frame || !frame->IsRenderFrameLive()) {
      return;
    }
    const std::string address = base::WriteJson(base::Value(page_.spec()))
                                    .value_or(std::string("\"\""));
    frame->ExecuteJavaScriptInIsolatedWorld(
        base::UTF8ToUTF16(
            base::StrCat({"(", kChangeAddressScript, ")(", address, ")"})),
        base::NullCallback(), ISOLATED_WORLD_ID_CHROME_INTERNAL);
  }

  const GURL page_;
  bool done_ = false;
  base::OneShotTimer settle_;
  base::OneShotTimer give_up_;
};

ArchivePageHandler::ArchivePageHandler(
    mojo::PendingReceiver<archive_side_panel::mojom::PageHandler> receiver,
    mojo::PendingRemote<archive_side_panel::mojom::Page> page,
    ArchiveSidePanelUI& panel_ui,
    content::WebUI& web_ui)
    : receiver_(this, std::move(receiver)),
      page_(std::move(page)),
      panel_ui_(panel_ui),
      web_ui_(web_ui) {
  WarcTabCapture::AddObserver(this);
  ReplayLog::AddObserver(this);
  TabPageLog::AddObserver(this);
  if (tabs::TabInterface* tab = GetTab()) {
    will_discard_contents_subscription_ = tab->RegisterWillDiscardContents(
        base::BindRepeating(&ArchivePageHandler::OnTabWillDiscardContents,
                            base::Unretained(this)));
  }
}

ArchivePageHandler::~ArchivePageHandler() {
  TabPageLog::RemoveObserver(this);
  ReplayLog::RemoveObserver(this);
  WarcTabCapture::RemoveObserver(this);
  // A dialog still showing must not call back into a panel that has closed.
  if (select_file_dialog_) {
    select_file_dialog_->ListenerDestroyed();
  }
}

void ArchivePageHandler::ShowUI() {
  if (auto embedder = panel_ui_->embedder()) {
    embedder->ShowUI();
  }
}

void ArchivePageHandler::GetCapture(GetCaptureCallback callback) {
  content::WebContents* contents = GetTabContents();
  std::vector<ExchangePtr> exchanges;
  if (contents && wacz_replay::IsReplayTab(contents)) {
    if (ReplayLog* log = ReplayLog::FromWebContents(contents)) {
      size_t index = log->request_count() - log->requests().size();
      for (const warc::ReplayOutcome& request : log->requests()) {
        exchanges.push_back(ToMojom(request, ++index));
      }
    }
    std::move(callback).Run(StatusOf(contents), std::move(exchanges),
                            PagesOf(contents));
    return;
  }
  WarcTabCapture* capture = CaptureOf(contents);
  if (capture) {
    RememberDirectory(capture);
    // The kept exchanges are the most recent; the first of them is numbered
    // after those no longer kept.
    size_t index = capture->exchange_count() - capture->exchanges().size();
    for (const WarcTabCapture::Exchange& exchange : capture->exchanges()) {
      exchanges.push_back(ToMojom(exchange, ++index));
    }
  }
  std::move(callback).Run(StatusOf(contents), std::move(exchanges),
                          PagesOf(contents));
}

void ArchivePageHandler::StartArchiving(const std::string& name,
                                        bool signed_in) {
  tabs::TabInterface* tab = GetTab();
  content::WebContents* contents = GetTabContents();
  // A replay tab is answered out of an archive, and archiving it would mean
  // starting it over on the web.
  if (!contents || WarcTabCapture::IsCapturing(contents) ||
      wacz_replay::IsReplayTab(contents)) {
    return;
  }
  BrowserWindowInterface* window = tab->GetBrowserWindowInterface();
  TabStripModel* tab_strip = window ? window->GetTabStripModel() : nullptr;
  if (!tab_strip || tab_strip->GetIndexOfTab(tab) == TabStripModel::kNoTab) {
    return;
  }
  // As "Archive tab" does: the tab is replaced where it stands by one that
  // starts from nothing, and the contents it showed go.
  std::unique_ptr<content::WebContents> archived =
      WarcTabCapture::StartInEmptyState(contents, signed_in);
  // Named as it starts, as the person was asked to.
  if (WarcTabCapture* capture =
          WarcTabCapture::FromWebContents(archived.get())) {
    capture->SetName(name);
  }
  tab_strip->DiscardWebContents(contents, std::move(archived));
}

void ArchivePageHandler::ArchiveUrls(const std::string& name,
                                     const std::string& urls,
                                     bool signed_in,
                                     ArchiveUrlsCallback callback) {
  std::vector<GURL> parsed = warc_url_list::Parse(urls);
  const size_t found = parsed.size();
  if (parsed.empty() || !ArchiveUrlsInTab(name, std::move(parsed), signed_in)) {
    std::move(callback).Run(0);
    return;
  }
  std::move(callback).Run(base::saturated_cast<uint32_t>(found));
}

void ArchivePageHandler::GetSignInSites(GetSignInSitesCallback callback) {
  warc_signins::ListSites(
      Profile::FromWebUI(&*web_ui_),
      base::BindOnce(
          [](GetSignInSitesCallback callback, std::vector<std::string> sites) {
            std::move(callback).Run(sites);
          },
          std::move(callback)));
}

void ArchivePageHandler::OpenSignInTab(const std::string& url,
                                       OpenSignInTabCallback callback) {
  const std::vector<GURL> parsed = warc_url_list::Parse(url);
  content::WebContents* contents = GetTabContents();
  tabs::TabInterface* tab = GetTab();
  BrowserWindowInterface* window =
      tab ? tab->GetBrowserWindowInterface() : nullptr;
  TabStripModel* tab_strip = window ? window->GetTabStripModel() : nullptr;
  if (parsed.empty() || !contents || !tab_strip) {
    std::move(callback).Run(false);
    return;
  }
  const int index = tab_strip->GetIndexOfTab(tab);
  tab_strip->AddWebContents(warc_signins::MakeTab(contents, parsed.front()),
                            index == TabStripModel::kNoTab ? -1 : index + 1,
                            ui::PAGE_TRANSITION_TYPED, AddTabTypes::ADD_ACTIVE);
  std::move(callback).Run(true);
}

void ArchivePageHandler::ClearSignIns(ClearSignInsCallback callback) {
  warc_signins::Clear(Profile::FromWebUI(&*web_ui_), std::move(callback));
}

bool ArchivePageHandler::ArchiveUrlsInTab(const std::string& name,
                                          std::vector<GURL> urls,
                                          bool signed_in) {
  content::WebContents* contents = GetTabContents();
  if (!contents || urls.empty() || wacz_replay::IsReplayTab(contents)) {
    return false;
  }
  if (WarcTabCapture* capture = CaptureOf(contents)) {
    capture->Visit(std::move(urls));
    return true;
  }
  tabs::TabInterface* tab = GetTab();
  BrowserWindowInterface* window = tab->GetBrowserWindowInterface();
  TabStripModel* tab_strip = window ? window->GetTabStripModel() : nullptr;
  if (!tab_strip || tab_strip->GetIndexOfTab(tab) == TabStripModel::kNoTab) {
    return false;
  }
  std::unique_ptr<content::WebContents> archived =
      WarcTabCapture::StartVisiting(contents, std::move(urls), signed_in);
  WarcTabCapture::FromWebContents(archived.get())->SetName(name);
  tab_strip->DiscardWebContents(contents, std::move(archived));
  return true;
}

std::string ArchivePageHandler::ArchiveUrlsForAgent(
    const base::DictValue& params) {
  base::DictValue result;
  base::ListValue visiting;
  base::ListValue refused;
  std::vector<GURL> urls;
  const auto refuse = [&](const std::string& url, std::string_view why) {
    refused.Append(base::DictValue().Set("url", url).Set("why", why));
  };
  if (const base::ListValue* asked = params.FindList("urls")) {
    for (const base::Value& value : *asked) {
      if (!value.is_string()) {
        continue;
      }
      const std::vector<GURL> parsed = warc_url_list::Parse(value.GetString());
      if (parsed.size() != 1) {
        refuse(value.GetString(), "not one web address");
        continue;
      }
      // Only what the person wrote: nothing a page, or anything else the
      // tools return, put in front of the model.
      if (std::ranges::none_of(agent_allowed_urls_, [&](const GURL& allowed) {
            return warc_url_list::SameAddress(allowed, parsed.front());
          })) {
        refuse(value.GetString(),
               "not an address the user wrote in their messages to you");
        continue;
      }
      if (std::ranges::any_of(urls, [&](const GURL& held) {
            return warc_url_list::SameAddress(held, parsed.front());
          })) {
        continue;
      }
      urls.push_back(parsed.front());
      visiting.Append(parsed.front().spec());
    }
  }
  result.Set("refused", std::move(refused));
  if (urls.empty()) {
    result.Set("error",
               "Nothing to archive: none of the addresses is one the user "
               "wrote. Only addresses in the user's own messages can be "
               "archived.");
    return base::WriteJson(result).value_or("{}");
  }

  content::WebContents* contents = GetTabContents();
  if (contents && wacz_replay::IsReplayTab(contents)) {
    result.Set("error",
               "This tab is replaying an archive, and cannot archive the web "
               "until the user chooses Go live, or asks in a tab of its own.");
    return base::WriteJson(result).value_or("{}");
  }
  const bool adding = contents && CaptureOf(contents);
  std::string name;
  if (!adding) {
    const std::string* asked_name = params.FindString("name");
    base::Time::Exploded now;
    base::Time::Now().LocalExplode(&now);
    name = asked_name && !asked_name->empty()
               ? *asked_name
               : l10n_util::GetStringFUTF8(
                     IDS_ARCHIVE_SIDE_PANEL_DEFAULT_NAME,
                     base::UTF8ToUTF16(base::StringPrintf(
                         "%04d-%02d-%02d %02d:%02d", now.year, now.month,
                         now.day_of_month, now.hour, now.minute)));
  }
  const bool signed_in =
      !adding && params.FindBool("signed_in").value_or(false);
  if (!ArchiveUrlsInTab(name, std::move(urls), signed_in)) {
    result.Set("error", "The tab cannot be archived.");
    return base::WriteJson(result).value_or("{}");
  }
  if (adding) {
    result.Set("added_to", "the archive the tab is already making");
    result.Set("signed_in", CaptureOf(GetTabContents())->signed_in());
  } else {
    result.Set("started", base::DictValue()
                              .Set("archive_name", name)
                              .Set("signed_in", signed_in));
  }
  result.Set("visiting", std::move(visiting));
  result.Set("note",
             adding ? "Each page takes about 10 to 30 seconds to visit. "
                      "tab_status shows how far the visit has got."
                    : "Each page takes about 10 to 30 seconds to visit. Once "
                      "the last is visited, the archive is stopped and saved. "
                      "tab_status shows how far the visit has got.");
  return base::WriteJson(result).value_or("{}");
}

void ArchivePageHandler::ScrollPageForAgent(
    base::OnceCallback<void(std::string)> answer) {
  content::WebContents* contents = GetTabContents();
  base::DictValue result;
  if (!contents) {
    result.Set("error", "The panel has no tab.");
  } else if (page_scroller_) {
    result.Set("error", "The page is being scrolled already.");
  } else if (WarcTabCapture* capture = CaptureOf(contents);
             capture && capture->visiting_list()) {
    result.Set("error",
               "The tab is visiting a list of pages, and scrolls each of "
               "them itself.");
  }
  if (!result.empty()) {
    std::move(answer).Run(base::WriteJson(result).value_or("{}"));
    return;
  }
  page_scroller_ = std::make_unique<PageScroller>(
      contents, base::BindOnce(&ArchivePageHandler::OnAgentScrolled,
                               weak_factory_.GetWeakPtr(), std::move(answer),
                               RequestCount()));
  page_scroller_->Start();
}

void ArchivePageHandler::OnAgentScrolled(
    base::OnceCallback<void(std::string)> answer,
    size_t requests_before,
    PageScroller::Result result) {
  page_scroller_.reset();
  const size_t requests_after = RequestCount();
  base::DictValue answered;
  answered.Set("screens_scrolled", result.screens);
  answered.Set("reached_end", result.reached_end);
  answered.Set("new_requests",
               base::checked_cast<int>(requests_after >= requests_before
                                           ? requests_after - requests_before
                                           : 0));
  answered.Set("note",
               "The page was scrolled back to the top. Requests made while "
               "scrolling are in list_requests.");
  std::move(answer).Run(base::WriteJson(answered).value_or("{}"));
}

size_t ArchivePageHandler::RequestCount() {
  content::WebContents* contents = GetTabContents();
  if (WarcTabCapture* capture = CaptureOf(contents)) {
    return capture->exchange_count();
  }
  if (ReplayLog* log =
          contents ? ReplayLog::FromWebContents(contents) : nullptr) {
    return log->request_count();
  }
  return 0;
}

void ArchivePageHandler::GetArchivedPages(GetArchivedPagesCallback callback) {
  content::WebContents* contents = GetTabContents();
  ReplayLog* log = contents && wacz_replay::IsReplayTab(contents)
                       ? ReplayLog::FromWebContents(contents)
                       : nullptr;
  if (!log) {
    std::move(callback).Run({});
    return;
  }
  // Read off this thread: the list is in the archive, which is on disk.
  base::ThreadPool::PostTaskAndReplyWithResult(
      FROM_HERE, {base::MayBlock(), base::TaskPriority::USER_VISIBLE},
      base::BindOnce(
          [](const base::FilePath& archive) {
            std::optional<warc::WaczCollection> collection =
                warc::WaczCollection::Open(base::File(
                    archive, base::File::FLAG_OPEN | base::File::FLAG_READ));
            return collection ? collection->PagesWithDocuments()
                              : std::vector<warc::PageEntry>();
          },
          log->archive()),
      base::BindOnce(
          [](GetArchivedPagesCallback callback,
             std::vector<warc::PageEntry> entries) {
            std::vector<archive_side_panel::mojom::ArchivedPagePtr> pages;
            for (const warc::PageEntry& entry : entries) {
              base::Time captured;
              if (!base::Time::FromUTCString(entry.timestamp.c_str(),
                                             &captured)) {
                captured = base::Time();
              }
              pages.push_back(archive_side_panel::mojom::ArchivedPage::New(
                  entry.url, entry.title, ToMs(captured), entry.document_url,
                  entry.color_scheme));
            }
            std::move(callback).Run(std::move(pages));
          },
          std::move(callback)));
}

void ArchivePageHandler::OpenArchivedPage(const std::string& url,
                                          const std::string& document_url,
                                          const std::string& color_scheme) {
  content::WebContents* contents = GetTabContents();
  const GURL page(url);
  const GURL document(document_url);
  // A replay tab is answered from its archive alone, and goes nowhere else.
  if (!contents || !wacz_replay::IsReplayTab(contents) ||
      !page.SchemeIsHTTPOrHTTPS()) {
    return;
  }
  // As it was captured, where the archive says how.
  if (color_scheme == "dark" || color_scheme == "light") {
    wacz_replay::SetCapturedColorScheme(contents, color_scheme == "dark");
  }
  in_place_opener_.reset();
  if (document.SchemeIsHTTPOrHTTPS() && document != page &&
      url::IsSameOriginWith(document, page)) {
    in_place_opener_ =
        std::make_unique<InPlaceOpener>(contents, document, page);
    return;
  }
  contents->GetController().LoadURL(page, content::Referrer(),
                                    ui::PAGE_TRANSITION_TYPED, std::string());
}

void ArchivePageHandler::StopArchiving() {
  if (content::WebContents* contents = GetTabContents()) {
    WarcTabCapture::Stop(contents);
  }
}

void ArchivePageHandler::SetArchivingPaused(bool paused) {
  if (WarcTabCapture* capture = CaptureOf(GetTabContents())) {
    capture->SetPaused(paused);
  }
}

void ArchivePageHandler::SetArchiveName(const std::string& name) {
  content::WebContents* contents = GetTabContents();
  if (!contents || wacz_replay::IsReplayTab(contents)) {
    return;
  }
  if (WarcTabCapture* capture = CaptureOf(contents)) {
    capture->SetName(name);
    return;
  }
  // Nothing to name: the tab has not archived anything.
  if (last_directory_.empty()) {
    return;
  }
  // The capture this panel showed is over: rename what it was saved as, or
  // once it has been saved, or its last renaming is done.
  name_ = std::string(base::TrimWhitespaceASCII(name, base::TRIM_ALL));
  if (last_wacz_.empty()) {
    pending_name_ = name_;
  } else {
    WarcTabCapture::RenameSaved(last_directory_, last_wacz_, name_);
    last_wacz_.clear();
  }
  page_->OnCaptureChanged(StatusOf(contents));
}

void ArchivePageHandler::ShowDirectory() {
  content::WebContents* contents = GetTabContents();
  if (ReplayLog* log =
          contents ? ReplayLog::FromWebContents(contents) : nullptr) {
    platform_util::ShowItemInFolder(Profile::FromWebUI(&*web_ui_),
                                    log->archive());
    return;
  }
  if (WarcTabCapture* capture = CaptureOf(contents)) {
    RememberDirectory(capture);
  }
  if (last_directory_.empty()) {
    return;
  }
  platform_util::OpenItem(Profile::FromWebUI(&*web_ui_), last_directory_,
                          platform_util::OPEN_FOLDER, base::DoNothing());
}

void ArchivePageHandler::OpenArchive() {
  tabs::TabInterface* tab = GetTab();
  BrowserWindowInterface* window =
      tab ? tab->GetBrowserWindowInterface() : nullptr;
  // One dialog at a time.
  if (!window || select_file_dialog_) {
    return;
  }
  select_file_dialog_ = ui::SelectFileDialog::Create(
      this, std::make_unique<ChromeSelectFilePolicy>(GetTabContents()));
  if (!select_file_dialog_) {
    return;
  }
  file_types_ = ui::SelectFileDialog::FileTypeInfo();
  file_types_.extensions = {{FILE_PATH_LITERAL("wacz")}};
  file_types_.extension_description_overrides = {
      l10n_util::GetStringUTF16(IDS_OPEN_WEB_ARCHIVE_FILE_TYPE)};
  file_types_.include_all_files = true;
  select_file_dialog_->SelectFile(
      ui::SelectFileDialog::SELECT_OPEN_FILE,
      l10n_util::GetStringUTF16(IDS_OPEN_WEB_ARCHIVE_DIALOG_TITLE),
      ArchiveDialogDirectory(), &file_types_, 1, FILE_PATH_LITERAL("wacz"),
      window->GetWindow()->GetNativeWindow());
}

void ArchivePageHandler::GoLive() {
  tabs::TabInterface* tab = GetTab();
  content::WebContents* contents = GetTabContents();
  if (!contents || !wacz_replay::IsReplayTab(contents)) {
    return;
  }
  BrowserWindowInterface* window = tab->GetBrowserWindowInterface();
  TabStripModel* tab_strip = window ? window->GetTabStripModel() : nullptr;
  if (!tab_strip || tab_strip->GetIndexOfTab(tab) == TabStripModel::kNoTab) {
    return;
  }
  // A replay tab keeps its partition wherever it goes, so it cannot be sent
  // to the web; it is replaced where it stands, as starting to archive
  // replaces a tab, by one in the profile's own partition. The replay, and
  // its history, go with the contents it showed.
  const GURL url = contents->GetLastCommittedURL();
  content::WebContents::CreateParams params(contents->GetBrowserContext());
  params.initially_hidden =
      contents->GetVisibility() == content::Visibility::HIDDEN;
  std::unique_ptr<content::WebContents> live =
      content::WebContents::Create(params);
  if (url.SchemeIsHTTPOrHTTPS()) {
    live->GetController().LoadURL(url, content::Referrer(),
                                  ui::PAGE_TRANSITION_AUTO_TOPLEVEL,
                                  std::string());
  }
  tab_strip->DiscardWebContents(contents, std::move(live));
}

void ArchivePageHandler::FileSelected(const ui::SelectedFileInfo& file,
                                      int index) {
  // Let go of the dialog only once this returns: what it passed is its own.
  scoped_refptr<ui::SelectFileDialog> dialog = std::move(select_file_dialog_);
  LastArchiveDirectory() = file.local_path.DirName();
  tabs::TabInterface* tab = GetTab();
  if (BrowserWindowInterface* window =
          tab ? tab->GetBrowserWindowInterface() : nullptr) {
    wacz_replay::OpenArchiveIn(window, file.local_path);
  }
}

void ArchivePageHandler::FileSelectionCanceled() {
  select_file_dialog_.reset();
}

void ArchivePageHandler::AskAgent(const std::string& question) {
  for (GURL& url : warc_url_list::Parse(question)) {
    agent_allowed_urls_.push_back(std::move(url));
  }
  if (!agent_) {
    agent_ = std::make_unique<archive_agent::ArchiveAgent>(*this);
  }
  agent_->Ask(question);
}

void ArchivePageHandler::StopAgent() {
  if (agent_) {
    agent_->Stop();
  }
}

void ArchivePageHandler::OnAgentText(const std::string& text) {
  page_->OnAgentEvent(AgentEvent::New(AgentEventKind::kText, text));
}

void ArchivePageHandler::OnAgentToolCall(const std::string& tool,
                                         const std::string& arguments) {
  page_->OnAgentEvent(
      AgentEvent::New(AgentEventKind::kToolCall,
                      arguments == "{}" ? tool : tool + " " + arguments));
}

void ArchivePageHandler::OnAgentIdle() {
  page_->OnAgentEvent(AgentEvent::New(AgentEventKind::kIdle, std::string()));
}

void ArchivePageHandler::OnAgentError(const std::string& message) {
  page_->OnAgentEvent(AgentEvent::New(AgentEventKind::kError, message));
}

void ArchivePageHandler::AnswerQuery(
    const std::string& tool,
    const base::DictValue& params,
    base::OnceCallback<void(std::string)> answer) {
  if (tool == kSearchArchiveTool) {
    SearchArchive(GetTabContents(), params, std::move(answer));
    return;
  }
  if (tool == archive_agent::kArchiveUrlsTool) {
    std::move(answer).Run(ArchiveUrlsForAgent(params));
    return;
  }
  if (tool == archive_agent::kScrollPageTool) {
    ScrollPageForAgent(std::move(answer));
    return;
  }
  std::move(answer).Run(AnswerArchiveQuery(GetTabContents(), tool, params));
}

void ArchivePageHandler::OnCaptureChanged(content::WebContents* web_contents) {
  if (web_contents != GetTabContents()) {
    return;
  }
  if (WarcTabCapture* capture = CaptureOf(web_contents)) {
    RememberDirectory(capture);
  }
  page_->OnCaptureChanged(StatusOf(web_contents));
}

void ArchivePageHandler::OnExchangeRecorded(
    content::WebContents* web_contents,
    const WarcTabCapture::Exchange& exchange) {
  if (web_contents != GetTabContents()) {
    return;
  }
  // Reported once counted, so the count is this exchange's number.
  page_->OnExchangeRecorded(
      ToMojom(exchange, CaptureOf(web_contents)->exchange_count()));
}

void ArchivePageHandler::OnCaptureSaved(const base::FilePath& directory,
                                        const base::FilePath& saved_directory,
                                        const base::FilePath& wacz) {
  // Another tab's, or a capture this panel no longer shows.
  if (directory != last_directory_ || CaptureOf(GetTabContents())) {
    return;
  }
  // "Show folder" goes where it went.
  last_directory_ = saved_directory;
  last_wacz_ = wacz;
  if (pending_name_ && !last_wacz_.empty()) {
    WarcTabCapture::RenameSaved(last_directory_, last_wacz_, *pending_name_);
    last_wacz_.clear();
  }
  pending_name_.reset();
  page_->OnCaptureChanged(StatusOf(GetTabContents()));
}

void ArchivePageHandler::OnReplayStarted(content::WebContents* web_contents) {
  if (web_contents != GetTabContents()) {
    return;
  }
  page_->OnCaptureChanged(StatusOf(web_contents));
}

void ArchivePageHandler::OnReplayRequest(content::WebContents* web_contents,
                                         const warc::ReplayOutcome& request) {
  if (web_contents != GetTabContents()) {
    return;
  }
  // Reported once counted, so the count is this request's number.
  page_->OnExchangeRecorded(ToMojom(
      request, ReplayLog::FromWebContents(web_contents)->request_count()));
}

void ArchivePageHandler::OnPageLogged(content::WebContents* web_contents,
                                      const TabPageLog::Page& page) {
  if (web_contents != GetTabContents()) {
    return;
  }
  page_->OnPageVisited(ToMojom(page));
}

CaptureStatusPtr ArchivePageHandler::StatusOf(content::WebContents* contents) {
  if (contents && wacz_replay::IsReplayTab(contents)) {
    return ReplayStatusOf(ReplayLog::FromWebContents(contents));
  }
  CaptureStatusPtr status = CaptureStatusOf(CaptureOf(contents));
  if (status->state == CaptureState::kNotArchiving) {
    status->sign_in_tab = warc_signins::IsSignInTab(contents);
    status->directory = last_directory_.AsUTF8Unsafe();
    status->name = pending_name_.value_or(name_);
  }
  return status;
}

tabs::TabInterface* ArchivePageHandler::GetTab() {
  return webui::GetTabInterface(web_ui_->GetWebContents());
}

content::WebContents* ArchivePageHandler::GetTabContents() {
  tabs::TabInterface* tab = GetTab();
  return tab ? tab->GetContents() : nullptr;
}

void ArchivePageHandler::OnTabWillDiscardContents(
    tabs::TabInterface* tab,
    content::WebContents* old_contents,
    content::WebContents* new_contents) {
  // The capture a tab starts belongs to the contents it is about to show, so
  // this is the first the page can hear of it.
  if (WarcTabCapture* capture = CaptureOf(new_contents)) {
    RememberDirectory(capture);
  }
  page_->OnCaptureChanged(StatusOf(new_contents));
}

void ArchivePageHandler::RememberDirectory(WarcTabCapture* capture) {
  if (!capture->directory().empty() &&
      capture->directory() != last_directory_) {
    // A new capture: what was known of the last one's saving is not this
    // one's.
    last_directory_ = capture->directory();
    last_wacz_.clear();
    pending_name_.reset();
  }
  name_ = capture->name();
}
