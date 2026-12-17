// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_PRESENTATION_SWITCHES_H_
#define CHROME_BROWSER_PRESENTATION_SWITCHES_H_

namespace base {
class CommandLine;
}  // namespace base

// What a page is told of the machine. As Brave does, what identifies it --
// the processors, a canvas, WebGL or audio read back, the plugin list, the
// screen's size -- comes out differently for each site and at each start,
// while a site sees the same all session (blink's core/frame/farbling.h); and
// network information (navigator.connection) is left out.
//
// Adds to `command_line`, a page process's, which content has already given
// the browser's own switches: --farbling-key, unless the browser was started
// with one -- given empty, it turns the varying off -- made once at the
// browser's start and the same for every page process; and
// NetworkInformationApi to --disable-blink-features. Neither goes on the
// browser's own command line, where --disable-blink-features would bring up
// the bar that warns of an unsupported flag.
void AddPresentationSwitches(base::CommandLine* command_line);

#endif  // CHROME_BROWSER_PRESENTATION_SWITCHES_H_
