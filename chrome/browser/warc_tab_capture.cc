// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/warc_tab_capture.h"

#include <algorithm>
#include <string>
#include <utility>

#include "base/command_line.h"
#include "base/files/file.h"
#include "base/files/file_util.h"
#include "base/functional/bind.h"
#include "base/i18n/file_util_icu.h"
#include "base/logging.h"
#include "base/no_destructor.h"
#include "base/observer_list.h"
#include "base/path_service.h"
#include "base/strings/strcat.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "base/strings/stringprintf.h"
#include "base/task/sequenced_task_runner.h"
#include "base/task/thread_pool.h"
#include "base/time/time.h"
#include "base/unguessable_token.h"
#include "chrome/browser/profiles/profile.h"
#include "chrome/browser/tab_page_log.h"
#include "chrome/browser/warc_page_recorder.h"
#include "chrome/browser/warc_signins.h"
#include "chrome/common/chrome_paths.h"
#include "components/keep_alive_registry/keep_alive_types.h"
#include "components/keep_alive_registry/scoped_keep_alive.h"
#include "components/version_info/version_info.h"
#include "components/warc/wacz_packager.h"
#include "content/public/browser/navigation_controller.h"
#include "content/public/browser/navigation_handle.h"
#include "content/public/browser/network_service_instance.h"
#include "content/public/browser/site_instance.h"
#include "content/public/browser/storage_partition.h"
#include "content/public/browser/storage_partition_config.h"
#include "content/public/browser/visibility.h"
#include "content/public/browser/web_contents.h"
#include "content/public/common/referrer.h"
#include "net/base/isolation_info.h"
#include "net/cookies/site_for_cookies.h"
#include "net/http/http_request_headers.h"
#include "net/traffic_annotation/network_traffic_annotation.h"
#include "services/network/public/cpp/network_switches.h"
#include "services/network/public/cpp/resource_request.h"
#include "services/network/public/cpp/shared_url_loader_factory.h"
#include "services/network/public/cpp/simple_url_loader.h"
#include "services/network/public/mojom/network_service.mojom.h"
#include "ui/base/page_transition_types.h"
#include "url/origin.h"

namespace {

// Named as a --warc-output capture is (see network_service_instance_impl.cc),
// so that a tab's capture and a session's look the same and sort together.
constexpr char kWarcCapturePrefix[] = "chrdl";

// The storage partitions archived tabs start empty in. Each tab gets one of its
// own, named by its capture's id, so two captures share no state either.
constexpr char kCapturePartitionDomain[] = "warc-capture";

// Where captures go when --warc-output did not say: beside the user's
// downloads, which is where a browser puts what it saves for the user.
constexpr char kDefaultCaptureDirectoryName[] = "WARC";

base::ObserverList<WarcTabCapture::Observer>& Observers() {
  static base::NoDestructor<base::ObserverList<WarcTabCapture::Observer>>
      observers;
  return *observers;
}

// What a WACZ's manifest says made it.
std::string Software() {
  return base::StrCat(
      {version_info::GetProductName(), " ", version_info::GetVersionNumber()});
}

// The longest name, in bytes, a capture's directory and WACZ are given: short
// of what any file system allows, with room for a number to tell two apart.
constexpr size_t kMaxNameBytes = 120;

}  // namespace

// static
std::string WarcTabCapture::FileNameForName(const std::string& name) {
  // Dots and spaces off the ends first, as cutting it short may leave more:
  // what is left of them the replacement below would make dashes of.
  constexpr char kEnds[] = ". \t\r\n";
  std::string cut;
  base::TruncateUTF8ToByteSize(
      std::string(base::TrimString(name, kEnds, base::TRIM_ALL)), kMaxNameBytes,
      &cut);
  base::FilePath::StringType file_name =
      base::FilePath::FromUTF8Unsafe(
          base::TrimString(cut, kEnds, base::TRIM_ALL))
          .value();
  if (file_name.empty()) {
    return std::string();
  }
  base::i18n::ReplaceIllegalCharactersInPath(&file_name, '-');
  return base::FilePath(file_name).AsUTF8Unsafe();
}

namespace {

// Renames the capture `directory` for `name`, where it lies, and returns where
// it is now: `directory` itself if there is no name to give it, it has the
// name already, or it cannot be renamed. A name already taken gets a number,
// as a second capture started in the same second does.
//
// Blocking. Run before packaging, once nothing more is written into the
// directory, so that the WACZ is named for the directory as it always is.
base::FilePath RenameForName(const base::FilePath& directory,
                             const std::string& name) {
  const std::string file_name = WarcTabCapture::FileNameForName(name);
  if (file_name.empty() || file_name == directory.BaseName().AsUTF8Unsafe()) {
    return directory;
  }
  const base::FilePath parent = directory.DirName();
  base::FilePath renamed =
      parent.Append(base::FilePath::FromUTF8Unsafe(file_name));
  for (int n = 2; base::PathExists(renamed); ++n) {
    renamed = parent.Append(base::FilePath::FromUTF8Unsafe(
        base::StrCat({file_name, "-", base::NumberToString(n)})));
  }
  if (!base::Move(directory, renamed)) {
    LOG(ERROR) << "WARC tab capture: cannot rename " << directory.value()
               << " to " << renamed.value();
    return directory;
  }
  return renamed;
}

// Where a stopped capture ended up, and what it was packaged as.
struct SavedCapture {
  base::FilePath directory;
  std::optional<base::FilePath> wacz;
};

// Names and packages the capture in `directory` now that its archive is
// closed, and lets the browser go once that is done.
void PackageCapture(base::FilePath directory,
                    std::string name,
                    std::unique_ptr<ScopedKeepAlive> keep_alive) {
  if (directory.empty()) {
    // Stopped before its files were open: there is nothing to package.
    return;
  }
  LOG(WARNING) << "WARC tab capture: finished " << directory.value();
  // On the sequence the capture's page list is written on, so that the last
  // page it was handed is in the list before the list is packaged.
  WarcPageRecorder::FileSequence()->PostTaskAndReplyWithResult(
      FROM_HERE,
      base::BindOnce(
          [](const base::FilePath& directory, const std::string& name,
             const std::string& software) {
            SavedCapture saved;
            saved.directory = RenameForName(directory, name);
            saved.wacz = warc::PackageCapture(saved.directory, software, name);
            return saved;
          },
          directory, std::move(name), Software()),
      base::BindOnce(
          [](const base::FilePath& directory,
             std::unique_ptr<ScopedKeepAlive> keep_alive, SavedCapture saved) {
            if (saved.wacz) {
              LOG(WARNING) << "WARC tab capture: packaged "
                           << saved.wacz->value();
            } else {
              LOG(ERROR) << "WARC tab capture: left unpackaged in "
                         << saved.directory.value();
            }
            for (WarcTabCapture::Observer& observer : Observers()) {
              observer.OnCaptureSaved(directory, saved.directory,
                                      saved.wacz.value_or(base::FilePath()));
            }
          },
          directory, std::move(keep_alive)));
}

// The 14-digit UTC timestamp web archive tooling spells a time with.
std::string CaptureTimestamp() {
  base::Time::Exploded now;
  base::Time::Now().UTCExplode(&now);
  return base::StringPrintf("%04d%02d%02d%02d%02d%02d", now.year, now.month,
                            now.day_of_month, now.hour, now.minute, now.second);
}

}  // namespace

// static
void WarcTabCapture::RenameSaved(const base::FilePath& directory,
                                 const base::FilePath& wacz,
                                 const std::string& name) {
  // On the sequence captures are packaged on, so that one is never renamed
  // while it is still being written.
  WarcPageRecorder::FileSequence()->PostTaskAndReplyWithResult(
      FROM_HERE,
      base::BindOnce(
          [](const base::FilePath& directory, const base::FilePath& wacz,
             const std::string& name) {
            SavedCapture saved;
            saved.directory = directory;
            saved.wacz = wacz;
            if (!warc::RetitleWacz(wacz, name)) {
              LOG(ERROR) << "WARC tab capture: cannot rename " << wacz.value();
              return saved;
            }
            saved.directory = RenameForName(directory, name);
            // Named for its directory, as packaging names it.
            const base::FilePath moved =
                saved.directory.Append(wacz.BaseName());
            const base::FilePath renamed = saved.directory.Append(
                saved.directory.BaseName().AddExtensionASCII("wacz"));
            saved.wacz = moved;
            if (renamed != moved && !base::PathExists(renamed) &&
                base::Move(moved, renamed)) {
              saved.wacz = renamed;
            }
            return saved;
          },
          directory, wacz, name),
      base::BindOnce(
          [](const base::FilePath& directory, SavedCapture saved) {
            for (Observer& observer : Observers()) {
              observer.OnCaptureSaved(directory, saved.directory,
                                      saved.wacz.value_or(base::FilePath()));
            }
          },
          directory));
}

struct WarcTabCapture::OpenedCapture {
  base::FilePath directory;
  std::string stem;
  base::File archive;
  std::string archive_name;
  std::vector<base::File> spills;
};

namespace {

// Makes the capture's directory and opens its archive. Blocking, so it runs on
// the thread pool; `parent` is null when --warc-output did not name a
// directory.
std::optional<WarcTabCapture::OpenedCapture> OpenCapture(
    base::FilePath warc_output) {
  base::FilePath parent;
  if (!warc_output.empty() && base::DirectoryExists(warc_output)) {
    parent = warc_output;
  } else if (base::PathService::Get(chrome::DIR_DEFAULT_DOWNLOADS, &parent)) {
    parent = parent.AppendASCII(kDefaultCaptureDirectoryName);
  } else {
    LOG(ERROR) << "WARC tab capture: no downloads directory to write into.";
    return std::nullopt;
  }

  // Two tabs started in the same second would otherwise share a directory, and
  // with it a page list. The second gets a suffix rather than the first's
  // files.
  const std::string timestamp = CaptureTimestamp();
  const std::string stem = base::StrCat({kWarcCapturePrefix, "-", timestamp});
  base::FilePath directory = parent.AppendASCII(stem);
  for (int n = 2; base::PathExists(directory); ++n) {
    directory =
        parent.AppendASCII(base::StringPrintf("%s-%d", stem.c_str(), n));
  }
  if (!base::CreateDirectory(directory)) {
    LOG(ERROR) << "WARC tab capture: failed creating " << directory.value();
    return std::nullopt;
  }

  WarcTabCapture::OpenedCapture opened;
  opened.directory = directory;
  opened.stem = stem;
  opened.archive_name = base::StrCat({stem, "-00000.warc.gz"});
  const base::FilePath archive_path =
      directory.AppendASCII(opened.archive_name);
  opened.archive = base::File(
      archive_path, base::File::FLAG_CREATE_ALWAYS | base::File::FLAG_WRITE);
  if (!opened.archive.IsValid()) {
    LOG(ERROR) << "WARC tab capture: failed opening " << archive_path.value();
    return std::nullopt;
  }
  // Scratch space for resources too large to assemble in memory, one to a
  // file at a time, as for --warc-output. Deleted on close; nothing in them
  // outlives the capture.
  for (int i = 1; i <= network::mojom::kWarcSpillFiles; ++i) {
    base::File spill(archive_path.AddExtensionASCII(
                         i == 1 ? std::string(".spill")
                                : base::StringPrintf(".spill-%d", i)),
                     base::File::FLAG_CREATE_ALWAYS | base::File::FLAG_READ |
                         base::File::FLAG_WRITE |
                         base::File::FLAG_DELETE_ON_CLOSE);
    if (spill.IsValid()) {
      opened.spills.push_back(std::move(spill));
    }
  }
  return opened;
}

}  // namespace

WarcTabCapture::Exchange::Exchange() = default;
WarcTabCapture::Exchange::Exchange(const Exchange&) = default;
WarcTabCapture::Exchange& WarcTabCapture::Exchange::operator=(const Exchange&) =
    default;
WarcTabCapture::Exchange::~Exchange() = default;

WarcTabCapture::WholeFile::WholeFile() = default;
WarcTabCapture::WholeFile::WholeFile(const WholeFile&) = default;
WarcTabCapture::WholeFile& WarcTabCapture::WholeFile::operator=(
    const WholeFile&) = default;
WarcTabCapture::WholeFile::~WholeFile() = default;

// static
uint64_t WarcTabCapture::MaxWarcBytes(const base::CommandLine& command_line) {
  if (!command_line.HasSwitch(network::switches::kWarcMaxFileSize)) {
    return kDefaultMaxWarcBytes;
  }
  const std::string value =
      command_line.GetSwitchValueASCII(network::switches::kWarcMaxFileSize);
  uint64_t max_bytes = 0;
  if (!base::StringToUint64(value, &max_bytes)) {
    LOG(ERROR) << "WARC tab capture: ignoring --warc-max-file-size: " << value
               << " is not a number of bytes.";
    return kDefaultMaxWarcBytes;
  }
  return max_bytes;
}

WarcTabCapture::WarcTabCapture(content::WebContents* web_contents,
                               const base::UnguessableToken& capture_id)
    : content::WebContentsObserver(web_contents),
      content::WebContentsUserData<WarcTabCapture>(*web_contents),
      capture_id_(capture_id),
      serial_([] {
        static int next_serial = 0;
        return ++next_serial;
      }()),
      keep_alive_(std::make_unique<ScopedKeepAlive>(
          KeepAliveOrigin::WARC_CAPTURE,
          KeepAliveRestartOption::DISABLED)) {}

WarcTabCapture::~WarcTabCapture() = default;

// static
void WarcTabCapture::AddObserver(Observer* observer) {
  Observers().AddObserver(observer);
}

// static
void WarcTabCapture::RemoveObserver(Observer* observer) {
  Observers().RemoveObserver(observer);
}

// static
void WarcTabCapture::NotifyCaptureChanged(content::WebContents* web_contents) {
  for (Observer& observer : Observers()) {
    observer.OnCaptureChanged(web_contents);
  }
}

// static
bool WarcTabCapture::IsCapturing(content::WebContents* web_contents) {
  return FromWebContents(web_contents) != nullptr;
}

// static
void WarcTabCapture::Start(content::WebContents* web_contents,
                           const base::UnguessableToken& capture_id) {
  if (IsCapturing(web_contents)) {
    return;
  }
  CreateForWebContents(web_contents, capture_id);
  WarcTabCapture* capture = FromWebContents(web_contents);
  // So that what the capture holds can be shown page by page.
  TabPageLog::Start(web_contents);
  NotifyCaptureChanged(web_contents);

  base::ThreadPool::PostTaskAndReplyWithResult(
      FROM_HERE, {base::MayBlock(), base::TaskPriority::USER_BLOCKING},
      base::BindOnce(&OpenCapture,
                     base::CommandLine::ForCurrentProcess()->GetSwitchValuePath(
                         network::switches::kWarcOutput)),
      base::BindOnce(&WarcTabCapture::OnCaptureOpened,
                     capture->weak_factory_.GetWeakPtr()));
}

// static
std::unique_ptr<content::WebContents> WarcTabCapture::StartInEmptyState(
    content::WebContents* web_contents,
    bool signed_in) {
  const GURL url = web_contents->GetLastCommittedURL();
  std::unique_ptr<content::WebContents> fresh =
      MakeCaptureTab(web_contents, url, signed_in);
  if (!url.is_empty() && !url.IsAboutBlank()) {
    FromWebContents(fresh.get())->initial_url_ = url;
  }
  return fresh;
}

// static
std::unique_ptr<content::WebContents> WarcTabCapture::StartVisiting(
    content::WebContents* web_contents,
    std::vector<GURL> urls,
    bool signed_in) {
  CHECK(!urls.empty());
  std::unique_ptr<content::WebContents> fresh =
      MakeCaptureTab(web_contents, urls.front(), signed_in);
  WarcTabCapture* capture = FromWebContents(fresh.get());
  capture->stop_when_visited_ = true;
  capture->Visit(std::move(urls));
  return fresh;
}

// static
std::unique_ptr<content::WebContents> WarcTabCapture::MakeCaptureTab(
    content::WebContents* web_contents,
    const GURL& url,
    bool signed_in) {
  Profile* profile =
      Profile::FromBrowserContext(web_contents->GetBrowserContext());
  const base::UnguessableToken capture_id = base::UnguessableToken::Create();

  // Fixed, as a replay tab's is, so the tab keeps its partition wherever it
  // goes; and fixed from its first frame, so nothing it loads is ever loaded
  // with the profile's own state.
  //
  // The partition is only kept once the tab's first SiteInstance has a site.
  // about:blank leaves the site unassigned and the partition with it, so the
  // next page would be loaded in the profile's own. An empty URL is given a
  // site of its own, which holds the partition until a page replaces it.
  content::WebContents::CreateParams params(
      profile,
      content::SiteInstance::CreateForFixedStoragePartition(
          profile,
          content::SiteInstance::ShouldAssignSiteForURL(url) ? url : GURL(),
          CapturePartition(profile, capture_id)));
  params.initially_hidden =
      web_contents->GetVisibility() == content::Visibility::HIDDEN;
  std::unique_ptr<content::WebContents> fresh =
      content::WebContents::Create(params);
  Start(fresh.get(), capture_id);
  if (signed_in) {
    WarcTabCapture* capture = FromWebContents(fresh.get());
    capture->signed_in_ = true;
    capture->awaiting_signins_ = true;
    warc_signins::CopyInto(profile, CapturePartition(profile, capture_id),
                           base::BindOnce(&WarcTabCapture::OnSignInsCopied,
                                          capture->weak_factory_.GetWeakPtr()));
  }
  return fresh;
}

void WarcTabCapture::OnSignInsCopied() {
  awaiting_signins_ = false;
  BeginLoading();
}

void WarcTabCapture::BeginLoading() {
  if (!started_ || awaiting_signins_) {
    return;
  }
  LoadInitialUrl();
  if (visit_phase_ == VisitPhase::kIdle && !to_visit_.empty()) {
    VisitNext();
  }
}

// static
void WarcTabCapture::Stop(content::WebContents* web_contents) {
  WarcTabCapture* capture = FromWebContents(web_contents);
  if (!capture) {
    return;
  }
  // Stopped before its capture began, a tab made to archive a page has still
  // not shown it. It is not left empty for that.
  capture->LoadInitialUrl();
  // The whole files under way are waited for, unless it is already waiting:
  // asked again, it closes without them. OnRangeCompletion() comes back here
  // once the last is in.
  if (!capture->finishing_ && capture->whole_files_pending()) {
    capture->WaitForWholeFiles();
    return;
  }
  capture->Finish();
  web_contents->RemoveUserData(UserDataKey());
  NotifyCaptureChanged(web_contents);
}

// static
void WarcTabCapture::StopSoon(content::WebContents* web_contents, int serial) {
  base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE,
      base::BindOnce(
          [](base::WeakPtr<content::WebContents> contents, int serial) {
            WarcTabCapture* capture =
                contents ? FromWebContents(contents.get()) : nullptr;
            if (capture && capture->serial() == serial) {
              Stop(contents.get());
            }
          },
          web_contents->GetWeakPtr(), serial));
}

// static
std::optional<base::UnguessableToken> WarcTabCapture::GetCaptureId(
    content::WebContents* web_contents) {
  WarcTabCapture* capture =
      web_contents ? FromWebContents(web_contents) : nullptr;
  if (!capture) {
    return std::nullopt;
  }
  return capture->capture_id_;
}

// static
content::StoragePartitionConfig WarcTabCapture::CapturePartition(
    content::BrowserContext* browser_context,
    const base::UnguessableToken& capture_id) {
  return content::StoragePartitionConfig::Create(
      browser_context, kCapturePartitionDomain, capture_id.ToString(),
      /*in_memory=*/true);
}

// static
std::optional<base::UnguessableToken> WarcTabCapture::CaptureIdOfPartition(
    const content::StoragePartitionConfig& config) {
  if (config.partition_domain() != kCapturePartitionDomain) {
    return std::nullopt;
  }
  return base::UnguessableToken::DeserializeFromString(config.partition_name());
}

// static
void WarcTabCapture::OnCaptureOpened(base::WeakPtr<WarcTabCapture> self,
                                     std::optional<OpenedCapture> opened) {
  if (!self) {
    // The tab stopped archiving, or closed, while its files were opening.
    // Closing them blocks, so it is not done here.
    if (opened) {
      base::ThreadPool::PostTask(
          FROM_HERE, {base::MayBlock()},
          base::BindOnce([](OpenedCapture) {}, std::move(*opened)));
    }
    return;
  }
  if (!opened) {
    // Nothing to record into. Leaving the tab marked would claim an archive
    // that does not exist. (Stopping still shows the page a tab made for the
    // capture was waiting on.)
    Stop(self->web_contents());
    return;
  }

  self->directory_ = opened->directory;
  NotifyCaptureChanged(self->web_contents());

  // From here the tab's pages are listed beside its own archive. A page that
  // committed before the capture began is written where it was headed, since
  // the archive holds none of it.
  WarcPageRecorder::CreateForWebContents(self->web_contents());
  WarcPageRecorder* pages =
      WarcPageRecorder::FromWebContents(self->web_contents());
  pages->SetCaptureDirectory(self->directory_);
  // Paused while its files were opening.
  pages->SetPaused(self->paused_);

  const base::CommandLine& command_line =
      *base::CommandLine::ForCurrentProcess();
  const uint64_t max_warc_bytes = MaxWarcBytes(command_line);
  LOG(WARNING) << "WARC tab capture: archiving into "
               << self->directory_.value() << ", a new WARC file every "
               << max_warc_bytes << " bytes";
  content::GetNetworkService()->StartWarcCapture(
      self->capture_id_, std::move(opened->archive), opened->archive_name,
      /*compress_records=*/true, std::move(opened->spills),
      !command_line.HasSwitch(network::switches::kWarcIncludeCredentials),
      command_line.HasSwitch(network::switches::kWarcDnsOverHttps),
      self->observer_receiver_.BindNewPipeAndPassRemote(),
      base::BindOnce(&WarcTabCapture::OnCaptureStarted, self));
  // On the same pipe, so it applies from the capture's first exchange.
  self->archive_stem_ = opened->stem;
  if (max_warc_bytes > 0) {
    content::GetNetworkService()->SetWarcCaptureRotationPolicy(
        self->capture_id_, self->output_receiver_.BindNewPipeAndPassRemote(),
        max_warc_bytes);
  }
  // Paused while its files were opening: the pause went to a capture the
  // network service did not have yet.
  if (self->paused_) {
    content::GetNetworkService()->SetWarcCapturePaused(self->capture_id_, true);
  }
}

void WarcTabCapture::SetPaused(bool paused) {
  if (paused == paused_ || finished_ || finishing_) {
    return;
  }
  paused_ = paused;
  // Sent on the pipe StartWarcCapture was, so it arrives after the start even
  // if the files are still opening -- and harmless if they never open.
  content::GetNetworkService()->SetWarcCapturePaused(capture_id_, paused_);
  // The pages gone to while paused hold nothing of what the archive does.
  if (WarcPageRecorder* pages =
          WarcPageRecorder::FromWebContents(web_contents())) {
    pages->SetPaused(paused_);
  }
  if (paused_) {
    if (TabPageLog* pages = TabPageLog::FromWebContents(web_contents())) {
      pages->Stop();
    }
  } else {
    TabPageLog::Start(web_contents());
  }
  NotifyCaptureChanged(web_contents());
  if (!paused_ && visit_phase_ == VisitPhase::kWaiting) {
    VisitNext();
  }
}

void WarcTabCapture::SetName(const std::string& name) {
  const std::string trimmed(base::TrimWhitespaceASCII(name, base::TRIM_ALL));
  if (trimmed == name_ || finished_) {
    return;
  }
  name_ = trimmed;
  NotifyCaptureChanged(web_contents());
}

void WarcTabCapture::OnCaptureStarted() {
  started_ = true;
  NotifyCaptureChanged(web_contents());
  BeginLoading();
}

void WarcTabCapture::Visit(std::vector<GURL> urls) {
  if (finished_ || finishing_ || urls.empty()) {
    return;
  }
  visit_total_ += urls.size();
  for (GURL& url : urls) {
    to_visit_.push_back(std::move(url));
  }
  // Not before recording has begun and the tab is signed in as it is to be,
  // which begins it (BeginLoading()).
  if (started_ && !awaiting_signins_ && visit_phase_ == VisitPhase::kIdle) {
    VisitNext();
    return;
  }
  NotifyCaptureChanged(web_contents());
}

void WarcTabCapture::VisitNext() {
  visit_timer_.Stop();
  if (finishing_) {
    // Stopped: it goes on to no other page while its whole files come in.
    return;
  }
  if (visiting_.is_valid()) {
    ++visits_done_;
    visiting_ = GURL();
  }
  if (to_visit_.empty()) {
    visit_phase_ = VisitPhase::kIdle;
    NotifyCaptureChanged(web_contents());
    if (stop_when_visited_) {
      // Stopping ends the capture, and this with it: from a task of its own
      // rather than from inside one of its own timers.
      StopSoon(web_contents(), serial_);
    }
    return;
  }
  if (paused_) {
    visit_phase_ = VisitPhase::kWaiting;
    NotifyCaptureChanged(web_contents());
    return;
  }
  visiting_ = std::move(to_visit_.front());
  to_visit_.pop_front();
  visit_phase_ = VisitPhase::kLoading;
  visit_navigated_ = false;
  NotifyCaptureChanged(web_contents());
  // Typed, as the person who listed it did.
  web_contents()->GetController().LoadURL(
      visiting_, content::Referrer(), ui::PAGE_TRANSITION_TYPED, std::string());
  visit_timer_.Start(
      FROM_HERE, kVisitLoadTimeout,
      base::BindOnce(&WarcTabCapture::OnVisitLoaded, base::Unretained(this)));
}

void WarcTabCapture::DidFinishNavigation(content::NavigationHandle* handle) {
  if (visit_phase_ == VisitPhase::kLoading && handle->IsInPrimaryMainFrame() &&
      !handle->IsSameDocument()) {
    visit_navigated_ = true;
  }
  if (!handle->IsInPrimaryMainFrame() || !handle->HasCommitted()) {
    return;
  }
  const GURL address = handle->GetURL().GetWithoutRef();
  if (!handle->IsSameDocument()) {
    // A document of its own, fetched as it loaded, and not to be again.
    document_fetch_timer_.Stop();
    documents_fetched_.insert(address);
  } else if (address != current_address_ && address.SchemeIsHTTPOrHTTPS()) {
    document_fetch_timer_.Start(
        FROM_HERE, kDocumentFetchDelay,
        base::BindOnce(&WarcTabCapture::FetchDocument, base::Unretained(this),
                       address));
  }
  current_address_ = address;
}

void WarcTabCapture::FetchDocument(const GURL& address) {
  if (!started_ || finished_ || finishing_ || paused_ ||
      address != current_address_ ||
      documents_fetched_.size() >= kMaxDocumentFetches ||
      !documents_fetched_.insert(address).second) {
    return;
  }
  // As the tab would have asked for it, navigating there: for a document, with
  // the tab's cookies, as the site's own top-level page. The partition is the
  // capture's, so what it fetches is archived.
  const url::Origin origin = url::Origin::Create(address);
  const net::SiteForCookies site_for_cookies =
      net::SiteForCookies::FromOrigin(origin);
  auto request = std::make_unique<network::ResourceRequest>();
  request->url = address;
  request->method = "GET";
  request->mode = network::mojom::RequestMode::kNavigate;
  request->destination = network::mojom::RequestDestination::kDocument;
  request->credentials_mode = network::mojom::CredentialsMode::kInclude;
  request->redirect_mode = network::mojom::RedirectMode::kFollow;
  request->site_for_cookies = site_for_cookies;
  request->headers.SetHeader(
      net::HttpRequestHeaders::kAccept,
      "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8");
  request->trusted_params = network::ResourceRequest::TrustedParams();
  request->trusted_params->isolation_info =
      net::IsolationInfo::Create(net::IsolationInfo::RequestType::kMainFrame,
                                 origin, origin, site_for_cookies);
  request->trusted_params->warc_capture_id = capture_id_;

  static constexpr net::NetworkTrafficAnnotationTag kAnnotation =
      net::DefineNetworkTrafficAnnotation("warc_page_document", R"(
        semantics {
          sender: "Web archiving"
          description:
            "Fetches the document of a page a site reached without loading "
            "one -- a single-page site going from page to page by changing "
            "its address -- so that the archive holds a document a replay can "
            "be opened at."
          trigger:
            "A tab being archived stays for two seconds at an address it "
            "reached within the document it shows."
          data: "The page's URL, and the cookies of the archived tab's own "
                "storage partition."
          destination: WEBSITE
        }
        policy {
          cookies_allowed: YES
          cookies_store: "The archived tab's own storage partition."
          setting: "Only while the user archives a tab."
          policy_exception_justification: "Not implemented."
        })");
  std::unique_ptr<network::SimpleURLLoader> loader =
      network::SimpleURLLoader::Create(std::move(request), kAnnotation);
  network::SimpleURLLoader* raw = loader.get();
  document_loaders_.push_back(std::move(loader));
  // The body is archived as it passes through the network service; the copy
  // kept here is let go unread. DownloadToString() takes no more than
  // kMaxBoundedStringDownloadSize (a DCHECK in a build with them on), and a
  // page's HTML document is rarely near it: one larger is not fetched again.
  raw->DownloadToString(
      web_contents()
          ->GetPrimaryMainFrame()
          ->GetStoragePartition()
          ->GetURLLoaderFactoryForBrowserProcess()
          .get(),
      base::BindOnce(&WarcTabCapture::OnDocumentFetched, base::Unretained(this),
                     raw),
      network::SimpleURLLoader::kMaxBoundedStringDownloadSize);
}

void WarcTabCapture::OnDocumentFetched(network::SimpleURLLoader* loader,
                                       std::optional<std::string> body) {
  // Archived as it arrived; what is left is to let the loader go.
  std::erase_if(document_loaders_,
                [loader](const auto& held) { return held.get() == loader; });
}

void WarcTabCapture::DidStopLoading() {
  if (visit_phase_ == VisitPhase::kLoading && visit_navigated_) {
    OnVisitLoaded();
  }
}

void WarcTabCapture::OnVisitLoaded() {
  visit_timer_.Stop();
  visit_phase_ = VisitPhase::kScrolling;
  scroller_ = std::make_unique<PageScroller>(
      web_contents(), base::BindOnce(&WarcTabCapture::OnVisitScrolled,
                                     weak_factory_.GetWeakPtr()));
  scroller_->Start();
}

void WarcTabCapture::OnVisitScrolled(PageScroller::Result result) {
  scroller_.reset();
  if (visit_phase_ != VisitPhase::kScrolling) {
    return;
  }
  visit_phase_ = VisitPhase::kSettling;
  visit_timer_.Start(
      FROM_HERE, kVisitSettleTime,
      base::BindOnce(&WarcTabCapture::VisitNext, base::Unretained(this)));
}

void WarcTabCapture::OnExchangeRecorded(
    network::mojom::WarcRecordedExchangePtr recorded) {
  Exchange exchange;
  exchange.url = std::move(recorded->url);
  exchange.method = std::move(recorded->method);
  exchange.status_code = recorded->status_code;
  exchange.mime_type = std::move(recorded->mime_type);
  exchange.body_bytes = recorded->body_bytes;
  exchange.truncated = recorded->truncated;
  exchange.truncated_reason = std::move(recorded->truncated_reason);
  exchange.dropped = recorded->dropped;
  exchange.time = recorded->time;
  exchange.browsing_context = std::move(recorded->browsing_context);

  ++exchange_count_;
  body_bytes_ += exchange.body_bytes;
  if (exchanges_.size() == kMaxExchangesKept) {
    exchanges_.pop_front();
  }
  exchanges_.push_back(exchange);

  for (Observer& observer : Observers()) {
    observer.OnExchangeRecorded(web_contents(), exchange);
  }
}

void WarcTabCapture::OnRangeCompletion(
    network::mojom::WarcRangeCompletionPtr completion) {
  auto it = std::ranges::find(whole_files_, completion->url, &WholeFile::url);
  if (it == whole_files_.end()) {
    whole_files_.emplace_back();
    whole_files_.back().url = completion->url;
    it = whole_files_.end() - 1;
  }
  it->done =
      completion->state == network::mojom::WarcRangeCompletionState::kDone;
  it->received_bytes = completion->received_bytes;
  if (completion->expected_bytes >= 0) {
    it->expected_bytes = static_cast<uint64_t>(completion->expected_bytes);
  }
  it->truncated_reason = std::move(completion->truncated_reason);
  NotifyCaptureChanged(web_contents());
  // The last it was waiting for is in. Stopping ends this capture, so not
  // from inside its own call.
  if (finishing_ && !whole_files_pending()) {
    StopSoon(web_contents(), serial_);
  }
}

size_t WarcTabCapture::whole_files_pending() const {
  return std::ranges::count_if(
      whole_files_, [](const WholeFile& file) { return !file.done; });
}

void WarcTabCapture::WaitForWholeFiles() {
  finishing_ = true;
  // Nothing more goes in while it waits: what the tab loads from now on comes
  // after the stop. A whole file already claimed is still fetched and
  // written, which is what it waits for.
  content::GetNetworkService()->SetWarcCapturePaused(capture_id_, true);
  if (WarcPageRecorder* pages =
          WarcPageRecorder::FromWebContents(web_contents())) {
    pages->SetPaused(true);
  }
  if (TabPageLog* pages = TabPageLog::FromWebContents(web_contents())) {
    pages->Stop();
  }
  document_fetch_timer_.Stop();
  LOG(WARNING) << "WARC tab capture: waiting for " << whole_files_pending()
               << " whole files before closing " << directory_.value();
  NotifyCaptureChanged(web_contents());
}

void WarcTabCapture::ProvideNextFile(ProvideNextFileCallback callback) {
  if (directory_.empty() || finished_) {
    // Declining stops the recording, which is already stopping.
    std::move(callback).Run(base::File(), std::string());
    return;
  }
  const std::string name = base::StringPrintf(
      "%s-%05d.warc.gz", archive_stem_.c_str(), ++archives_rotated_);
  LOG(WARNING) << "WARC tab capture: continuing in " << name;
  // Opening blocks, so it is done on the thread pool, as the first file was.
  // A file that will not open stops the recording, as a full disk would
  // have anyway.
  base::ThreadPool::PostTaskAndReplyWithResult(
      FROM_HERE, {base::MayBlock(), base::TaskPriority::USER_BLOCKING},
      base::BindOnce(
          [](const base::FilePath& path) {
            base::File file(
                path, base::File::FLAG_CREATE_ALWAYS | base::File::FLAG_WRITE);
            if (!file.IsValid()) {
              LOG(ERROR) << "WARC tab capture: failed opening " << path.value();
            }
            return file;
          },
          directory_.AppendASCII(name)),
      base::BindOnce(
          [](ProvideNextFileCallback callback, const std::string& name,
             base::File file) {
            std::move(callback).Run(std::move(file), name);
          },
          std::move(callback), name));
}

void WarcTabCapture::LoadInitialUrl() {
  if (!initial_url_) {
    return;
  }
  const GURL url = std::move(*initial_url_);
  initial_url_.reset();
  web_contents()->GetController().LoadURL(url, content::Referrer(),
                                          ui::PAGE_TRANSITION_AUTO_TOPLEVEL,
                                          std::string());
}

void WarcTabCapture::Finish() {
  if (finished_) {
    return;
  }
  finished_ = true;

  // The page waiting for its title belongs to this capture, so it is written
  // here before the tab's pages go back to wherever they went before.
  if (WarcPageRecorder* pages =
          WarcPageRecorder::FromWebContents(web_contents())) {
    pages->SetCaptureDirectory(base::FilePath());
  }
  // The pages gone to from here on are not in the archive.
  if (TabPageLog* pages = TabPageLog::FromWebContents(web_contents())) {
    pages->Stop();
  }

  // The whole files it closes without: saved before they were in -- stopped
  // twice, or its tab closed -- or ended early.
  for (const WholeFile& file : whole_files_) {
    if (!file.done || !file.truncated_reason.empty()) {
      LOG(WARNING) << "WARC tab capture: closed without the whole of "
                   << file.url.possibly_invalid_spec() << " ("
                   << (file.done ? file.truncated_reason : "not in yet") << ", "
                   << file.received_bytes << " bytes)";
    }
  }

  // Sent on the same pipe as StartWarcCapture, so it arrives after it even if
  // the start has not been answered yet; and it is harmless if the start was
  // never sent. The reply comes once the archive is closed, which is when it
  // can be packaged.
  content::GetNetworkService()->StopWarcCapture(
      capture_id_, base::BindOnce(&PackageCapture, directory_, name_,
                                  std::move(keep_alive_)));
}

void WarcTabCapture::WebContentsDestroyed() {
  Finish();
}

WEB_CONTENTS_USER_DATA_KEY_IMPL(WarcTabCapture);
