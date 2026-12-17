// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/presentation_switches.h"

#include <string>

#include "base/command_line.h"
#include "content/public/common/content_switches.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace {

base::CommandLine PageProcess() {
  base::CommandLine command_line(base::CommandLine::NO_PROGRAM);
  command_line.AppendSwitchASCII(switches::kProcessType,
                                 switches::kRendererProcess);
  return command_line;
}

TEST(PresentationSwitchesTest, EveryPageProcessHasTheStartsOneKey) {
  base::CommandLine first = PageProcess();
  base::CommandLine second = PageProcess();
  AddPresentationSwitches(&first);
  AddPresentationSwitches(&second);

  const std::string key = first.GetSwitchValueASCII("farbling-key");
  EXPECT_EQ(32u, key.size());  // 16 bytes, in hex.
  EXPECT_EQ(key, second.GetSwitchValueASCII("farbling-key"));
}

TEST(PresentationSwitchesTest, KeepsAKeyTheBrowserWasGiven) {
  base::CommandLine given = PageProcess();
  given.AppendSwitchASCII("farbling-key", "chosen");
  AddPresentationSwitches(&given);
  EXPECT_EQ("chosen", given.GetSwitchValueASCII("farbling-key"));

  // Empty turns the varying off, and stays empty.
  base::CommandLine off = PageProcess();
  off.AppendSwitchASCII("farbling-key", "");
  AddPresentationSwitches(&off);
  EXPECT_TRUE(off.HasSwitch("farbling-key"));
  EXPECT_EQ("", off.GetSwitchValueASCII("farbling-key"));
}

TEST(PresentationSwitchesTest, LeavesOutNetworkInformation) {
  base::CommandLine none = PageProcess();
  AddPresentationSwitches(&none);
  EXPECT_EQ("NetworkInformationApi",
            none.GetSwitchValueASCII(switches::kDisableBlinkFeatures));

  // Beside what the browser was told to disable, and only once.
  base::CommandLine others = PageProcess();
  others.AppendSwitchASCII(switches::kDisableBlinkFeatures, "Foo,Bar");
  AddPresentationSwitches(&others);
  AddPresentationSwitches(&others);
  EXPECT_EQ("Foo,Bar,NetworkInformationApi",
            others.GetSwitchValueASCII(switches::kDisableBlinkFeatures));

  base::CommandLine already = PageProcess();
  already.AppendSwitchASCII(switches::kDisableBlinkFeatures,
                            "NetworkInformationApi");
  AddPresentationSwitches(&already);
  EXPECT_EQ("NetworkInformationApi",
            already.GetSwitchValueASCII(switches::kDisableBlinkFeatures));
}

}  // namespace
