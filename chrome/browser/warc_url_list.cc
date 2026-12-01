// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/warc_url_list.h"

#include <algorithm>
#include <string>

#include "base/strings/strcat.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"
#include "net/base/registry_controlled_domains/registry_controlled_domain.h"

namespace warc_url_list {

namespace {

// What a sentence puts round an address: quotes and brackets on either side,
// and after it the punctuation that ends a clause.
constexpr char kSurrounding[] = "\"'`<>()[]{}";
constexpr char kTrailing[] = ".,;:!?";

std::string_view WithoutWww(std::string_view host) {
  return host.starts_with("www.") ? host.substr(4) : host;
}

std::string_view WithoutTrailingSlash(std::string_view path) {
  return path.ends_with('/') ? path.substr(0, path.size() - 1) : path;
}

}  // namespace

std::vector<GURL> Parse(std::string_view text) {
  std::vector<GURL> urls;
  for (std::string_view word : base::SplitStringPiece(
           text, " \t\r\n,", base::TRIM_WHITESPACE,
           base::SPLIT_WANT_NONEMPTY)) {
    // Brackets, then what ends the sentence, then brackets again: "(see
    // bbc.com)." comes to bbc.com.
    word = base::TrimString(word, kSurrounding, base::TRIM_ALL);
    word = base::TrimString(word, kTrailing, base::TRIM_TRAILING);
    word = base::TrimString(word, kSurrounding, base::TRIM_ALL);
    if (word.empty()) {
      continue;
    }
    const bool has_scheme = word.find("://") != std::string_view::npos;
    const GURL url(has_scheme ? std::string(word)
                              : base::StrCat({"https://", word}));
    if (!url.is_valid() || !url.SchemeIsHTTPOrHTTPS() || !url.has_host()) {
      continue;
    }
    if (!has_scheme &&
        !net::registry_controlled_domains::HostHasRegistryControlledDomain(
            url.host(),
            net::registry_controlled_domains::EXCLUDE_UNKNOWN_REGISTRIES,
            net::registry_controlled_domains::EXCLUDE_PRIVATE_REGISTRIES)) {
      continue;
    }
    if (std::ranges::none_of(
            urls, [&](const GURL& held) { return SameAddress(held, url); })) {
      urls.push_back(url);
    }
  }
  return urls;
}

bool SameAddress(const GURL& a, const GURL& b) {
  if (!a.is_valid() || !b.is_valid() || !a.SchemeIsHTTPOrHTTPS() ||
      !b.SchemeIsHTTPOrHTTPS()) {
    return false;
  }
  // A port written out is part of the address; the scheme's own is not, and
  // GURL leaves it out, so http and https at their usual ports agree.
  const auto port = [](const GURL& url) {
    return url.has_port() ? url.IntPort() : 0;
  };
  return WithoutWww(a.host()) == WithoutWww(b.host()) && port(a) == port(b) &&
         WithoutTrailingSlash(a.path()) == WithoutTrailingSlash(b.path()) &&
         a.query() == b.query();
}

}  // namespace warc_url_list
