// SPDX-License-Identifier: GPL-3.0-only
// OpenRemote original portions only. Copyright (c) 2026 pepedd864.
// See LICENSE and NOTICE (GPLv3 section 7(b) attribution). No warranty.
// Third-party materials retain their own licenses. See THIRD_PARTY.md.

#include "remote_host_guard.h"

#include "remote_channel_internal.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>

namespace openremote_native {
namespace {

using channel_internal::V;

struct GuardState {
  HWND hwnd = nullptr;
  bool ball = false;
  HHOOK keyboard_hook = nullptr;
  HHOOK mouse_hook = nullptr;
  std::atomic<int64_t> last_activity_ms{0};
  std::atomic<bool> takeover_active{false};
  std::atomic<bool> panic_pending{false};
  HostGuard::EmitFn emit;
  UINT dpi = 96;
};

thread_local GuardState* current_state = nullptr;

int Scaled(const GuardState& state, int value) {
  return MulDiv(value, static_cast<int>(state.dpi), 96);
}

void EmitTakeover(GuardState& state, bool active) {
  if (!state.emit) return;
  state.emit({{V("kind"), V("host-takeover")},
              {V("active"), flutter::EncodableValue(active)}});
}

void EmitPanic(GuardState& state) {
  if (!state.emit) return;
  state.emit({{V("kind"), V("host-panic")}});
}

// 200ms tick: turn hook-recorded activity into takeover start/end edges
// and fire a queued panic. Keeping the work here leaves the hook
// procedures with nothing but an atomic store.
void Tick(GuardState& state) {
  if (state.panic_pending.exchange(false)) {
    channel_internal::RemoteLog("host guard: panic chord/button");
    EmitPanic(state);
    return;
  }
  const int64_t last = state.last_activity_ms.load();
  if (last == 0) return;
  const int64_t now = static_cast<int64_t>(::GetTickCount64());
  if (!state.takeover_active.load() && now - last < 5000) {
    state.takeover_active = true;
    channel_internal::RemoteLog("host guard: local takeover start");
    EmitTakeover(state, true);
  } else if (state.takeover_active.load() && now - last >= 5000) {
    state.takeover_active = false;
    channel_internal::RemoteLog("host guard: local takeover end");
    EmitTakeover(state, false);
  }
}

LRESULT CALLBACK KeyboardProc(int code, WPARAM wparam, LPARAM lparam) {
  GuardState* state = current_state;
  if (state && code == HC_ACTION &&
      (wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN)) {
    const auto* key = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lparam);
    // Remote input replayed through SendInput arrives injected; only
    // physically pressed keys count as local activity.
    if (!(key->flags & LLKHF_INJECTED)) {
      const bool ctrl = (::GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
      const bool alt = (::GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
      if (key->vkCode == VK_F12 && ctrl && alt) {
        state->panic_pending = true;
        return 1;  // Swallow the chord's F12.
      }
      state->last_activity_ms = static_cast<int64_t>(::GetTickCount64());
    }
  }
  return ::CallNextHookEx(nullptr, code, wparam, lparam);
}

LRESULT CALLBACK MouseProc(int code, WPARAM wparam, LPARAM lparam) {
  GuardState* state = current_state;
  if (state && code == HC_ACTION) {
    const auto* mouse = reinterpret_cast<const MSLLHOOKSTRUCT*>(lparam);
    if (!(mouse->flags & LLMHF_INJECTED)) {
      switch (wparam) {
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN:
        case WM_MBUTTONDOWN:
        case WM_XBUTTONDOWN:
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:
          state->last_activity_ms = static_cast<int64_t>(::GetTickCount64());
          break;
        default:
          break;
      }
    }
  }
  return ::CallNextHookEx(nullptr, code, wparam, lparam);
}

RECT WorkArea() {
  RECT work{0, 0, 0, 0};
  if (::SystemParametersInfo(SPI_GETWORKAREA, 0, &work, 0)) return work;
  POINT origin{0, 0};
  HMONITOR monitor = ::MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
  MONITORINFO info{};
  info.cbSize = sizeof(info);
  if (monitor && ::GetMonitorInfo(monitor, &info)) return info.rcWork;
  return RECT{0, 0, ::GetSystemMetrics(SM_CXSCREEN), ::GetSystemMetrics(SM_CYSCREEN)};
}

// Position the single guard window as the card (bottom-right, 16px
// margins) or as the ball (half off the right edge).
void Layout(GuardState& state) {
  if (!state.hwnd) return;
  const RECT work = WorkArea();
  if (state.ball) {
    const int size = Scaled(state, 36);
    ::SetWindowPos(state.hwnd, HWND_TOPMOST, work.right - size / 2,
                   work.bottom - size - Scaled(state, 16), size, size,
                   SWP_NOACTIVATE | SWP_SHOWWINDOW);
  } else {
    const int width = Scaled(state, 260);
    const int height = Scaled(state, 44);
    ::SetWindowPos(state.hwnd, HWND_TOPMOST,
                   work.right - width - Scaled(state, 16),
                   work.bottom - height - Scaled(state, 16), width, height,
                   SWP_NOACTIVATE | SWP_SHOWWINDOW);
  }
}

HFONT MakeFont(const GuardState& state, int pixel_size, bool bold) {
  return ::CreateFontW(-Scaled(state, pixel_size), 0, 0, 0,
                       bold ? FW_BOLD : FW_NORMAL, FALSE, FALSE, FALSE,
                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                       CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
                       DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei");
}

void DrawWarningTriangle(HDC dc, const GuardState& state, int center_x,
                         int center_y, int half_width, int half_height,
                         int font_size) {
  POINT points[] = {{center_x, center_y - half_height},
                    {center_x - half_width, center_y + half_height},
                    {center_x + half_width, center_y + half_height}};
  HBRUSH brush = ::CreateSolidBrush(RGB(250, 204, 21));
  HPEN pen = ::CreatePen(PS_SOLID, 1, RGB(250, 204, 21));
  HGDIOBJ old_brush = ::SelectObject(dc, brush);
  HGDIOBJ old_pen = ::SelectObject(dc, pen);
  ::Polygon(dc, points, 3);
  ::SelectObject(dc, old_brush);
  ::SelectObject(dc, old_pen);
  ::DeleteObject(brush);
  ::DeleteObject(pen);
  HFONT font = MakeFont(state, font_size, true);
  HGDIOBJ old_font = ::SelectObject(dc, font);
  ::SetBkMode(dc, TRANSPARENT);
  ::SetTextColor(dc, RGB(20, 20, 20));
  RECT text_rect{center_x - half_width, center_y - half_height,
                 center_x + half_width, center_y + half_height};
  ::DrawTextW(dc, L"!", 1, &text_rect,
              DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
  ::SelectObject(dc, old_font);
  ::DeleteObject(font);
}

RECT DisconnectRect(const GuardState& state, int width, int height) {
  const int button_width = Scaled(state, 74);
  const int button_height = Scaled(state, 28);
  return RECT{width - Scaled(state, 12) - button_width,
              (height - button_height) / 2,
              width - Scaled(state, 12),
              (height + button_height) / 2};
}

RECT TriangleRect(const GuardState& state, int height) {
  return RECT{0, 0, Scaled(state, 44), height};
}

void DrawLabel(HDC dc, const wchar_t* text, RECT rect, int pixel_size,
              bool bold, COLORREF color, UINT format) {
  HFONT font = MakeFont(*current_state, pixel_size, bold);
  HGDIOBJ old_font = ::SelectObject(dc, font);
  ::SetBkMode(dc, TRANSPARENT);
  ::SetTextColor(dc, color);
  ::DrawTextW(dc, text, -1, &rect, format);
  ::SelectObject(dc, old_font);
  ::DeleteObject(font);
}

void PaintCard(HDC dc, GuardState& state, int width, int height) {
  HBRUSH background = ::CreateSolidBrush(RGB(32, 36, 43));
  HPEN border = ::CreatePen(PS_SOLID, 1, RGB(74, 84, 104));
  HGDIOBJ old_brush = ::SelectObject(dc, background);
  HGDIOBJ old_pen = ::SelectObject(dc, border);
  const int radius = Scaled(state, 22);
  ::RoundRect(dc, 0, 0, width, height, radius, radius);
  ::SelectObject(dc, old_brush);
  ::SelectObject(dc, old_pen);
  ::DeleteObject(background);
  ::DeleteObject(border);

  DrawWarningTriangle(dc, state, Scaled(state, 22), height / 2,
                      Scaled(state, 11), Scaled(state, 10), 11);

  DrawLabel(dc, L"正在被远程控制",
           RECT{Scaled(state, 42), 0, width - Scaled(state, 92), height},
           13, true, RGB(255, 255, 255),
           DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

  const RECT button = DisconnectRect(state, width, height);
  HBRUSH red = ::CreateSolidBrush(RGB(220, 38, 38));
  HPEN red_pen = ::CreatePen(PS_SOLID, 1, RGB(220, 38, 38));
  old_brush = ::SelectObject(dc, red);
  old_pen = ::SelectObject(dc, red_pen);
  const int button_radius = Scaled(state, 14);
  ::RoundRect(dc, button.left, button.top, button.right, button.bottom,
              button_radius, button_radius);
  ::SelectObject(dc, old_brush);
  ::SelectObject(dc, old_pen);
  ::DeleteObject(red);
  ::DeleteObject(red_pen);
  DrawLabel(dc, L"断开连接", button, 12, true, RGB(255, 255, 255),
           DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
}

void PaintBall(HDC dc, GuardState& state, int width, int height) {
  HBRUSH background = ::CreateSolidBrush(RGB(32, 36, 43));
  HPEN border = ::CreatePen(PS_SOLID, 1, RGB(74, 84, 104));
  HGDIOBJ old_brush = ::SelectObject(dc, background);
  HGDIOBJ old_pen = ::SelectObject(dc, border);
  ::Ellipse(dc, 0, 0, width, height);
  ::SelectObject(dc, old_brush);
  ::SelectObject(dc, old_pen);
  ::DeleteObject(background);
  ::DeleteObject(border);
  DrawWarningTriangle(dc, state, width / 2, height / 2 - Scaled(state, 1),
                      Scaled(state, 9), Scaled(state, 8), 10);
}

void Paint(HWND hwnd, GuardState& state) {
  PAINTSTRUCT paint{};
  HDC dc = ::BeginPaint(hwnd, &paint);
  RECT client{};
  ::GetClientRect(hwnd, &client);
  const int width = client.right - client.left;
  const int height = client.bottom - client.top;
  if (width > 0 && height > 0 && dc) {
    HDC memory = ::CreateCompatibleDC(dc);
    HBITMAP bitmap = ::CreateCompatibleBitmap(dc, width, height);
    HGDIOBJ old_bitmap = ::SelectObject(memory, bitmap);
    if (state.ball) {
      PaintBall(memory, state, width, height);
    } else {
      PaintCard(memory, state, width, height);
    }
    ::BitBlt(dc, 0, 0, width, height, memory, 0, 0, SRCCOPY);
    ::SelectObject(memory, old_bitmap);
    ::DeleteObject(bitmap);
    ::DeleteDC(memory);
  }
  ::EndPaint(hwnd, &paint);
}

LRESULT CALLBACK GuardWndProc(HWND hwnd, UINT message, WPARAM wparam,
                              LPARAM lparam) {
  GuardState* state = current_state;
  switch (message) {
    case WM_TIMER:
      if (state) Tick(*state);
      return 0;
    case WM_PAINT:
      if (state) Paint(hwnd, *state);
      return 0;
    case WM_LBUTTONDOWN: {
      if (!state) break;
      const int x = static_cast<int>(static_cast<short>(LOWORD(lparam)));
      const int y = static_cast<int>(static_cast<short>(HIWORD(lparam)));
      const POINT point{x, y};
      if (state->ball) {
        state->ball = false;
        Layout(*state);
        ::InvalidateRect(hwnd, nullptr, TRUE);
        return 0;
      }
      RECT client{};
      ::GetClientRect(hwnd, &client);
      const int width = client.right - client.left;
      const int height = client.bottom - client.top;
      const RECT disconnect = DisconnectRect(*state, width, height);
      const RECT triangle = TriangleRect(*state, height);
      if (::PtInRect(&client, point) && ::PtInRect(&disconnect, point)) {
        state->panic_pending = true;
        state->ball = true;  // Immediate visual feedback; Finish removes us.
        Layout(*state);
        ::InvalidateRect(hwnd, nullptr, TRUE);
      } else if (::PtInRect(&triangle, point)) {
        state->ball = true;
        Layout(*state);
        ::InvalidateRect(hwnd, nullptr, TRUE);
      }
      return 0;
    }
    case WM_CLOSE:
      ::DestroyWindow(hwnd);
      return 0;
    case WM_DESTROY:
      ::KillTimer(hwnd, 1);
      ::PostQuitMessage(0);
      return 0;
    default:
      break;
  }
  return ::DefWindowProcW(hwnd, message, wparam, lparam);
}

}  // namespace

HostGuard::HostGuard() = default;

HostGuard::~HostGuard() { Stop(); }

void HostGuard::Start(EmitFn emit) {
  if (started_.exchange(true)) return;
  emit_ = std::move(emit);
  thread_ = std::thread(&HostGuard::Run, this);
}

void HostGuard::Stop() {
  if (started_.exchange(false)) {
    if (HWND hwnd = static_cast<HWND>(hwnd_.load())) {
      ::PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }
    if (DWORD id = static_cast<DWORD>(thread_id_.load())) {
      ::PostThreadMessageW(id, WM_QUIT, 0, 0);
    }
  }
  if (thread_.joinable()) thread_.join();
}

void HostGuard::Run() {
  thread_id_ = ::GetCurrentThreadId();
  GuardState state;
  state.emit = emit_;
  state.dpi = ::GetDpiForSystem();
  current_state = &state;

  // Force this thread's message queue into existence for the hooks.
  MSG ignored{};
  ::PeekMessageW(&ignored, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

  WNDCLASSEXW window_class{};
  window_class.cbSize = sizeof(window_class);
  window_class.style = CS_HREDRAW | CS_VREDRAW;
  window_class.lpfnWndProc = GuardWndProc;
  window_class.hInstance = ::GetModuleHandleW(nullptr);
  window_class.hCursor = ::LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW
  window_class.lpszClassName = L"OpenRemoteHostGuard";
  ::RegisterClassExW(&window_class);  // Already-registered is fine.

  HWND hwnd = ::CreateWindowExW(
      WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
      window_class.lpszClassName, L"", WS_POPUP, 0, 0, Scaled(state, 260),
      Scaled(state, 44), nullptr, nullptr, window_class.hInstance, nullptr);
  state.hwnd = hwnd;
  hwnd_.store(hwnd);
  if (hwnd) {
    Layout(state);
    ::SetTimer(hwnd, 1, 200, nullptr);
  } else {
    channel_internal::RemoteLog("host guard window creation failed");
  }

  // The hook procedures live in this DLL, so hMod must be this module's
  // handle (resolved from a procedure address). Passing the exe handle
  // makes SetWindowsHookEx succeed yet never call the procedures.
  HMODULE hook_module = nullptr;
  ::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&KeyboardProc), &hook_module);
  state.keyboard_hook = ::SetWindowsHookExW(WH_KEYBOARD_LL, KeyboardProc,
                                            hook_module, 0);
  state.mouse_hook =
      ::SetWindowsHookExW(WH_MOUSE_LL, MouseProc, hook_module, 0);
  if (state.keyboard_hook && state.mouse_hook) {
    channel_internal::RemoteLog("host guard hooks installed");
  } else {
    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  "host guard hook install failed kb=%p mouse=%p err=%lu mod=%p",
                  reinterpret_cast<void*>(state.keyboard_hook),
                  reinterpret_cast<void*>(state.mouse_hook),
                  static_cast<unsigned long>(::GetLastError()),
                  reinterpret_cast<void*>(hook_module));
    channel_internal::RemoteLog(buf);
  }

  MSG message{};
  while (::GetMessageW(&message, nullptr, 0, 0) > 0) {
    ::TranslateMessage(&message);
    ::DispatchMessageW(&message);
  }

  if (state.keyboard_hook) ::UnhookWindowsHookEx(state.keyboard_hook);
  if (state.mouse_hook) ::UnhookWindowsHookEx(state.mouse_hook);
  if (hwnd) ::DestroyWindow(hwnd);
  hwnd_.store(nullptr);
  current_state = nullptr;
}

}  // namespace openremote_native
