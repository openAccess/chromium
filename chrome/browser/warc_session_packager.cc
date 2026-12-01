// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/warc_session_packager.h"

#include <optional>
#include <string>
#include <utility>

#include "base/command_line.h"
#include "base/files/file_path.h"
#include "base/functional/bind.h"
#include "base/logging.h"
#include "base/no_destructor.h"
#include "base/strings/strcat.h"
#include "base/task/sequenced_task_runner.h"
#include "chrome/browser/ui/browser_window/public/global_browser_collection.h"
#include "chrome/browser/warc_page_recorder.h"
#include "components/keep_alive_registry/keep_alive_types.h"
#include "components/keep_alive_registry/scoped_keep_alive.h"
#include "components/version_info/version_info.h"
#include "components/warc/wacz_packager.h"
#include "content/public/browser/network_service_instance.h"
#include "services/network/public/cpp/network_switches.h"

namespace {

void Package(std::unique_ptr<ScopedKeepAlive> keep_alive) {
  const base::FilePath directory = content::GetWarcCaptureDirectory();
  if (directory.empty()) {
    return;
  }
  LOG(WARNING) << "WARC capture: finished " << directory.value();
  // On the sequence the page list is written on, so that the pages the
  // closing tabs handed it are in the list before it is packaged.
  WarcPageRecorder::FileSequence()->PostTaskAndReplyWithResult(
      FROM_HERE,
      base::BindOnce(
          [](const base::FilePath& directory, const std::string& software) {
            return warc::PackageCapture(directory, software);
          },
          directory,
          base::StrCat({version_info::GetProductName(), " ",
                        version_info::GetVersionNumber()})),
      base::BindOnce(
          [](const base::FilePath& directory,
             std::unique_ptr<ScopedKeepAlive> keep_alive,
             std::optional<base::FilePath> wacz) {
            if (wacz) {
              LOG(WARNING) << "WARC capture: packaged " << wacz->value();
            } else {
              LOG(ERROR) << "WARC capture: left unpackaged in "
                         << directory.value();
            }
          },
          directory, std::move(keep_alive)));
}

}  // namespace

WarcSessionPackager::WarcSessionPackager()
    : keep_alive_(
          std::make_unique<ScopedKeepAlive>(KeepAliveOrigin::WARC_CAPTURE,
                                            KeepAliveRestartOption::DISABLED)) {
  observation_.Observe(GlobalBrowserCollection::GetInstance());
}

WarcSessionPackager::~WarcSessionPackager() = default;

// static
void WarcSessionPackager::MaybeStart() {
  if (!base::CommandLine::ForCurrentProcess()->HasSwitch(
          network::switches::kWarcOutput)) {
    return;
  }
  static base::NoDestructor<WarcSessionPackager> packager;
}

void WarcSessionPackager::OnBrowserClosed(BrowserWindowInterface* browser) {
  if (!keep_alive_ || !GlobalBrowserCollection::GetInstance()->IsEmpty()) {
    return;
  }
  // The last window has gone, and its tabs with it, each having handed the
  // page list its last page.
  observation_.Reset();
  // The keep-alive goes with the reply: should the network service go away
  // before it answers, the reply is dropped and the browser let go with it.
  content::StopWarcRecording(base::BindOnce(&Package, std::move(keep_alive_)));
}
