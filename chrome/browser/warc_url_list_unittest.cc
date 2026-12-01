// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/warc_url_list.h"

#include <vector>

#include "testing/gtest/include/gtest/gtest.h"
#include "url/gurl.h"

namespace warc_url_list {
namespace {

TEST(WarcUrlListTest, ReadsAListAsPastedOneToALine) {
  EXPECT_EQ((std::vector<GURL>{GURL("https://nytimes.com/"),
                               GURL("https://www.bbc.com/news"),
                               GURL("http://localhost:8000/a?b=1")}),
            Parse("nytimes.com\n  www.bbc.com/news\r\n"
                  "http://localhost:8000/a?b=1\n"));
}

// What a person asks the assistant: the addresses, and not the words round
// them, nor the punctuation a sentence puts on them.
TEST(WarcUrlListTest, FindsTheAddressesInASentence) {
  EXPECT_EQ((std::vector<GURL>{GURL("https://nytimes.com/"),
                               GURL("https://bbc.com/"),
                               GURL("https://lemonde.fr/")}),
            Parse("Please archive nytimes.com, bbc.com and (lemonde.fr)."));
}

TEST(WarcUrlListTest, AWordIsNotAnAddressWithoutARealDomain) {
  EXPECT_TRUE(Parse("archive e.g. etc. localhost the.list foo").empty());
  EXPECT_TRUE(Parse("ftp://example.com/ file:///etc/passwd").empty());
}

TEST(WarcUrlListTest, EachAddressOnce) {
  EXPECT_EQ((std::vector<GURL>{GURL("https://nytimes.com/")}),
            Parse("nytimes.com https://www.nytimes.com/ NYTIMES.COM"));
}

TEST(WarcUrlListTest, SameAddressIsTheSamePageAPersonMeans) {
  EXPECT_TRUE(SameAddress(GURL("https://nytimes.com/"),
                          GURL("http://www.nytimes.com")));
  EXPECT_TRUE(SameAddress(GURL("https://bbc.com/news/"),
                          GURL("https://www.bbc.com/news")));
  EXPECT_FALSE(SameAddress(GURL("https://nytimes.com/"),
                           GURL("https://nytimes.com/section/world")));
  EXPECT_FALSE(SameAddress(GURL("https://nytimes.com/"),
                           GURL("https://nytimes.com.evil.test/")));
  EXPECT_FALSE(SameAddress(GURL("https://example.com/?a=1"),
                           GURL("https://example.com/?a=2")));
  EXPECT_FALSE(SameAddress(GURL("https://example.com/"),
                           GURL("https://example.com:8443/")));
}

}  // namespace
}  // namespace warc_url_list
