// SPDX-License-Identifier: GPL-3.0-only
// OpenRemote original portions only. Copyright (c) 2026 pepedd864.
// See LICENSE and NOTICE (GPLv3 section 7(b) attribution). No warranty.
// Third-party materials retain their own licenses. See THIRD_PARTY.md.

#ifndef OPENREMOTE_NATIVE_REMOTE_HOST_GUARD_H_
#define OPENREMOTE_NATIVE_REMOTE_HOST_GUARD_H_

#include <flutter/encodable_value.h>

#include <atomic>
#include <functional>
#include <thread>

namespace openremote_native {

// Windows parity for the Linux local-takeover watcher + guard window
// (linux_takeover.cpp). Runs on its own thread with a message pump:
//
//   - WH_KEYBOARD_LL / WH_MOUSE_LL hooks watch physical input. Events our
//     own SendInput injection produced carry the *_INJECTED flag and are
//     ignored, exactly like the evdev watcher ignores uinput devices.
//     Physical activity emits {"kind":"host-takeover","active":true} so
//     the agent drops remote input, and "active":false after 5s idle.
//   - The panic chord Ctrl+Alt+F12 emits {"kind":"host-panic"}, which
//     ends the session immediately (the F12 keydown is swallowed).
//   - An always-on-top (WS_EX_TOPMOST | WS_EX_NOACTIVATE) guard window is
//     pinned to the primary work area's bottom-right corner. It shows a
//     "being controlled" card with collapse and disconnect buttons, and
//     collapses to a half-offscreen ball on the right edge. The
//     disconnect button emits {"kind":"host-panic"}.
//
// All events go through the EmitFn given to Start (the pipe writer to
// the agent), which is safe to call from any thread.
class HostGuard {
 public:
  using EmitFn = std::function<void(const flutter::EncodableMap&)>;

  HostGuard();
  ~HostGuard();

  HostGuard(const HostGuard&) = delete;
  HostGuard& operator=(const HostGuard&) = delete;

  void Start(EmitFn emit);
  void Stop();

 private:
  void Run();

  EmitFn emit_;
  std::thread thread_;
  std::atomic<bool> started_{false};
  std::atomic<unsigned long> thread_id_{0};
  std::atomic<void*> hwnd_{nullptr};  // HWND, stored so Stop can post WM_CLOSE.
};

}  // namespace openremote_native

#endif  // OPENREMOTE_NATIVE_REMOTE_HOST_GUARD_H_
