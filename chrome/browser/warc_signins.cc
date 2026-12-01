// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/warc_signins.h"

#include <algorithm>
#include <utility>

#include "base/barrier_closure.h"
#include "base/functional/bind.h"
#include "base/functional/callback.h"
#include "content/public/browser/browser_context.h"
#include "content/public/browser/navigation_controller.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/site_instance.h"
#include "content/public/browser/storage_partition.h"
#include "content/public/browser/visibility.h"
#include "content/public/browser/web_contents.h"
#include "content/public/common/referrer.h"
#include "net/base/registry_controlled_domains/registry_controlled_domain.h"
#include "net/cookies/canonical_cookie.h"
#include "net/cookies/cookie_options.h"
#include "net/cookies/cookie_util.h"
#include "services/network/public/mojom/cookie_manager.mojom.h"
#include "ui/base/page_transition_types.h"

namespace warc_signins {

namespace {

// Named apart from a capture's partitions ("warc-capture") and a replay's
// ("wacz-replay"), and kept on disk, since signing in once is the point.
constexpr char kPartitionDomain[] = "warc-signins";
constexpr char kPartitionName[] = "signins";

network::mojom::CookieManager* CookiesOf(
    content::BrowserContext* browser_context,
    const content::StoragePartitionConfig& config) {
  return browser_context->GetStoragePartition(config)
      ->GetCookieManagerForBrowserProcess();
}

}  // namespace

content::StoragePartitionConfig Partition(
    content::BrowserContext* browser_context) {
  return content::StoragePartitionConfig::Create(
      browser_context, kPartitionDomain, kPartitionName, /*in_memory=*/false);
}

bool IsSignInTab(content::WebContents* web_contents) {
  return web_contents &&
         web_contents->GetPrimaryMainFrame()->GetStoragePartition()->GetConfig() ==
             Partition(web_contents->GetBrowserContext());
}

std::unique_ptr<content::WebContents> MakeTab(content::WebContents* opener,
                                              const GURL& url) {
  content::BrowserContext* browser_context = opener->GetBrowserContext();
  // Fixed, as a capture tab's partition is, so that the tab keeps it wherever
  // the sign-in takes it -- a sign-in is often on another site.
  content::WebContents::CreateParams params(
      browser_context, content::SiteInstance::CreateForFixedStoragePartition(
                           browser_context, url, Partition(browser_context)));
  std::unique_ptr<content::WebContents> tab =
      content::WebContents::Create(params);
  tab->GetController().LoadURL(url, content::Referrer(),
                               ui::PAGE_TRANSITION_TYPED, std::string());
  return tab;
}

void ListSites(content::BrowserContext* browser_context,
               base::OnceCallback<void(std::vector<std::string>)> done) {
  CookiesOf(browser_context, Partition(browser_context))
      ->GetAllCookies(base::BindOnce(
          [](base::OnceCallback<void(std::vector<std::string>)> done,
             const net::CookieList& cookies) {
            std::vector<std::string> sites;
            for (const net::CanonicalCookie& cookie : cookies) {
              const std::string host(cookie.DomainWithoutDot());
              std::string site =
                  net::registry_controlled_domains::GetDomainAndRegistry(
                      host, net::registry_controlled_domains::
                                INCLUDE_PRIVATE_REGISTRIES);
              sites.push_back(site.empty() ? host : std::move(site));
            }
            std::ranges::sort(sites);
            sites.erase(std::unique(sites.begin(), sites.end()), sites.end());
            std::move(done).Run(std::move(sites));
          },
          std::move(done)));
}

void CopyInto(content::BrowserContext* browser_context,
              const content::StoragePartitionConfig& to,
              base::OnceClosure done) {
  CookiesOf(browser_context, Partition(browser_context))
      ->GetAllCookies(base::BindOnce(
          [](content::BrowserContext* browser_context,
             const content::StoragePartitionConfig& to, base::OnceClosure done,
             const net::CookieList& cookies) {
            if (cookies.empty()) {
              std::move(done).Run();
              return;
            }
            network::mojom::CookieManager* target =
                CookiesOf(browser_context, to);
            base::RepeatingClosure each =
                base::BarrierClosure(cookies.size(), std::move(done));
            for (const net::CanonicalCookie& cookie : cookies) {
              target->SetCanonicalCookie(
                  cookie,
                  net::cookie_util::CookieOriginToURL(cookie.Domain(),
                                                      cookie.SecureAttribute()),
                  net::CookieOptions::MakeAllInclusive(),
                  base::BindOnce([](base::RepeatingClosure each,
                                    net::CookieAccessResult) { each.Run(); },
                                 each));
            }
          },
          // Answered by the profile's own cookie store, whose pipe goes with
          // it: the profile outlives any answer.
          base::Unretained(browser_context), to, std::move(done)));
}

void Clear(content::BrowserContext* browser_context, base::OnceClosure done) {
  browser_context->GetStoragePartition(Partition(browser_context))
      ->ClearData(content::StoragePartition::REMOVE_DATA_MASK_ALL,
                  /*filter_builder=*/nullptr,
                  /*storage_key_policy_matcher=*/{},
                  network::mojom::CookieDeletionFilter::New(),
                  /*perform_storage_cleanup=*/true, base::Time(),
                  base::Time::Max(), std::move(done));
}

}  // namespace warc_signins
