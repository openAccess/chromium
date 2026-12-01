// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_WACZ_REPLAY_H_
#define CHROME_BROWSER_WACZ_REPLAY_H_

#include <optional>
#include <string>
#include <vector>

#include "base/files/file_path.h"
#include "base/time/time.h"
#include "chrome/browser/wacz_replay/replay_partition.h"
#include "content/public/browser/storage_partition_config.h"
#include "mojo/public/cpp/bindings/pending_receiver.h"
#include "mojo/public/cpp/bindings/pending_remote.h"
#include "services/network/public/mojom/url_loader_factory.mojom.h"
#include "url/gurl.h"

class BrowserWindowInterface;

namespace base {
class CommandLine;
class UnguessableToken;
}  // namespace base

namespace content {
class BrowserContext;
class NavigationThrottleRegistry;
class RenderFrameHost;
class RenderProcessHost;
}  // namespace content

namespace wacz_replay {

// Whether this browser was started to replay an archive: --wacz-replay=<path
// to a .wacz>. An archive can also be opened once the browser is running (see
// OpenArchive()), each tab replaying the archive it was opened on.
//
// This answers where the archive comes from, not who is allowed to read it.
// What a request is answered from is decided by the storage partition it comes
// from -- see ServesFromArchive() -- so that replaying can become a property
// of a tab without the decision having to move.
bool IsEnabled();

// The storage partition the replay tab `tab` replays in, at `moment`.
//
// Serving an archived origin *as* that origin is the whole point of replaying
// in a browser, and it is also what makes a partition of its own necessary:
// the page runs as https://example.com, so in an ordinary profile its scripts
// would read the live site's cookies and its writes would land in the live
// site's storage. Here they read and write nothing but each other, and the
// partition is in memory, so a capture leaves nothing behind when the browser
// exits -- including the things an archived response header would otherwise
// set for good, an HSTS entry above all.
//
// Named for the tab, and nothing wider. A capture starts from empty storage
// (WarcTabCapture::StartInEmptyState), so what a replayed page finds stored
// should be what this replay stored since its visit began, and never what
// another tab stored: two tabs on one archive, even at one moment, are two
// visits, as two captures of one site were. AddVisitThrottle() keeps one tab's
// visits apart in the same way.
//
// Named for the moment too, which is how the moment reaches everything in the
// tab. A replay serves one moment to everything in its partition -- a frame,
// its iframes, and the workers that belong to a process rather than a frame --
// and a process serves one partition, so the partition is the one thing every
// request already knows that can carry it.
//
// `moment` may be written either way a WACZ writes one, and is the same
// partition either way. Empty means the earliest capture of each URL.
content::StoragePartitionConfig ReplayPartition(
    content::BrowserContext* browser_context,
    const std::string& moment,
    const base::UnguessableToken& tab);

// The moment a replay partition serves, as an index writes it: the inverse of
// ReplayPartition(). Empty for the earliest capture, or for a partition that
// is not a replay partition at all.
std::string ReplayMoment(const content::StoragePartitionConfig& config);

// The time a renderer in `config`'s partition starts its clock at: the
// partition's moment, or nothing for a partition that has none -- one replaying
// the earliest capture of everything, which is no single time, or one that is
// not a replay partition at all.
//
// A replayed page reads the clock as it did when it was captured, because it
// was written against that clock. A page that caches what it fetched and
// treats it as fresh for five minutes, read on today's clock, finds every
// entry stale and asks again for what the capture never needed to fetch --
// every one a miss. Started at its moment, the page agrees with itself.
std::optional<base::Time> ReplayClockStart(
    const content::StoragePartitionConfig& config);

// Adds what a renderer for `process` needs to be told before it starts: for a
// renderer in a replay partition, the time its clock starts at.
//
// The renderer moves its own wall clock, before it runs any script and for
// every frame and worker in it, which a process can do because it serves a
// single partition and so a single moment. Each renderer starts at the moment
// when it starts, as a page in a replay tool does when it loads, so a site
// opened later in a tab starts at its moment rather than however long after
// it the tab was opened.
void AppendRendererSwitches(content::RenderProcessHost& process,
                            base::CommandLine& command_line);

// Whether what this frame asks for is answered out of an archive. `frame` is
// null for a worker, which belongs to a process instead; either way the
// question is the same one, since a process serves a single partition.
//
// This is the test that decides it, and it is deliberately not a test of the
// command line: a frame reaches an archive because of where it is, and a frame
// outside a replay partition cannot reach one however the browser was started.
bool ServesFromArchive(content::RenderFrameHost* frame, int render_process_id);

// Holds a navigation that begins a new visit in a replay tab until the tab's
// storage is empty again.
//
// A capture begins from empty storage, so what it holds of a site is what the
// site sends a first-time visitor. A replay that keeps its storage from one
// visit to the next drifts from that the second time a site is opened: a
// consent record or a visitor id stored on the first visit sends the page down
// the returning visitor's path, whose requests the capture never made and the
// archive does not hold.
//
// A visit is what the person starts: an address typed or chosen, a bookmark, a
// reload. Following a link, a page sending itself on, going back or forward --
// those carry on the visit they are part of, with what it has stored so far,
// as they did when it was captured.
//
// The storage emptied is the tab's partition, which a window the tab opened
// shares; a visit begun in either begins it for both. What a page writes as it
// is left, after the emptying, is still there for the visit that follows.
void AddVisitThrottle(content::NavigationThrottleRegistry& registry);

// Opens the replay tabs this browser was started for: one for each of `urls`,
// or -- given none -- one on the first page of the archive's own page list.
//
// A replay tab is an ordinary tab in an ordinary window, except that it lives
// in the replay partition and is answered out of the archive. A tab beside it
// browses the web as it always did.
//
// The page list settles both questions a replay has to answer before it can
// start. It is the only record of which of an archive's URLs were pages rather
// than the images and scripts that hung off them, so it says where to land
// when nothing else does; and it is the only record of when each page was
// visited, so it says which moment to serve. A URL named on the command line
// is looked up in it too: replaying a page at some other capture's time is
// exactly the sort of miss nobody notices.
//
// Each tab is replayed at the moment its own page was visited, so pages
// captured weeks apart can be replayed side by side, each as it was. Whatever
// a tab goes on to load, it loads at that moment: following a link to a page
// captured at another time serves that page as it stood nearest the tab's
// moment, rather than letting the tab assemble itself from captures weeks
// apart.
//
// The partition is fixed to each tab rather than worked out per navigation,
// because a capture is somewhere you are and not a page you are on: follow a
// link out of an archived page and you are still inside the archive. It is
// also why a tab is made this way rather than opened and then moved -- a tab
// that began outside the partition would have a moment in which what it asked
// for could still be fetched.
//
// Reading the page list means reading the container, which blocks, so the tabs
// appear a moment after the window does, and `browser` may be gone by then.
void OpenReplayTabs(BrowserWindowInterface* browser, std::vector<GURL> urls);

// Opens the archive at `path` in a new replay tab of `browser`, on the first
// page of its page list, beside whatever the browser is already showing or
// replaying. The tab, and whatever it opens, replays that archive and no
// other. An archive that cannot be replayed, or names no page to land on, is
// said to be so rather than opening nothing.
void OpenArchive(BrowserWindowInterface* browser, const base::FilePath& path);

// Has the archive side panel's "Open web archive..." open archives with
// OpenArchive(). Called once, when the browser starts.
void InstallArchiveOpener();

// Fills `receiver` with a factory serving the archive to `frame` -- or to the
// worker `render_process_id` hosts, if `frame` is null -- at the moment of the
// replay partition it is in. Every http and https request it makes goes
// through the factory, so the archived site keeps its own URLs and its own
// origin, and nothing reaches the network. Call only where
// ServesFromArchive() said so.
//
// `passthrough` takes what the archive has no business answering -- the
// browser's own chrome:// pages and furniture, which are no part of any
// capture and would only be broken by being refused.
void BindFactory(
    content::RenderFrameHost* frame,
    int render_process_id,
    mojo::PendingReceiver<network::mojom::URLLoaderFactory> receiver,
    mojo::PendingRemote<network::mojom::URLLoaderFactory> passthrough);

// As BindFactory(), for a factory that belongs to the replay partition
// `config` as a whole rather than to a frame or a process: the one a service
// worker's script is fetched through, before the worker has a process. What
// it asks for goes in the log of the tab replaying in `config`.
void BindFactoryForPartition(
    const content::StoragePartitionConfig& config,
    mojo::PendingReceiver<network::mojom::URLLoaderFactory> receiver,
    mojo::PendingRemote<network::mojom::URLLoaderFactory> passthrough);

// Forgets the archive the factories above opened, which is otherwise kept for
// the life of the process: one a test opened must not outlive its threads.
void ResetArchiveForTesting();

}  // namespace wacz_replay

#endif  // CHROME_BROWSER_WACZ_REPLAY_H_
