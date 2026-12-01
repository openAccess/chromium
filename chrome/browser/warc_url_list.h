// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_WARC_URL_LIST_H_
#define CHROME_BROWSER_WARC_URL_LIST_H_

#include <string_view>
#include <vector>

#include "url/gurl.h"

// Lists of web addresses to archive, as a person writes them: pasted into the
// archive panel one to a line, or named in what they ask its assistant.
namespace warc_url_list {

// The web addresses `text` names, in the order it names them and each once.
//
// Read the way a person writes them rather than the way a browser takes them:
// split at spaces, line breaks and commas, with the punctuation a sentence
// puts round an address -- quotes, brackets, a closing full stop -- taken off.
// An address written without a scheme is taken as https, which is what a site
// is reached at; "nytimes.com" is https://nytimes.com/. But without a scheme a
// word only counts as an address if its host ends in a real registry
// (".com", ".co.uk"...), so that "archive", "e.g." and "etc." are not taken
// for hosts. With one, any http or https URL counts, a local test server's
// included.
std::vector<GURL> Parse(std::string_view text);

// Whether `a` and `b` are the same address as a person means it: the same
// host -- "www." or not -- path and query, by http or https. "nytimes.com"
// and https://www.nytimes.com/ are the same address; nytimes.com/section/world
// is another.
bool SameAddress(const GURL& a, const GURL& b);

}  // namespace warc_url_list

#endif  // CHROME_BROWSER_WARC_URL_LIST_H_
