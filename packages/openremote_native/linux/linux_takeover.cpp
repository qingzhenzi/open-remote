// SPDX-License-Identifier: GPL-3.0-only
// OpenRemote original portions only. Copyright (c) 2026 pepedd864.
// See LICENSE and NOTICE (GPLv3 section 7(b) attribution). No warranty.
// Third-party materials retain their own licenses. See THIRD_PARTY.md.

#include "linux_takeover.h"

#include <linux/input.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

#include <gtk/gtk.h>
#include <dlfcn.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <set>
#include <string>
#include <vector>

namespace openremote_linux {
namespace {

constexpr int kIdleResumeMs = 5000;
constexpr int kRescanMs = 5000;

bool HasBit(const std::vector<unsigned long>& bits, int code) {
  return bits.size() * 8 > static_cast<size_t>(code) && (bits[code / 8] >> (code % 8)) & 1UL;
}

bool NameContainsOpenRemote(const std::string& name) {
  const char* needle = "openremote";
  size_t nlen = std::strlen(needle);
  if (name.size() < nlen) return false;
  for (size_t i = 0; i + nlen <= name.size(); ++i) {
    bool eq = true;
    for (size_t j = 0; j < nlen; ++j) {
      if (std::tolower(static_cast<unsigned char>(name[i + j])) != needle[j]) {
        eq = false;
        break;
      }
    }
    if (eq) return true;
  }
  return false;
}

// Opens every readable evdev node that can produce keys or pointer motion,
// skipping our own virtual (uinput) devices. Returns path -> fd.
std::map<std::string, int> OpenDevices() {
  std::map<std::string, int> out;
  DIR* dir = ::opendir("/dev/input");
  if (!dir) return out;
  while (auto* ent = ::readdir(dir)) {
    const std::string base = ent->d_name;
    if (base.rfind("event", 0) != 0) continue;
    const std::string path = "/dev/input/" + base;
    const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) continue;
    std::vector<unsigned long> bits((EV_MAX + 63) / 64, 0);
    bool ok = ::ioctl(fd, EVIOCGBIT(0, bits.size() * sizeof(unsigned long)), bits.data()) >= 0 &&
              (HasBit(bits, EV_KEY) || HasBit(bits, EV_REL) || HasBit(bits, EV_ABS));
    char name[256] = {};
    if (ok && ::ioctl(fd, EVIOCGNAME(sizeof(name)), name) >= 0 && NameContainsOpenRemote(name)) {
      ok = false;  // our own uinput fallback device: remote input, not local
    }
    if (!ok) {
      ::close(fd);
      continue;
    }
    out[path] = fd;
  }
  ::closedir(dir);
  return out;
}

std::string ReadActiveVt() {
  std::ifstream in("/sys/class/tty/tty0/active");
  std::string s;
  if (in >> s) return s;
  return {};
}

bool IsLocalActivity(const input_event& ev) {
  if (ev.type == EV_REL) return true;
  if (ev.type == EV_KEY) return true;
  if (ev.type == EV_ABS) {
    return ev.code == ABS_X || ev.code == ABS_Y || ev.code == ABS_MT_POSITION_X ||
           ev.code == ABS_MT_POSITION_Y;
  }
  return false;
}

}  // namespace

LocalTakeoverWatcher::LocalTakeoverWatcher(EmitFn emit) : emit_(std::move(emit)) {}

LocalTakeoverWatcher::~LocalTakeoverWatcher() { Stop(); }

void LocalTakeoverWatcher::Start() {
  if (thread_.joinable()) return;
  stop_ = false;
  thread_ = std::thread([this] { Run(); });
}

void LocalTakeoverWatcher::Stop() {
  stop_ = true;
  if (thread_.joinable()) thread_.join();
}

void LocalTakeoverWatcher::Run() {
  auto devices = OpenDevices();
  if (devices.empty()) {
    emit_(JsonObject{{"kind", "host-takeover-unavailable"}});
  }
  std::set<int> down;  // currently pressed keys (for the panic chord)
  bool panic_latched = false;
  bool takeover = false;
  bool announced_unavailable = devices.empty();
  auto last_activity = std::chrono::steady_clock::now();
  auto last_scan = std::chrono::steady_clock::now();
  std::string session_vt = ReadActiveVt();  // baseline: the VT we started on

  while (!stop_) {
    const auto now = std::chrono::steady_clock::now();
    if (now - last_scan >= std::chrono::milliseconds(kRescanMs)) {
      last_scan = now;
      for (auto& [path, fd] : OpenDevices()) {
        if (!devices.count(path)) devices[path] = fd;
        else ::close(fd);
      }
    }

    std::vector<pollfd> pfds;
    std::vector<std::string> paths;
    for (auto& [path, fd] : devices) {
      pfds.push_back(pollfd{fd, POLLIN, 0});
      paths.push_back(path);
    }
    int ready = 0;
    if (!pfds.empty()) {
      ready = ::poll(pfds.data(), pfds.size(), 200);
    } else {
      ::usleep(200 * 1000);
    }

    if (ready > 0) {
      for (size_t i = 0; i < pfds.size(); ++i) {
        if (!(pfds[i].revents & POLLIN)) continue;
        const int fd = pfds[i].fd;
        input_event ev{};
        while (::read(fd, &ev, sizeof(ev)) == static_cast<ssize_t>(sizeof(ev))) {
          if (ev.type == EV_KEY) {
            if (ev.value == 1) {
              down.insert(ev.code);
            } else if (ev.value == 0) {
              down.erase(ev.code);
              if (ev.code == KEY_F12) panic_latched = false;
            }
            const bool ctrl = down.count(KEY_LEFTCTRL) || down.count(KEY_RIGHTCTRL);
            const bool alt = down.count(KEY_LEFTALT) || down.count(KEY_RIGHTALT);
            if (ctrl && alt && down.count(KEY_F12) && !panic_latched) {
              panic_latched = true;
              emit_(JsonObject{{"kind", "host-panic"}});
            }
          }
          if (IsLocalActivity(ev)) {
            last_activity = std::chrono::steady_clock::now();
            if (!takeover) {
              takeover = true;
              emit_(JsonObject{{"kind", "host-takeover"}, {"active", true}});
            }
          }
        }
      }
    } else if (devices.empty() && !announced_unavailable) {
      emit_(JsonObject{{"kind", "host-takeover-unavailable"}});
      announced_unavailable = true;
    }

    if (takeover && std::chrono::steady_clock::now() - last_activity >= std::chrono::milliseconds(kIdleResumeMs)) {
      takeover = false;
      emit_(JsonObject{{"kind", "host-takeover"}, {"active", false}});
    }

    // VT switch (Ctrl+Alt+Fx): the person at the console walked away from
    // the graphical session on purpose. The agent ends any active session.
    if (!session_vt.empty()) {
      const std::string cur = ReadActiveVt();
      if (!cur.empty() && cur != session_vt) {
        emit_(JsonObject{{"kind", "host-vt-switch"}, {"from", session_vt}, {"to", cur}});
        session_vt = cur;
      }
    }
  }

  for (auto& [path, fd] : devices) {
    (void)path;
    ::close(fd);
  }
}

namespace {

void OnGuardDisconnect(GtkButton*, gpointer) {
  std::fputs("PANIC\n", stdout);
  std::fflush(stdout);
  gtk_main_quit();
}

struct GuardWin {
  GtkWidget* window = nullptr;
  int right_margin = 16;
  int fallback_w = 360;
  int fallback_h = 64;
  bool layered = false;
  void (*set_margin)(GtkWindow*, int, int) = nullptr;  // gtk-layer-shell, if any
};

struct GuardUi {
  GuardWin card;
  GuardWin ball;
  int card_width = 360;
  bool animating = false;
};

void PlaceGuardWindow(GtkWidget* window, gpointer) {
  // Layer surfaces are positioned by the compositor (anchors+margins);
  // this only positions the toplevel fallback at the bottom-right,
  // honoring the (possibly animated, possibly negative) right margin.
  auto* win = static_cast<GuardWin*>(g_object_get_data(G_OBJECT(window), "guard-win"));
  if (!win || win->layered) return;
  GdkScreen* screen = gtk_widget_get_screen(window);
  const int sw = gdk_screen_get_width(screen);
  const int sh = gdk_screen_get_height(screen);
  int w = 0, h = 0;
  gtk_window_get_size(GTK_WINDOW(window), &w, &h);
  if (w <= 1 || h <= 1) {
    w = win->fallback_w;
    h = win->fallback_h;
  }
  gtk_window_move(GTK_WINDOW(window), sw - w - win->right_margin, sh - h - 16);
}

void OnGuardCollapse(GtkWidget*, gpointer data) {
  auto* ui = static_cast<GuardUi*>(data);
  // No margin animation: KWin mishandles rapid margin+resize on layer
  // surfaces. Instant swap between the two fixed-size surfaces: the
  // card (bottom-right, 16px margins) hides and the ball appears at
  // the right screen edge, half-poking outside it (margin -20).
  gtk_widget_hide(ui->card.window);
  gtk_widget_show(ui->ball.window);
}

void OnGuardExpand(GtkWidget*, gpointer data) {
  auto* ui = static_cast<GuardUi*>(data);
  gtk_widget_hide(ui->ball.window);
  gtk_widget_show(ui->card.window);
}

}  // namespace

namespace {

// gtk-layer-shell (wlr-layer-shell) used opportunistically: an OVERLAY
// layer surface is compositor-guaranteed above every toplevel, unlike
// _NET_WM_STATE_ABOVE which Wayland compositors may let activation
// override. Loaded at runtime so hosts without the library fall back to
// a keep-above toplevel.
struct LayerShellApi {
  void* handle = nullptr;
  void (*init_for_window)(GtkWindow*) = nullptr;
  void (*set_layer)(GtkWindow*, int) = nullptr;
  void (*set_keyboard_mode)(GtkWindow*, int) = nullptr;
  void (*set_anchor)(GtkWindow*, int, bool) = nullptr;
  void (*set_margin)(GtkWindow*, int, int) = nullptr;
};

LayerShellApi LoadLayerShell() {
  LayerShellApi api;
  api.handle = ::dlopen("libgtk-layer-shell.so.0", RTLD_NOW | RTLD_LOCAL);
  if (!api.handle) return api;
  api.init_for_window = reinterpret_cast<void (*)(GtkWindow*)>(::dlsym(api.handle, "gtk_layer_init_for_window"));
  api.set_layer = reinterpret_cast<void (*)(GtkWindow*, int)>(::dlsym(api.handle, "gtk_layer_set_layer"));
  api.set_keyboard_mode = reinterpret_cast<void (*)(GtkWindow*, int)>(::dlsym(api.handle, "gtk_layer_set_keyboard_mode"));
  api.set_anchor = reinterpret_cast<void (*)(GtkWindow*, int, bool)>(::dlsym(api.handle, "gtk_layer_set_anchor"));
  api.set_margin = reinterpret_cast<void (*)(GtkWindow*, int, int)>(::dlsym(api.handle, "gtk_layer_set_margin"));
  if (!api.init_for_window || !api.set_layer || !api.set_keyboard_mode || !api.set_anchor || !api.set_margin) {
    api = LayerShellApi{};
  }
  return api;
}

}  // namespace

int RunGuardWindow() {
  gtk_init(nullptr, nullptr);

  // Visual design: dark glass card anchored bottom-right, collapsible
  // to a small circular ball half-poking out of the right screen edge.
  // Card and ball are SEPARATE fixed-size layer surfaces: collapsing
  // never resizes a surface (only margins animate: slide out, swap,
  // slide in), which avoids compositor resize glitches.
  GtkCssProvider* css = gtk_css_provider_new();
  gtk_css_provider_load_from_data(css,
      "#openremote-guard { background: transparent; }"
      ".guard-card { background: rgba(18,22,30,0.94); border: 1px solid rgba(255,255,255,0.16);"
      " border-radius: 14px; padding: 12px 14px; box-shadow: 0 6px 24px rgba(0,0,0,0.45); }"
      ".guard-title { color: #ffffff; font-weight: 700; font-size: 15px; }"
      ".guard-sub { color: rgba(255,255,255,0.62); font-size: 11px; }"
      "button.disconnect { background: #d63c3c; color: #ffffff; border: none;"
      " border-radius: 10px; padding: 8px 16px; font-weight: 700; }"
      "button.disconnect:hover { background: #e04a4a; }"
      "button.collapse { background: transparent; color: rgba(255,255,255,0.72);"
      " border: none; padding: 6px 8px; font-size: 12px; }"
      "button.ball { background: rgba(18,22,30,0.94); border: 1px solid rgba(255,180,60,0.6);"
      " border-radius: 24px; padding: 0; box-shadow: 0 4px 16px rgba(0,0,0,0.45); }",
      -1, nullptr);

  // Prefer a Wayland layer-shell OVERLAY surface (always above all
  // toplevels, compositor-enforced). Layers: 0=background 1=top 2=bottom
  // 3=overlay. Keyboard: 0=none. GtkLayerShellEdge is a plain enum:
  // TOP=0 BOTTOM=1 LEFT=2 RIGHT=3 (not a bitmask).
  const LayerShellApi layer = LoadLayerShell();
  const bool use_layer = layer.init_for_window != nullptr;

  static GuardUi ui;  // lives for the whole guard process

  auto make_window = [&](GuardWin* win, int right_margin, int fw, int fh, const char* name) {
    GtkWidget* window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(window), "OpenRemoteGuard");
    gtk_window_set_decorated(GTK_WINDOW(window), FALSE);
    gtk_window_set_resizable(GTK_WINDOW(window), FALSE);
    gtk_window_set_default_size(GTK_WINDOW(window), fw, fh);
    gtk_window_set_keep_above(GTK_WINDOW(window), TRUE);
    gtk_window_set_skip_taskbar_hint(GTK_WINDOW(window), TRUE);
    gtk_window_set_skip_pager_hint(GTK_WINDOW(window), TRUE);
    gtk_window_set_type_hint(GTK_WINDOW(window), GDK_WINDOW_TYPE_HINT_UTILITY);
    gtk_window_stick(GTK_WINDOW(window));
    gtk_widget_set_name(window, name);
    gtk_style_context_add_provider(gtk_widget_get_style_context(window),
                                   GTK_STYLE_PROVIDER(css), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    win->window = window;
    win->right_margin = right_margin;
    win->fallback_w = fw;
    win->fallback_h = fh;
    g_object_set_data(G_OBJECT(window), "guard-win", win);
    if (use_layer) {
      layer.init_for_window(GTK_WINDOW(window));
      layer.set_layer(GTK_WINDOW(window), 3);
      layer.set_keyboard_mode(GTK_WINDOW(window), 0);
      layer.set_anchor(GTK_WINDOW(window), 3, true);  // RIGHT
      layer.set_anchor(GTK_WINDOW(window), 1, true);  // BOTTOM
      layer.set_margin(GTK_WINDOW(window), 3, right_margin);
      layer.set_margin(GTK_WINDOW(window), 1, 16);
      win->layered = true;
      win->set_margin = layer.set_margin;
    }
    // Closing the guard must not work while someone is controlling this
    // desktop: ignore delete requests (there is no close button anyway).
    g_signal_connect(window, "delete-event", G_CALLBACK(+[](GtkWidget*, GdkEvent*, gpointer) { return TRUE; }), nullptr);
    g_signal_connect(window, "realize", G_CALLBACK(PlaceGuardWindow), nullptr);
    // Toplevel fallback: re-assert keep-above on every map so activation
    // of other windows cannot bury the guard. (No-op for layer surfaces.)
    g_signal_connect(window, "map",
                     G_CALLBACK(+[](GtkWidget* w, gpointer) {
                       gtk_window_set_keep_above(GTK_WINDOW(w), TRUE);
                       PlaceGuardWindow(w, nullptr);
                     }),
                     nullptr);
    return window;
  };

  GtkWidget* card_window = make_window(&ui.card, 16, 380, 64, "openremote-guard");
  GtkWidget* ball_window = make_window(&ui.ball, -20, 48, 48, "openremote-guard-ball");

  GtkWidget* card = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
  gtk_style_context_add_class(gtk_widget_get_style_context(card), "guard-card");

  GtkWidget* warn = gtk_label_new(nullptr);
  gtk_label_set_markup(GTK_LABEL(warn), "<span size='xx-large' foreground='#ffb43c'>⚠\uFE0F</span>");
  gtk_widget_set_valign(warn, GTK_ALIGN_CENTER);
  gtk_box_pack_start(GTK_BOX(card), warn, FALSE, FALSE, 0);

  GtkWidget* texts = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
  GtkWidget* title = gtk_label_new("\u6b63\u5728\u88ab\u8fdc\u7a0b\u63a7\u5236");
  gtk_style_context_add_class(gtk_widget_get_style_context(title), "guard-title");
  gtk_label_set_xalign(GTK_LABEL(title), 0.0f);
  GtkWidget* sub = gtk_label_new("\u70b9\u51fb\u65ad\u5f00\u8fde\u63a5\u7acb\u5373\u7ed3\u675f\u4f1a\u8bdd");
  gtk_style_context_add_class(gtk_widget_get_style_context(sub), "guard-sub");
  gtk_label_set_xalign(GTK_LABEL(sub), 0.0f);
  gtk_box_pack_start(GTK_BOX(texts), title, FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(texts), sub, FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(card), texts, TRUE, TRUE, 0);

  GtkWidget* collapse = gtk_button_new_with_label("\u6536\u8d77");
  gtk_style_context_add_class(gtk_widget_get_style_context(collapse), "collapse");
  gtk_widget_set_valign(collapse, GTK_ALIGN_CENTER);
  g_signal_connect(collapse, "clicked", G_CALLBACK(OnGuardCollapse), &ui);
  GtkWidget* button = gtk_button_new_with_label("\u65ad\u5f00\u8fde\u63a5");
  gtk_style_context_add_class(gtk_widget_get_style_context(button), "disconnect");
  gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
  g_signal_connect(button, "clicked", G_CALLBACK(OnGuardDisconnect), nullptr);
  gtk_box_pack_start(GTK_BOX(card), collapse, FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(card), button, FALSE, FALSE, 0);
  gtk_container_add(GTK_CONTAINER(card_window), card);

  GtkWidget* ball = gtk_button_new();
  gtk_style_context_add_class(gtk_widget_get_style_context(ball), "ball");
  gtk_widget_set_size_request(ball, 48, 48);
  gtk_widget_set_hexpand(ball, FALSE);
  gtk_widget_set_vexpand(ball, FALSE);
  gtk_widget_set_halign(ball, GTK_ALIGN_CENTER);
  gtk_widget_set_valign(ball, GTK_ALIGN_CENTER);
  gtk_widget_set_tooltip_text(ball, "\u6b63\u5728\u88ab\u8fdc\u7a0b\u63a7\u5236\uff08\u70b9\u51fb\u5c55\u5f00\uff09");
  GtkWidget* ball_icon = gtk_label_new(nullptr);
  gtk_label_set_markup(GTK_LABEL(ball_icon), "<span size='x-large' foreground='#ffb43c'>⚠\uFE0F</span>");
  gtk_container_add(GTK_CONTAINER(ball), ball_icon);
  g_signal_connect(ball, "clicked", G_CALLBACK(OnGuardExpand), &ui);
  gtk_container_add(GTK_CONTAINER(ball_window), ball);

  gtk_widget_show_all(card_window);
  {
    gint minimum = 0, natural = 0;
    gtk_widget_get_preferred_width(card, &minimum, &natural);
    if (natural > 0) ui.card_width = natural;
  }
  gtk_widget_show_all(ball_window);
  gtk_widget_hide(ball_window);  // start expanded; ball is opt-in
  PlaceGuardWindow(card_window, nullptr);
  gtk_window_present(GTK_WINDOW(card_window));
  gtk_main();
  return 0;
}

}  // namespace openremote_linux
