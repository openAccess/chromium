// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/tab_page_log.h"

#include <memory>
#include <string>
#include <vector>

#include "base/memory/raw_ptr.h"
#include "chrome/test/base/chrome_render_view_host_test_harness.h"
#include "content/public/browser/navigation_controller.h"
#include "content/public/browser/web_contents.h"
#include "content/public/test/navigation_simulator.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "ui/base/page_transition_types.h"
#include "url/gurl.h"

namespace {

// Hears what the tab under test logs, and nothing from any other.
class Listener : public TabPageLog::Observer {
 public:
  explicit Listener(content::WebContents* web_contents)
      : web_contents_(web_contents) {
    TabPageLog::AddObserver(this);
  }
  ~Listener() override { TabPageLog::RemoveObserver(this); }

  void OnPageLogged(content::WebContents* web_contents,
                    const TabPageLog::Page& page) override {
    if (web_contents == web_contents_) {
      heard_.push_back(page);
    }
  }

  const std::vector<TabPageLog::Page>& heard() const { return heard_; }

 private:
  const raw_ptr<content::WebContents> web_contents_;
  std::vector<TabPageLog::Page> heard_;
};

class TabPageLogTest : public ChromeRenderViewHostTestHarness {
 protected:
  void SetUp() override {
    ChromeRenderViewHostTestHarness::SetUp();
    TabPageLog::Start(web_contents());
  }

  TabPageLog& log() { return *TabPageLog::FromWebContents(web_contents()); }

  // Types `url` into the address bar.
  void Type(const GURL& url) {
    std::unique_ptr<content::NavigationSimulator> navigation =
        content::NavigationSimulator::CreateBrowserInitiated(url,
                                                             web_contents());
    navigation->SetTransition(ui::PageTransitionFromInt(
        ui::PAGE_TRANSITION_TYPED | ui::PAGE_TRANSITION_FROM_ADDRESS_BAR));
    navigation->Commit();
  }

  // Follows a link on the page to `url`.
  void Follow(const GURL& url) {
    content::NavigationSimulator::NavigateAndCommitFromDocument(url,
                                                                main_rfh());
  }
};

TEST_F(TabPageLogTest, ListsEachPageWithHowItWasReached) {
  Type(GURL("https://news.test/"));
  Follow(GURL("https://news.test/story"));

  ASSERT_EQ(2u, log().pages().size());
  const TabPageLog::Page& typed = log().pages()[0];
  EXPECT_EQ(1, typed.number);
  EXPECT_EQ(GURL("https://news.test/"), typed.url);
  EXPECT_TRUE(typed.transition & ui::PAGE_TRANSITION_FROM_ADDRESS_BAR);
  EXPECT_LE(typed.start, typed.committed);

  const TabPageLog::Page& followed = log().pages()[1];
  EXPECT_EQ(2, followed.number);
  EXPECT_EQ(GURL("https://news.test/story"), followed.url);
  EXPECT_TRUE(ui::PageTransitionCoreTypeIs(followed.transition,
                                           ui::PAGE_TRANSITION_LINK));
  EXPECT_LE(typed.committed, followed.start);
}

// A redirect is the way to a page, not a page of its own; the page lists the
// addresses it went through, as the requests for them asked for them.
TEST_F(TabPageLogTest, ARedirectIsOnePageThroughBothAddresses) {
  std::unique_ptr<content::NavigationSimulator> navigation =
      content::NavigationSimulator::CreateBrowserInitiated(
          GURL("http://news.test/"), web_contents());
  navigation->Start();
  navigation->Redirect(GURL("https://www.news.test/#top"));
  navigation->Commit();

  ASSERT_EQ(1u, log().pages().size());
  EXPECT_EQ(GURL("https://www.news.test/#top"), log().pages()[0].url);
  EXPECT_EQ((std::vector<GURL>{GURL("http://news.test/"),
                               GURL("https://www.news.test/")}),
            log().pages()[0].addresses);
}

TEST_F(TabPageLogTest, ASameDocumentNavigationStaysOnThePage) {
  Type(GURL("https://news.test/"));
  std::unique_ptr<content::NavigationSimulator> navigation =
      content::NavigationSimulator::CreateRendererInitiated(
          GURL("https://news.test/#comments"), main_rfh());
  navigation->CommitSameDocument();

  EXPECT_EQ(1u, log().pages().size());
}

// A site that runs as one document -- YouTube going from video to video --
// changes its address without loading a document; each address is a page.
TEST_F(TabPageLogTest, AnotherAddressInTheSameDocumentIsAnotherPage) {
  Type(GURL("https://video.test/"));
  std::unique_ptr<content::NavigationSimulator> navigation =
      content::NavigationSimulator::CreateRendererInitiated(
          GURL("https://video.test/watch?v=abc"), main_rfh());
  navigation->CommitSameDocument();

  ASSERT_EQ(2u, log().pages().size());
  EXPECT_EQ(GURL("https://video.test/watch?v=abc"), log().pages()[1].url);
  // Its document is fetched at its own address, while archiving.
  EXPECT_EQ(std::vector<GURL>{GURL("https://video.test/watch?v=abc")},
            log().pages()[1].addresses);
}

TEST_F(TabPageLogTest, OnlyWhatAnArchiveCouldHoldIsAPage) {
  Type(GURL("data:text/html,nothing"));
  EXPECT_TRUE(log().pages().empty());
}

TEST_F(TabPageLogTest, ThePageTakesTheTitleItSets) {
  Listener listener(web_contents());
  Type(GURL("https://news.test/"));
  EXPECT_EQ(u"", log().pages().back().title);

  web_contents()->UpdateTitleForEntry(
      web_contents()->GetController().GetLastCommittedEntry(), u"The News");

  EXPECT_EQ(u"The News", log().pages().back().title);
  // Told once as it began, and again as it took its title.
  ASSERT_EQ(2u, listener.heard().size());
  EXPECT_EQ(1, listener.heard()[1].number);
  EXPECT_EQ(u"The News", listener.heard()[1].title);
}

TEST_F(TabPageLogTest, StoppingKeepsThePagesButAddsNoMore) {
  Type(GURL("https://news.test/"));
  log().Stop();
  Type(GURL("https://elsewhere.test/"));

  ASSERT_EQ(1u, log().pages().size());
  EXPECT_EQ(GURL("https://news.test/"), log().pages()[0].url);
}

// As a capture resumes after a pause: the pages gone to while paused are not
// the archive's, and the numbering carries on from those before.
TEST_F(TabPageLogTest, StartingAgainAddsToThePagesKept) {
  Type(GURL("https://news.test/"));
  log().Stop();
  Type(GURL("https://private.test/"));
  TabPageLog::Start(web_contents());
  Type(GURL("https://elsewhere.test/"));

  ASSERT_EQ(2u, log().pages().size());
  EXPECT_EQ(GURL("https://elsewhere.test/"), log().pages()[1].url);
  EXPECT_EQ(2, log().pages()[1].number);
}

}  // namespace
