// SPDX-License-Identifier: GPL-3.0-only
// OpenRemote original portions only. Copyright (c) 2026 pepedd864.
// See LICENSE and NOTICE (GPLv3 section 7(b) attribution). No warranty.
// Third-party materials retain their own licenses. See THIRD_PARTY.md.

// Wayland CLIPBOARD text bridge (supports clipboard-v1 and clipboard-v2).
// Wayland clients cannot read or set the selection directly, so this uses the
// external wl-copy/wl-paste helpers (wl-clipboard package), which talk to the
// compositor's data-control protocol. Text only, matching the X11 bridge.
#pragma once

#include "linux_json.h"

#include <string>

namespace openremote_linux {

class WaylandClipboard {
 public:
  WaylandClipboard();
  ~WaylandClipboard();

  WaylandClipboard(const WaylandClipboard&) = delete;
  WaylandClipboard& operator=(const WaylandClipboard&) = delete;

  bool Start(const std::string& display_name = {});
  void Stop();

  // Synchronous request/reply helpers matching hostio clipboard protocols.
  JsonObject HandleV1(const JsonObject& clip);
  JsonObject HandleV2(const JsonObject& rich_clip);

 private:
  struct Impl;
  Impl* impl_ = nullptr;
};

}  // namespace openremote_linux
