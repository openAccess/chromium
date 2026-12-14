// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef COMPONENTS_WARC_WACZ_PACKAGER_H_
#define COMPONENTS_WARC_WACZ_PACKAGER_H_

#include <map>
#include <optional>
#include <string>
#include <string_view>

#include "base/files/file_path.h"
#include "base/memory/scoped_refptr.h"
#include "components/warc/wacz_signer.h"

namespace warc {

// Packages the capture in `directory` -- the gzipped WARCs it wrote, and the
// page list beside them -- as a WACZ, and returns the WACZ's path.
//
// A capture is written as loose files because that is what survives being
// cut off: every record is complete as soon as it is written, where a ZIP is
// not readable until its directory is written at the end. Once the capture
// is over, the files are packaged into the one a web archive is passed
// around as, which anything that replays WACZ can open: Webrecorder's tools,
// and this browser.
//
// The WACZ is laid out as `wacz create` lays one out (WACZ 1.1.1): the WARCs
// stored, unchanged, under "archive/"; a CDXJ index of them, in the
// compressed blocks "indexes/index.cdx.gz" and their own index
// "indexes/index.idx"; the page list at "pages/pages.jsonl"; and a manifest,
// "datapackage.json", giving the SHA-256 of each, with the manifest's own in
// "datapackage-digest.json". `software` names what made it, for the
// manifest, and `title`, when not empty, what the person archiving called it.
//
// Files the embedder put in a subdirectory of the capture go in too, stored
// under the same path and listed in the manifest: "markdown/<page>.md", say,
// for each page's text. Only one directory down (deeper files are left
// alone), and not a directory named "archive", "indexes", "pages" or
// "records", nor anything hidden.
//
// With a `signer`, the archive is signed by it, twice:
// - Its records, which never change: "records/records.json" gives each
//   WARC's SHA-256 and size, the SHA-256 of each kPieceSize piece of it, the
//   index's files' SHA-256s, and the signer's maker(); and
//   "records/records-digest.json" its SHA-256, signed, naming it as "file"
//   rather than "path" (ArchiveSigner::SignedDigest). Both are listed in the
//   manifest. Renaming the archive, or adding text to it, leaves them as they
//   are, so they stay signed whoever does that.
// - Its manifest: "datapackage-digest.json" is signed as WACZ signs it, which
//   ReplayWeb.page checks. RewriteWacz() signs it again for the signer whose
//   records these are, and for no one else.
//
// It is named for the directory and written inside it -- "chrdl-20261118
// 093000/chrdl-20261118093000.wacz" -- under a temporary name until it is
// complete. It is then read back, and the WARCs it holds are deleted only
// once every one of them reads back byte for byte as it was, and the files
// from subdirectories with them (and the subdirectories, once empty); the
// loose page list likewise, once the one in the WACZ reads back as it was.
// Anything short
// of that, from an archive that ends partway through a record to a disk that
// fills, leaves the capture as it was and returns nullopt.
//
// Blocks, for as long as reading and copying the capture takes: a second or
// so for a few hundred megabytes.
std::optional<base::FilePath> PackageCapture(
    const base::FilePath& directory,
    std::string_view software,
    std::string_view title = {},
    scoped_refptr<const ArchiveSigner> signer = nullptr);

// Gives the WACZ at `wacz` the title `title` -- or none, if it is empty --
// keeping everything else it holds as it was. A ZIP cannot have an entry
// changed in place, so the WACZ is written afresh beside itself, read back as
// packaging reads one back, and only then put in place of the original.
// Returns false, leaving it as it was, if any of that fails.
//
// Blocks for as long as copying the WACZ takes.
bool RetitleWacz(const base::FilePath& wacz,
                 std::string_view title,
                 scoped_refptr<const ArchiveSigner> signer = nullptr);

// Rewrites the WACZ at `wacz` with `entries` -- each a path in the WACZ and
// what it holds -- in place of the entries of those paths, or added where it
// has none: a page list with each page's text, say, and each page's Markdown.
// The title becomes `title` if one is given, and stays as it was otherwise;
// everything else is kept, the archives and their index byte for byte. The
// archives, their index, their signed records and the manifest cannot be
// given. As RetitleWacz(), it is written afresh beside itself, read back --
// what was given with the rest -- and only then put in place of the original.
// Returns false, leaving it as it was, if any of that fails.
//
// The manifest is signed by `signer` only if the archive's records are
// signed by it, and the archives and index copied are the ones they give.
// Otherwise it's left unsigned: a signature on the manifest says its signer
// made the archive, and that was someone else. Their records stay signed.
//
// Blocks for as long as copying the WACZ takes.
bool RewriteWacz(const base::FilePath& wacz,
                 std::optional<std::string> title,
                 const std::map<std::string, std::string>& entries,
                 scoped_refptr<const ArchiveSigner> signer = nullptr);

}  // namespace warc

#endif  // COMPONENTS_WARC_WACZ_PACKAGER_H_
