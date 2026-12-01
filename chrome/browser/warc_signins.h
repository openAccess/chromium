// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_WARC_SIGNINS_H_
#define CHROME_BROWSER_WARC_SIGNINS_H_

#include <memory>
#include <string>
#include <vector>

#include "base/functional/callback_forward.h"
#include "content/public/browser/storage_partition_config.h"
#include "url/gurl.h"

namespace content {
class BrowserContext;
class WebContents;
}  // namespace content

// Archiving sign-ins: the sites a person has signed in to for archiving, kept
// apart from their own browsing, so that an archive can be made of a site as
// it is to someone signed in -- behind a paywall, say -- without the archiving
// ever handling a password.
//
// A capture starts from nothing (see WarcTabCapture), so that its pages take
// the path replay will. Signed in is the one exception worth making, and only
// when asked: the person signs in once, in a tab of its own (OpenTab()), and
// a capture started signed in is given those sign-ins as it starts
// (CopyInto()). What it archives is the site as the person sees it, their
// name on it included, which is why it is never the default.
//
// The sign-ins are the cookies of a storage partition of their own, kept on
// disk with the profile. What a site keeps in its other storage is not
// carried over, so a site that signs in by that alone is not signed in.
namespace warc_signins {

// The partition the sign-ins are kept in.
content::StoragePartitionConfig Partition(
    content::BrowserContext* browser_context);

// Whether `web_contents` is a tab for signing in, made by MakeTab().
bool IsSignInTab(content::WebContents* web_contents);

// A tab, beside `opener` and like it, for signing in to `url` for archiving.
std::unique_ptr<content::WebContents> MakeTab(content::WebContents* opener,
                                              const GURL& url);

// The sites signed in to -- each a registrable domain, "nytimes.com" --
// sorted, and each once.
void ListSites(content::BrowserContext* browser_context,
               base::OnceCallback<void(std::vector<std::string>)> done);

// Gives the partition `to` the sign-ins, and runs `done` once it has them.
void CopyInto(content::BrowserContext* browser_context,
              const content::StoragePartitionConfig& to,
              base::OnceClosure done);

// Forgets every sign-in, and everything else the sites kept.
void Clear(content::BrowserContext* browser_context, base::OnceClosure done);

}  // namespace warc_signins

#endif  // CHROME_BROWSER_WARC_SIGNINS_H_
