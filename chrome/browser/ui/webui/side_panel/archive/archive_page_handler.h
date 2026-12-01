// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_UI_WEBUI_SIDE_PANEL_ARCHIVE_ARCHIVE_PAGE_HANDLER_H_
#define CHROME_BROWSER_UI_WEBUI_SIDE_PANEL_ARCHIVE_ARCHIVE_PAGE_HANDLER_H_

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/callback_list.h"
#include "base/files/file_path.h"
#include "base/memory/raw_ref.h"
#include "base/memory/scoped_refptr.h"
#include "base/memory/weak_ptr.h"
#include "chrome/browser/archive_agent/archive_agent.h"
#include "chrome/browser/tab_page_log.h"
#include "chrome/browser/ui/webui/side_panel/archive/archive.mojom.h"
#include "chrome/browser/wacz_replay/replay_log.h"
#include "chrome/browser/warc_page_scroller.h"
#include "chrome/browser/warc_tab_capture.h"
#include "mojo/public/cpp/bindings/pending_receiver.h"
#include "mojo/public/cpp/bindings/pending_remote.h"
#include "mojo/public/cpp/bindings/receiver.h"
#include "mojo/public/cpp/bindings/remote.h"
#include "ui/shell_dialogs/select_file_dialog.h"
#include "url/gurl.h"

class ArchiveSidePanelUI;

namespace content {
class WebContents;
class WebUI;
}  // namespace content

namespace tabs {
class TabInterface;
}  // namespace tabs

// The browser side of the Archive side panel. Speaks for the tab the panel
// belongs to: reports that tab's capture to the page, and starts and stops it
// on the page's behalf.
// Shows the panel's tab: what its capture writes, or for a replay tab, what it
// asks its archive for and what the archive answers; and the pages it went to
// meanwhile, which what it loaded is shown under.
class ArchivePageHandler : public archive_side_panel::mojom::PageHandler,
                           public WarcTabCapture::Observer,
                           public ReplayLog::Observer,
                           public TabPageLog::Observer,
                           public archive_agent::ArchiveAgent::Delegate,
                           public ui::SelectFileDialog::Listener {
 public:
  ArchivePageHandler(
      mojo::PendingReceiver<archive_side_panel::mojom::PageHandler> receiver,
      mojo::PendingRemote<archive_side_panel::mojom::Page> page,
      ArchiveSidePanelUI& panel_ui,
      content::WebUI& web_ui);
  ArchivePageHandler(const ArchivePageHandler&) = delete;
  ArchivePageHandler& operator=(const ArchivePageHandler&) = delete;
  ~ArchivePageHandler() override;

  // archive_side_panel::mojom::PageHandler:
  void ShowUI() override;
  void GetCapture(GetCaptureCallback callback) override;
  void StartArchiving(const std::string& name, bool signed_in) override;
  void ArchiveUrls(const std::string& name,
                   const std::string& urls,
                   bool signed_in,
                   ArchiveUrlsCallback callback) override;
  void GetSignInSites(GetSignInSitesCallback callback) override;
  void OpenSignInTab(const std::string& url,
                     OpenSignInTabCallback callback) override;
  void ClearSignIns(ClearSignInsCallback callback) override;
  void StopArchiving() override;
  void SetArchivingPaused(bool paused) override;
  void SetArchiveName(const std::string& name) override;
  void ShowDirectory() override;
  void OpenArchive() override;
  void GoLive() override;
  void GetArchivedPages(GetArchivedPagesCallback callback) override;
  void OpenArchivedPage(const std::string& url,
                        const std::string& document_url,
                        const std::string& color_scheme) override;
  void AskAgent(const std::string& question) override;
  void StopAgent() override;

  // WarcTabCapture::Observer:
  void OnCaptureChanged(content::WebContents* web_contents) override;
  void OnExchangeRecorded(content::WebContents* web_contents,
                          const WarcTabCapture::Exchange& exchange) override;
  void OnCaptureSaved(const base::FilePath& directory,
                      const base::FilePath& saved_directory,
                      const base::FilePath& wacz) override;

  // ReplayLog::Observer:
  void OnReplayStarted(content::WebContents* web_contents) override;
  void OnReplayRequest(content::WebContents* web_contents,
                       const warc::ReplayOutcome& request) override;

  // TabPageLog::Observer:
  void OnPageLogged(content::WebContents* web_contents,
                    const TabPageLog::Page& page) override;

  // archive_agent::ArchiveAgent::Delegate:
  void OnAgentText(const std::string& text) override;
  void OnAgentToolCall(const std::string& tool,
                       const std::string& arguments) override;
  void OnAgentIdle() override;
  void OnAgentError(const std::string& message) override;
  void AnswerQuery(const std::string& tool,
                   const base::DictValue& params,
                   base::OnceCallback<void(std::string)> answer) override;

  // ui::SelectFileDialog::Listener:
  void FileSelected(const ui::SelectedFileInfo& file, int index) override;
  void FileSelectionCanceled() override;

 private:
  // The tab the panel belongs to; null outside one.
  tabs::TabInterface* GetTab();

  // What the tab shows now. A tab that starts archiving is given new
  // contents, so this is asked each time rather than kept.
  content::WebContents* GetTabContents();

  // The status of `contents`: its replay if it is a replay tab, else its
  // capture, if any.
  archive_side_panel::mojom::CaptureStatusPtr StatusOf(
      content::WebContents* contents);

  // The tab is about to show `new_contents` in place of what it shows now.
  void OnTabWillDiscardContents(tabs::TabInterface* tab,
                                content::WebContents* old_contents,
                                content::WebContents* new_contents);

  // Keeps the directory of the capture shown, which outlives the capture: a
  // stopped one still has its archive to show.
  void RememberDirectory(WarcTabCapture* capture);

  // Archives `urls` in the panel's tab: adds them to its capture, or starts
  // one called `name` that visits them and stops. False if the tab cannot be
  // archived: it is replaying, or in no tab strip.
  bool ArchiveUrlsInTab(const std::string& name,
                        std::vector<GURL> urls,
                        bool signed_in);

  // Answers the assistant's archive_urls tool.
  std::string ArchiveUrlsForAgent(const base::DictValue& params);

  // Answers the assistant's scroll_page tool, once the page is read.
  void ScrollPageForAgent(base::OnceCallback<void(std::string)> answer);
  void OnAgentScrolled(base::OnceCallback<void(std::string)> answer,
                       size_t requests_before,
                       PageScroller::Result result);

  // How many requests the tab has made: written, archiving; asked of the
  // archive, replaying.
  size_t RequestCount();

  mojo::Receiver<archive_side_panel::mojom::PageHandler> receiver_;
  mojo::Remote<archive_side_panel::mojom::Page> page_;
  const raw_ref<ArchiveSidePanelUI> panel_ui_;
  const raw_ref<content::WebUI> web_ui_;
  base::CallbackListSubscription will_discard_contents_subscription_;
  base::FilePath last_directory_;

  // What the archive shown is called. While the tab is archiving, its
  // capture's name; once that stops, the name it was saved under, which can
  // still be changed.
  std::string name_;

  // The WACZ the last capture was saved as, once it has been: empty until
  // then, or while it is being renamed.
  base::FilePath last_wacz_;

  // A name given to the last capture while it could not be renamed -- still
  // being saved, or being renamed already -- to give it once it can.
  std::optional<std::string> pending_name_;

  // The assistant, once asked something. It lasts as long as the panel.
  std::unique_ptr<archive_agent::ArchiveAgent> agent_;

  // The web addresses the person has written in what they asked the
  // assistant: the only pages it may archive. What its tools read comes from
  // web pages, and a page that addressed it could otherwise send the browser
  // anywhere.
  std::vector<GURL> agent_allowed_urls_;

  // Reading the tab's page for the assistant, while it is.
  std::unique_ptr<PageScroller> page_scroller_;

  // Opening, in a replay tab, a page the site reached within a document.
  class InPlaceOpener;
  std::unique_ptr<InPlaceOpener> in_place_opener_;

  // The dialog asking which archive to open, while it is showing, and the
  // file types it offers, which must last as long as it does.
  scoped_refptr<ui::SelectFileDialog> select_file_dialog_;
  ui::SelectFileDialog::FileTypeInfo file_types_;

  base::WeakPtrFactory<ArchivePageHandler> weak_factory_{this};
};

#endif  // CHROME_BROWSER_UI_WEBUI_SIDE_PANEL_ARCHIVE_ARCHIVE_PAGE_HANDLER_H_
