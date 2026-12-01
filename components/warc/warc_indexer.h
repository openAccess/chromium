// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef COMPONENTS_WARC_WARC_INDEXER_H_
#define COMPONENTS_WARC_WARC_INDEXER_H_

#include <stdint.h>

#include <string>
#include <string_view>
#include <vector>

namespace base {
class File;
}  // namespace base

namespace warc {

// Indexing an archive: reading it once, front to back, to say where each
// record is, so that a replay can go straight to the one it wants.
//
// This writes what cdxj-indexer writes for a WACZ -- what `wacz create` runs
// -- so that an archive the browser packages is indexed as one packaged by
// the tooling would be, and a reader of either finds the same records under
// the same keys:
//
//   org,example)/a 20260910201354 {"url": "...", "offset": "594", ...}
//
// Records are taken as cdxj-indexer takes them: responses, revisits, and
// resources and metadata that are not a capture's own description of itself.
// A request is never a line of its own, but the response it is written beside
// takes from it what a lookup needs: its method and body, for a POST or PUT,
// and its referrer and cookie. A URL alone cannot tell one POST from another,
// so the key of such a response carries what was sent (see RequestKey()).

struct WarcIndex {
  WarcIndex();
  WarcIndex(WarcIndex&&);
  WarcIndex& operator=(WarcIndex&&);
  ~WarcIndex();

  // One line per record, in the order the records are in the file. Unsorted:
  // an index is sorted as a whole, across every archive it covers.
  std::vector<std::string> lines;

  // How much of the file is whole records. Short of the file's length when
  // the file ends partway through one, as a capture cut off by a crash does,
  // or holds bytes that are not a record at all. Nothing past this point is
  // indexed.
  uint64_t complete_length = 0;
};

// Indexes the gzipped WARC in `file`, which the index will name `filename`.
//
// Each record is expected in a gzip member of its own, which is what makes a
// ".warc.gz" something a record can be read out of without the records before
// it -- and what every line here points at. Only the start of each record is
// held in memory, however large it is.
WarcIndex IndexWarc(base::File& file, std::string_view filename);

}  // namespace warc

#endif  // COMPONENTS_WARC_WARC_INDEXER_H_
