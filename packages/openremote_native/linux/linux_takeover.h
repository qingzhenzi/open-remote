// SPDX-License-Identifier: GPL-3.0-only
// OpenRemote original portions only. Copyright (c) 2026 pepedd864.
// See LICENSE and NOTICE (GPLv3 section 7(b) attribution). No warranty.
// Third-party materials retain their own licenses. See THIRD_PARTY.md.

#pragma once

#include "linux_json.h"

#include <atomic>
#include <functional>
#include <thread>

namespace openremote_linux {

// Watches physical evdev devices (/dev/input/event*) so the person sitting
// at the host machine always wins over the remote viewer:
//
//   - any local key/pointer activity emits {"kind":"host-takeover",
//     "active":true} so the agent drops remote input, and an "active":false
//     after 5s of local idle resumes it;
//   - the panic chord Ctrl+Alt+F12 emits {"kind":"host-panic"} so the agent
//     ends the session immediately;
//   - switching the console VT away from the session's VT (e.g.
//     Ctrl+Alt+F3) emits {"kind":"host-vt-switch",...}, which the agent
//     treats like a panic for as long as a session is active.
//
// Portal/XTest-injected remote input never appears on evdev, so only real
// local input is seen. Our own uinput devices (direct-input fallback) are
// skipped by name. Reading evdev needs read access to /dev/input/event*
// (user in the "input" group); when unavailable a single
// {"kind":"host-takeover-unavailable"} is emitted instead.
class LocalTakeoverWatcher {
 public:
  using EmitFn = std::function<void(const JsonObject&)>;

  explicit LocalTakeoverWatcher(EmitFn emit);
  ~LocalTakeoverWatcher();

  LocalTakeoverWatcher(const LocalTakeoverWatcher&) = delete;
  LocalTakeoverWatcher& operator=(const LocalTakeoverWatcher&) = delete;

  void Start();
  void Stop();

 private:
  void Run();

  EmitFn emit_;
  std::thread thread_;
  std::atomic<bool> stop_{false};
};

// Runs the always-on-top "being controlled" guard window (see
// linux_takeover.cpp). Prints "PANIC" on stdout when its disconnect
// button is clicked. Spawned by the worker while a session is active.
int RunGuardWindow();

}  // namespace openremote_linux
