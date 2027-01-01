// SPDX-License-Identifier: GPL-3.0-only
// OpenRemote original portions only. Copyright (c) 2026 pepedd864.
// See LICENSE and NOTICE (GPLv3 section 7(b) attribution). No warranty.
// Third-party materials retain their own licenses. See THIRD_PARTY.md.

// Open Remote Linux X11 native host worker.
// Reads newline-delimited JSON commands on stdin (agent.Event format) and
// writes length-prefixed hostio.Frame records on stdout.
#include "linux_audio.h"
#include "linux_desktop.h"
#include "linux_ffmpeg.h"
#include "linux_gamepad.h"
#include "linux_json.h"
#include "linux_x11_capture.h"
#include "linux_wayland_clipboard.h"
#include "linux_x11_clipboard.h"
#include "linux_x11_cursor.h"
#include "linux_x11_input.h"
#include "linux_voice.h"
#include "linux_takeover.h"

#include <X11/Xlib.h>
#include <signal.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace openremote_linux {
namespace {

std::string ReadFirstLine(const char* path) {
  std::ifstream in(path);
  std::string line;
  if (std::getline(in, line)) {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
      line.pop_back();
    }
    return line;
  }
  return {};
}

std::string ReadLinuxOsVersion() {
  std::ifstream in("/etc/os-release");
  std::string line;
  while (std::getline(in, line)) {
    if (line.rfind("PRETTY_NAME=", 0) == 0) {
      std::string val = line.substr(12);
      if (val.size() >= 2 && val.front() == '"' && val.back() == '"') {
        val = val.substr(1, val.size() - 2);
      }
      return val;
    }
  }
  return "Linux";
}

JsonObject BuildHostEnv() {
  JsonObject env{{"os", "linux"}, {"osVersion", ReadLinuxOsVersion()}};
  std::string model = ReadFirstLine("/sys/devices/virtual/dmi/id/product_name");
  if (!model.empty() && model != "System Product Name" && model != "Default string") {
    env["model"] = model;
  }
  return env;
}

JsonObject BuildDisplayListJson(const std::vector<MonitorInfo>& monitors, const std::string& current_id) {
  JsonArray arr;
  for (const auto& m : monitors) {
    JsonObject info{
        {"id", m.id},
        {"name", m.name},
        {"width", m.width},
        {"height", m.height},
        {"pixelWidth", m.width},
        {"pixelHeight", m.height},
        {"pointWidth", m.width},
        {"pointHeight", m.height},
        {"primary", m.primary},
        {"hiDPI", false},
        {"refreshMilliHz", m.refresh_millihz},
    };
    arr.push_back(std::move(info));
    if (arr.size() == 32) break;
  }
  return JsonObject{
      {"kind", "display-list"},
      {"version", 1},
      {"current", current_id},
      {"follow", false},
      {"maxVirtual", 0},
      {"displays", std::move(arr)},
  };
}

JsonObject BuildSessionState(const std::string& id = {}) {
  JsonObject sess{
      {"privacy", "off"},
      {"lockOnEnd", false},
      {"muted", false},
      {"restoreSound", false},
      {"volume", -1},
      {"virtualDisplay", false},
  };
  JsonObject msg{{"kind", "session-state"}, {"session", std::move(sess)}};
  if (!id.empty()) msg["id"] = id;
  return msg;
}

struct PendingBitrate {
  std::string id;
  int bitrate = 0;
};

struct PendingFormat {
  std::string id;
  int limit_w = 0;
  int limit_h = 0;
  int fps = 0;
};

struct PendingCodec {
  std::string id;
  std::string codec;
  int bitrate = 0;
};

struct PendingDisplay {
  std::string id;
  std::string display;
};

class WorkerSession {
 public:
  explicit WorkerSession(FrameWriter& writer) : writer_(writer) {}

  ~WorkerSession() { StopAll(); }

  void HandleCommand(const JsonObject& ev) {
    const std::string kind = json::Str(ev, "kind");
    if (kind == "prepare-video") {
      HandlePrepareVideo(ev);
    } else if (kind == "connected") {
      HandleConnected(ev);
    } else if (kind == "keyframe") {
      need_keyframe_.store(true, std::memory_order_release);
    } else if (kind == "video-pause") {
      video_paused_.store(true, std::memory_order_release);
    } else if (kind == "video-resume") {
      video_paused_.store(false, std::memory_order_release);
      need_keyframe_.store(true, std::memory_order_release);
    } else if (kind == "bitrate" || kind == "quality-set") {
      const int bps = json::Int(ev, "bitrate");
      const std::string id = (kind == "quality-set") ? json::Str(ev, "id") : std::string();
      if (!running_.load(std::memory_order_acquire) || bps < 300000 || bps > 50000000) {
        if (!id.empty()) {
          writer_.WriteJson(JsonObject{
              {"kind", "quality-applied"}, {"id", id}, {"error", "Video bitrate is unavailable"}});
        }
        return;
      }
      std::lock_guard<std::mutex> lock(ctrl_mu_);
      pending_bitrate_ = PendingBitrate{id, bps};
    } else if (kind == "video-format-set") {
      const std::string id = json::Str(ev, "id");
      const int lw = json::Int(ev, "limitWidth", 1920);
      const int lh = json::Int(ev, "limitHeight", 1080);
      const int fps = std::clamp(json::Int(ev, "fps", 30), 15, 240);
      if (!running_.load(std::memory_order_acquire)) {
        writer_.WriteJson(JsonObject{
            {"kind", "video-format-applied"}, {"id", id}, {"error", "Capture is not running"}, {"fatal", true}});
        return;
      }
      std::lock_guard<std::mutex> lock(ctrl_mu_);
      pending_format_ = PendingFormat{id, lw, lh, fps};
    } else if (kind == "video-codec-prepare") {
      const std::string id = json::Str(ev, "id");
      const std::string codec = json::Str(ev, "codec", "h264");
      const int bps = json::Int(ev, "bitrate", 0);
      if (!running_.load(std::memory_order_acquire)) {
        writer_.WriteJson(JsonObject{
            {"kind", "codec-prepare-failed"}, {"id", id}, {"codec", codec}, {"error", "Capture is not running"}});
        return;
      }
      std::lock_guard<std::mutex> lock(ctrl_mu_);
      pending_codec_ = PendingCodec{id, codec, bps};
    } else if (kind == "display-set") {
      const std::string id = json::Str(ev, "id");
      const std::string display = json::Str(ev, "display");
      if (!running_.load(std::memory_order_acquire)) {
        writer_.WriteJson(JsonObject{
            {"kind", "display-rejected"}, {"id", id}, {"error", "Capture is not running"}});
        return;
      }
      std::lock_guard<std::mutex> lock(ctrl_mu_);
      pending_display_ = PendingDisplay{id, display};
    } else if (kind == "display-refresh") {
      want_display_refresh_.store(true, std::memory_order_release);
    } else if (kind == "display-add" || kind == "display-remove" || kind == "display-config" ||
               kind == "display-primary" || kind == "display-follow") {
      writer_.WriteJson(JsonObject{
          {"kind", "display-rejected"},
          {"id", json::Str(ev, "id")},
          {"error", "Linux 端当前暂不支持虚拟屏或显示模式修改"}});
    } else if (kind == "display-mode-set") {
      writer_.WriteJson(JsonObject{
          {"kind", "mode-error"},
          {"id", json::Str(ev, "id")},
          {"error", "Linux 端当前暂不支持切换显示器分辨率"}});
    } else if (kind == "session-set") {
      writer_.WriteJson(BuildSessionState(json::Str(ev, "id")));
    } else if (kind == "cursor-stream-start") {
      if (wayland_) return;  // Portal capture owns the cursor; no X11 overlay.
      cursor_overlay_.store(true, std::memory_order_release);
      MonitorInfo mon;
      {
        std::lock_guard<std::mutex> lock(state_mu_);
        mon = active_monitor_;
      }
      cursor_.Start("", mon, [this](const JsonObject& msg) { writer_.WriteJson(msg, kFrameCommand); });
    } else if (kind == "cursor-stream-stop") {
      cursor_overlay_.store(false, std::memory_order_release);
      cursor_.Stop();
    } else if (kind == "input") {
      if (const auto* in = json::Map(ev, "input")) {
        const std::string in_kind = json::Str(*in, "kind");
        if (in_kind == "cursor") {
          remote_cursor_.store(json::Flag(*in, "down"), std::memory_order_release);
        } else if (mode_ == "control" || in_kind == "release") {
          if (input_) input_->Handle(*in);
        }
      }
    } else if (kind == "clipboard") {
      if (clipboard_allowed_) {
        if (const auto* clip = json::Map(ev, "clip")) {
          writer_.WriteJson(wayland_ ? wl_clipboard_.HandleV1(*clip) : clipboard_.HandleV1(*clip),
                            kFrameClipboard);
        }
      }
    } else if (kind == "clipboard-v2") {
      if (clipboard_allowed_) {
        if (const auto* clip = json::Map(ev, "richClip")) {
          writer_.WriteJson(wayland_ ? wl_clipboard_.HandleV2(*clip) : clipboard_.HandleV2(*clip),
                            kFrameClipboardRich);
        }
      }
    } else if (kind == "unlock-request") {
      const auto* req = json::Map(ev, "unlock");
      const std::string id = req ? json::Str(*req, "id") : "";
      writer_.WriteJson(JsonObject{
          {"kind", "unlock-result"},
          {"unlock", JsonObject{{"id", id}, {"status", "unsupported"}}}});
    } else if (kind == "launch-app") {
      writer_.WriteJson(JsonObject{
          {"kind", "launch-result"},
          {"id", json::Str(ev, "id")},
          {"appId", json::Str(ev, "appId")},
          {"ok", false},
          {"error", "Linux 端暂不支持快捷启动应用"}});
    } else if (kind == "voice-config") {
      HandleVoiceConfig(ev);
    } else if (kind == "microphone-start") {
      // Voice call, viewer -> host: play the viewer's microphone to the
      // physical speakers. On Linux this never creates a virtual mic.
      const int epoch = json::Int(ev, "epoch", 0);
      std::string target = !voice_settings_.playback_sink.empty()
                               ? voice_settings_.playback_sink
                               : voice_router_.Active() ? voice_router_.PhysicalSink()
                                                         : VoiceDefaultSink();
      if (epoch > 0 && voice_player_.Start(target)) {
        voice_epoch_ = static_cast<uint32_t>(epoch);
        writer_.WriteJson(JsonObject{{"kind", "microphone-ready"}, {"epoch", epoch}});
      } else {
        writer_.WriteJson(JsonObject{
            {"kind", "microphone-error"},
            {"epoch", epoch},
            {"error", "virtual-device-failed"}});
      }
    } else if (kind == "microphone-packet") {
      const int epoch = json::Int(ev, "epoch", 0);
      if (voice_player_.Active() && epoch == static_cast<int>(voice_epoch_)) {
        if (const auto packet = Base64Decode(json::Str(ev, "packet")); packet && !packet->empty()) {
          voice_player_.WritePacket(packet->data(), packet->size());
        }
      }
    } else if (kind == "microphone-stop") {
      if (json::Int(ev, "epoch", 0) == static_cast<int>(voice_epoch_)) {
        voice_player_.Stop();
        voice_epoch_ = 0;
      }
    } else if (kind == "route-release") {
      if (input_) input_->ReleaseAll();
      const std::string id = json::Str(ev, "id");
      if (!id.empty()) {
        writer_.WriteJson(JsonObject{{"kind", "route-released"}, {"id", id}});
      }
    } else if (kind == "gamepad-connect") {
      HandleGamepadConnect(ev);
    } else if (kind == "gamepad-state") {
      // The Go agent forwards the phone's gamepad state as
      //   {"kind":"gamepad-state","epoch":N,"gamepad":{...}}
      // while the standalone worker protocol/tests use "state". Accept both.
      const auto* state = json::Map(ev, "state");
      if (!state) state = json::Map(ev, "gamepad");
      const int epoch = json::Int(ev, "epoch", 0);
      if (gamepad_ && gamepad_->Ready() && epoch == static_cast<int>(gamepad_epoch_)) {
        if (state) gamepad_->Apply(*state);
      }
    } else if (kind == "gamepad-disconnect") {
      if (gamepad_ && json::Int(ev, "epoch", 0) == static_cast<int>(gamepad_epoch_)) {
        CloseGamepad();
      }
    } else if (kind == "end-session") {
      StopAll();
    }
  }

  void StopAll() {
    StopGuard();
    running_.store(false, std::memory_order_release);
    if (capture_thread_.joinable()) capture_thread_.join();
    voice_player_.Stop();
    voice_epoch_ = 0;
    voice_capture_.Stop();
    voice_capture_on_ = false;
    audio_.Stop();
    voice_router_.Teardown();
    ::unsetenv("OPENREMOTE_AUDIO_DEVICE");
    voice_active_ = false;
    cursor_.Stop();
    if (input_) input_->Stop();
    clipboard_.Stop();
    wl_clipboard_.Stop();
    clipboard_allowed_ = false;
    CloseGamepad();
  }

 private:
  void CloseGamepad() {
    if (gamepad_) {
      gamepad_->Close();
      gamepad_.reset();
    }
    gamepad_epoch_ = 0;
  }

  // Always-on-top "being controlled" guard window with a disconnect
  // button. Runs as this same binary in --guard mode; its stdout is a
  // pipe whose PANIC line becomes a host-panic command to the agent.
  void StartGuard() {
    if (guard_pid_ > 0) return;
    char exe[4096] = {};
    const ssize_t n = ::readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n <= 0) return;
    int fds[2];
    if (::pipe2(fds, O_CLOEXEC) != 0) return;
    const pid_t pid = ::fork();
    if (pid == 0) {
      ::dup2(fds[1], STDOUT_FILENO);
      const int devnull = ::open("/dev/null", O_RDWR);
      if (devnull >= 0) {
        ::dup2(devnull, STDIN_FILENO);
        ::dup2(devnull, STDERR_FILENO);
      }
      ::close(fds[0]);
      ::close(fds[1]);
      // /usr/lib/lib carries an older libpango than libpangoft2 needs;
      // prefer the consistent /usr/lib64 set in the guard child.
      const char* old_ld = ::getenv("LD_LIBRARY_PATH");
      std::string ld = "/usr/lib64";
      if (old_ld && *old_ld) ld += std::string(":") + old_ld;
      ::setenv("LD_LIBRARY_PATH", ld.c_str(), 1);
      ::execl(exe, exe, "--guard", nullptr);
      _exit(127);
    }
    ::close(fds[1]);
    if (pid < 0) {
      ::close(fds[0]);
      return;
    }
    guard_pid_ = pid;
    guard_fd_ = fds[0];
    guard_stop_ = false;
    guard_reader_ = std::thread([this] {
      std::string buf;
      char chunk[128];
      while (!guard_stop_) {
        pollfd pfd{guard_fd_, POLLIN, 0};
        if (::poll(&pfd, 1, 100) <= 0) continue;
        const ssize_t r = ::read(guard_fd_, chunk, sizeof(chunk));
        if (r <= 0) break;
        buf.append(chunk, static_cast<size_t>(r));
        if (buf.find("PANIC") != std::string::npos) {
          writer_.WriteJson(JsonObject{{"kind", "host-panic"}});
          break;
        }
        if (buf.size() > 4096) buf.clear();
      }
    });
  }

  void StopGuard() {
    guard_stop_ = true;
    if (guard_reader_.joinable()) guard_reader_.join();
    if (guard_fd_ >= 0) {
      ::close(guard_fd_);
      guard_fd_ = -1;
    }
    if (guard_pid_ > 0) {
      ::kill(guard_pid_, SIGTERM);
      int status = 0;
      ::waitpid(guard_pid_, &status, 0);
      guard_pid_ = -1;
    }
  }

  // Linux virtual gamepad via uinput. The Go agent forwards gamepad messages to
  // the worker; portal RemoteDesktop/EIS cannot inject gamepads.
  void HandleGamepadConnect(const JsonObject& ev) {
    CloseGamepad();
    const int epoch = json::Int(ev, "epoch", 0);
    const std::string pad_type = json::Str(ev, "padType", "xbox");
    auto pad = std::make_unique<UinputGamepad>(
        [this, epoch](uint8_t low, uint8_t high) {
          writer_.WriteJson(JsonObject{{"kind", "gamepad-rumble"},
                                       {"epoch", epoch},
                                       {"low", static_cast<int>(low)},
                                       {"high", static_cast<int>(high)}});
        });
    std::string error;
    if (!pad->Open(pad_type, &error)) {
      std::fprintf(stderr, "openremote gamepad: %s\n", error.c_str());
      writer_.WriteJson(JsonObject{{"kind", "gamepad-error"},
                                   {"epoch", epoch},
                                   {"error", "gamepad-failed"}});
      return;
    }
    gamepad_ = std::move(pad);
    gamepad_epoch_ = static_cast<uint32_t>(std::max(0, epoch));
    writer_.WriteJson(JsonObject{{"kind", "gamepad-ready"}, {"epoch", epoch}});
  }

  void HandlePrepareVideo(const JsonObject& ev) {
    StopCaptureThread();
    if (input_) input_->Stop();
    prepared_control_ = false;

    const std::string id = json::Str(ev, "id");
    const std::string codec = json::Str(ev, "codec", "h264");
    const bool hevc = (codec == "h265");
    mode_ = json::Str(ev, "mode", "view");
    limit_w_ = json::Int(ev, "width", 1920);
    limit_h_ = json::Int(ev, "height", 1080);
    fps_ = std::clamp(json::Int(ev, "fps", 30), 15, 240);
    bitrate_ = std::clamp(json::Int(ev, "bitrate", 2000000), 300000, 50000000);

    if (codec != "h264" && codec != "h265") {
      writer_.WriteJson(JsonObject{
          {"kind", "video-prepare-failed"}, {"id", id}, {"codec", codec}, {"error", "Unsupported codec on Linux"}});
      return;
    }

    auto cap = CreateCapture();
    if (!cap || !cap->Open()) {
      writer_.WriteJson(JsonObject{
          {"kind", "video-prepare-failed"},
          {"id", id},
          {"codec", codec},
          {"error", wayland_ ? "Wayland portal RemoteDesktop/ScreenCast unavailable" : "Cannot connect to X11 display"}});
      return;
    }
    const auto monitors = cap->Monitors();
    const MonitorInfo active = cap->ActiveMonitor();
    int out_w = 0, out_h = 0;
    FitAspectEven(active.width, active.height, limit_w_, limit_h_, out_w, out_h);

    auto enc = LinuxFfmpegEncoder::Open(active.width, active.height, out_w, out_h, fps_, bitrate_, hevc);
    if (!enc) {
      writer_.WriteJson(JsonObject{
          {"kind", "video-prepare-failed"},
          {"id", id},
          {"codec", codec},
          {"error", "Failed to initialize FFmpeg video encoder"}});
      return;
    }

    {
      std::lock_guard<std::mutex> lock(state_mu_);
      monitors_ = monitors;
      active_monitor_ = active;
      out_w_ = out_w;
      out_h_ = out_h;
      encoder_name_ = enc->display_name();
      capture_name_ = cap->capture_name();
      hevc_ = hevc;
    }

    // For portal hosts, validate keyboard/pointer input before announcing
    // success; input stays disabled until the connection is approved.
    if (wayland_ && mode_ == "control") {
      if (!input_ || !input_->Start()) {
        writer_.WriteJson(JsonObject{
            {"kind", "video-prepare-failed"}, {"id", id}, {"codec", codec},
            {"error", "Cannot initialize portal RemoteDesktop input (keyboard/pointer)"}});
        return;
      }
      prepared_control_ = true;
    }

    writer_.WriteJson(JsonObject{{"kind", "video-prepared"}, {"id", id}, {"codec", codec}});

    running_.store(true, std::memory_order_release);
    need_keyframe_.store(true, std::memory_order_release);
    video_paused_.store(false, std::memory_order_release);
    capture_thread_ = std::thread([this, cap = std::move(cap), enc = std::move(enc)]() mutable {
      CaptureLoop(std::move(cap), std::move(enc));
    });
  }

  void HandleConnected(const JsonObject& ev) {
    StartGuard();
    const bool prepared_control = prepared_control_;
    mode_ = json::Str(ev, "mode", mode_);
    const int bps = json::Int(ev, "bitrate", bitrate_);
    if (bps >= 300000 && bps <= 50000000 && bps != bitrate_) {
      std::lock_guard<std::mutex> lock(ctrl_mu_);
      pending_bitrate_ = PendingBitrate{"", bps};
    }

    MonitorInfo active;
    std::vector<MonitorInfo> monitors;
    int ow = 0, oh = 0;
    std::string enc_name, cap_name;
    {
      std::lock_guard<std::mutex> lock(state_mu_);
      active = active_monitor_;
      monitors = monitors_;
      ow = out_w_;
      oh = out_h_;
      enc_name = encoder_name_;
      cap_name = capture_name_;
    }

    if (mode_ == "control" && input_ && (wayland_ ? prepared_control : input_->Start())) {
      input_->SetMonitor(active);
      input_->SetEnabled(true);
    } else if (input_) {
      input_->Stop();
    }
    if (json::Flag(ev, "clipboard")) {
      // Wayland selections are only reachable through wl-copy/wl-paste;
      // X11 keeps the native XFixes bridge.
      clipboard_allowed_ = wayland_ ? wl_clipboard_.Start() : clipboard_.Start();
    }
    if (json::Flag(ev, "audio")) {
      const bool want_voice = json::Flag(ev, "voice");
      if (want_voice && !voice_active_) {
        // Isolate system audio on a virtual sink first: every other app
        // lands there, voice playback stays on the physical sink, and the
        // system-audio tap below reads only the virtual sink monitor.
        std::string physical;
        if (voice_router_.Setup(&physical, voice_settings_.system_sink)) {
          ::setenv("OPENREMOTE_AUDIO_DEVICE", "openremote-system.monitor", 1);
          voice_active_ = true;
        }
      }
      audio_cb_ = [this](const uint8_t* data, size_t size) {
        writer_.WriteFrame(kFrameAudio, data, size);
      };
      audio_.Start(audio_cb_);
      if (want_voice) {
        voice_cb_ = [this](const uint8_t* data, size_t size) {
          writer_.WriteFrame(kFrameVoice, data, size);
        };
        const auto resolved = ResolveCaptureDevices();
        if (resolved.second.empty()) {
          voice_router_.StopAppWatcher();
        } else {
          voice_router_.StartAppWatcher(resolved.second);
        }
        if (resolved.first.empty()) {
          std::fprintf(stderr, "openremote voice: no capture source available\n");
        } else {
          voice_capture_on_ = voice_capture_.Start(resolved.first, voice_cb_);
        }
      }
    }

    writer_.WriteJson(BuildDisplayListJson(monitors, active.id));
    writer_.WriteJson(JsonObject{
        {"kind", "quality-ready"},
        {"videoFormat", true},
        {"liveCadence", false},
        {"captureFlow", true},
        {"limitWidth", limit_w_},
        {"limitHeight", limit_h_},
        {"width", ow},
        {"height", oh},
        {"fps", fps_},
        {"maxBitrate", 50000000},
        {"encoder", enc_name},
        {"capture", cap_name},
        {"hostEnv", BuildHostEnv()},
    });
    writer_.WriteJson(BuildSessionState());
    need_keyframe_.store(true, std::memory_order_release);
  }

  // Resolves the configured voice capture sources to parec device names.
  // Application sources resolve to the app-capture combine monitor and
  // are also returned as stream matches for the router's watcher.
  std::pair<std::vector<std::string>, std::vector<VoiceAppMatch>> ResolveCaptureDevices() {
    std::vector<std::string> devices;
    std::vector<VoiceAppMatch> apps;
    auto add_device = [&devices](const std::string& d) {
      if (!d.empty() && std::find(devices.begin(), devices.end(), d) == devices.end()) {
        devices.push_back(d);
      }
    };
    if (!voice_settings_.has_sources) {
      add_device(VoiceDefaultMicSource());
      return {devices, apps};
    }
    bool appcap_added = false;
    for (const auto& src : voice_settings_.sources) {
      if (src.type == "app") {
        apps.push_back(VoiceAppMatch{src.app, src.name});
        if (!appcap_added && voice_router_.EnsureAppCapture()) {
          add_device("openremote-appcap.monitor");
          appcap_added = true;
        }
      } else if (src.type == "mic") {
        add_device(src.id.empty() ? VoiceDefaultMicSource() : src.id);
      } else if (src.type == "monitor" && !src.id.empty()) {
        add_device(src.id);
      }
    }
    return {devices, apps};
  }

  // Re-applies the capture side of the voice settings to a live session:
  // restarts the mixer on the new source set and re-aims the app watcher.
  void ApplyCaptureConfig() {
    const auto resolved = ResolveCaptureDevices();
    if (voice_capture_on_) {
      voice_capture_.Stop();
      voice_capture_on_ = !resolved.first.empty() &&
                          voice_capture_.Start(resolved.first, voice_cb_);
    }
    if (resolved.second.empty()) {
      voice_router_.ReleaseAppCapture();
    } else {
      voice_router_.StartAppWatcher(resolved.second);
    }
  }

  // User voice/audio settings (device choices). Stored for future sessions
  // and hot-applied to a live one: capture sources, playback target and
  // the physical sink mirrored by the system-audio virtual device.
  void HandleVoiceConfig(const JsonObject& ev) {
    VoiceSettings cfg = voice_settings_;
    if (ev.count("playbackSink")) cfg.playback_sink = json::Str(ev, "playbackSink");
    if (ev.count("systemSink")) cfg.system_sink = json::Str(ev, "systemSink");
    if (const auto it = ev.find("sources"); it != ev.end()) {
      cfg.sources.clear();
      cfg.has_sources = true;
      if (const auto* arr = it->second.AsArray()) {
        for (const auto& el : *arr) {
          if (const auto* obj = el.AsObject()) {
            cfg.sources.push_back(VoiceSourceCfg{json::Str(*obj, "type"), json::Str(*obj, "id"),
                                                  json::Str(*obj, "app"), json::Str(*obj, "name")});
          }
        }
      }
    }
    voice_settings_ = cfg;
    if (voice_capture_on_ || voice_player_.Active() || voice_active_) {
      if (voice_active_ && !cfg.system_sink.empty() &&
          cfg.system_sink != voice_router_.PhysicalSink()) {
        if (voice_router_.SetPhysicalSink(cfg.system_sink) && audio_cb_) {
          audio_.Stop();
          audio_.Start(audio_cb_);
        }
      }
      if (voice_player_.Active()) {
        const std::string target = !cfg.playback_sink.empty()
                                       ? cfg.playback_sink
                                       : voice_router_.Active() ? voice_router_.PhysicalSink()
                                                                 : VoiceDefaultSink();
        voice_player_.SetTarget(target);
      }
      ApplyCaptureConfig();
    }
    writer_.WriteJson(JsonObject{{"kind", "voice-config-applied"}});
  }

  void StopCaptureThread() {
    running_.store(false, std::memory_order_release);
    if (capture_thread_.joinable()) capture_thread_.join();
  }

  void CaptureLoop(std::unique_ptr<DesktopCapture> cap, std::unique_ptr<LinuxFfmpegEncoder> enc) {
    using clock = std::chrono::steady_clock;
    CapturedFrame frame;
    const auto started_at = clock::now();
    auto last_encode_at = started_at - std::chrono::seconds(2);
    auto next_frame_at = started_at;
    auto last_stats_at = started_at;
    double encode_ms_sum = 0.0;
    int encode_count = 0;
    bool pending_damage = true;
    int enc_src_w = 0;
    int enc_src_h = 0;
    {
      std::lock_guard<std::mutex> lock(state_mu_);
      enc_src_w = active_monitor_.width;
      enc_src_h = active_monitor_.height;
    }

    while (running_.load(std::memory_order_acquire)) {
      // Apply pending control updates on the capture/encode thread.
      std::optional<PendingBitrate> req_bitrate;
      std::optional<PendingFormat> req_format;
      std::optional<PendingCodec> req_codec;
      std::optional<PendingDisplay> req_display;
      {
        std::lock_guard<std::mutex> lock(ctrl_mu_);
        req_bitrate.swap(pending_bitrate_);
        req_format.swap(pending_format_);
        req_codec.swap(pending_codec_);
        req_display.swap(pending_display_);
      }

      if (req_bitrate) {
        const bool ok = enc && enc->SetBitrate(req_bitrate->bitrate);
        if (ok) bitrate_ = req_bitrate->bitrate;
        if (!req_bitrate->id.empty()) {
          JsonObject reply{{"kind", "quality-applied"}, {"id", req_bitrate->id}};
          if (ok) reply["bitrate"] = req_bitrate->bitrate;
          else reply["error"] = "The encoder rejected this bitrate";
          writer_.WriteJson(reply);
        }
      }

      if (req_format) {
        const MonitorInfo mon = cap->ActiveMonitor();
        int ow = 0, oh = 0;
        FitAspectEven(mon.width, mon.height, req_format->limit_w, req_format->limit_h, ow, oh);
        auto next_enc = LinuxFfmpegEncoder::Open(mon.width, mon.height, ow, oh, req_format->fps, bitrate_, hevc_);
        if (next_enc) {
          enc = std::move(next_enc);
          enc_src_w = mon.width;
          enc_src_h = mon.height;
          limit_w_ = req_format->limit_w;
          limit_h_ = req_format->limit_h;
          fps_ = req_format->fps;
          {
            std::lock_guard<std::mutex> lock(state_mu_);
            out_w_ = ow;
            out_h_ = oh;
            encoder_name_ = enc->display_name();
          }
          need_keyframe_.store(true, std::memory_order_release);
          pending_damage = true;
          writer_.WriteJson(JsonObject{
              {"kind", "video-format-applied"},
              {"id", req_format->id},
              {"limitWidth", limit_w_},
              {"limitHeight", limit_h_},
              {"width", ow},
              {"height", oh},
              {"fps", fps_},
              {"encoder", enc->display_name()},
              {"capture", cap->capture_name()},
          });
        } else {
          writer_.WriteJson(JsonObject{
              {"kind", "video-format-applied"},
              {"id", req_format->id},
              {"limitWidth", limit_w_},
              {"limitHeight", limit_h_},
              {"width", out_w_},
              {"height", out_h_},
              {"fps", fps_},
              {"error", "Failed to apply video format"},
          });
        }
      }

      if (req_codec) {
        const bool want_hevc = (req_codec->codec == "h265");
        const int target_bps = req_codec->bitrate > 0 ? req_codec->bitrate : bitrate_;
        const MonitorInfo mon = cap->ActiveMonitor();
        int ow = 0, oh = 0;
        FitAspectEven(mon.width, mon.height, limit_w_, limit_h_, ow, oh);
        auto next_enc = LinuxFfmpegEncoder::Open(mon.width, mon.height, ow, oh, fps_, target_bps, want_hevc);
        if (next_enc) {
          enc = std::move(next_enc);
          hevc_ = want_hevc;
          bitrate_ = target_bps;
          {
            std::lock_guard<std::mutex> lock(state_mu_);
            encoder_name_ = enc->display_name();
          }
          need_keyframe_.store(true, std::memory_order_release);
          writer_.WriteJson(JsonObject{
              {"kind", "codec-prepared"},
              {"id", req_codec->id},
              {"codec", req_codec->codec},
              {"encoder", enc->display_name()},
              {"capture", cap->capture_name()},
          });
        } else {
          writer_.WriteJson(JsonObject{
              {"kind", "codec-prepare-failed"},
              {"id", req_codec->id},
              {"codec", req_codec->codec},
              {"error", "Requested codec is unavailable on this Linux host"},
          });
        }
      }

      if (req_display) {
        if (!cap->SelectMonitor(req_display->display)) {
          writer_.WriteJson(JsonObject{
              {"kind", "display-rejected"}, {"id", req_display->id}, {"error", "Display unavailable"}});
        } else {
          const MonitorInfo mon = cap->ActiveMonitor();
          const auto monitors = cap->Monitors();
          int ow = 0, oh = 0;
          FitAspectEven(mon.width, mon.height, limit_w_, limit_h_, ow, oh);
          auto next_enc = LinuxFfmpegEncoder::Open(mon.width, mon.height, ow, oh, fps_, bitrate_, hevc_);
          if (next_enc) {
            enc = std::move(next_enc);
            enc_src_w = mon.width;
            enc_src_h = mon.height;
            {
              std::lock_guard<std::mutex> lock(state_mu_);
              monitors_ = monitors;
              active_monitor_ = mon;
              out_w_ = ow;
              out_h_ = oh;
              encoder_name_ = enc->display_name();
            }
            if (input_) input_->SetMonitor(mon);
            if (!wayland_) cursor_.SetMonitor(mon);
            need_keyframe_.store(true, std::memory_order_release);
            pending_damage = true;
            writer_.WriteJson(JsonObject{
                {"kind", "display-applied"}, {"id", req_display->id}, {"display", mon.id}});
            writer_.WriteJson(BuildDisplayListJson(monitors, mon.id));
          } else {
            writer_.WriteJson(JsonObject{
                {"kind", "display-rejected"}, {"id", req_display->id}, {"error", "Failed to reopen encoder"}});
          }
        }
      }

      if (want_display_refresh_.exchange(false, std::memory_order_acq_rel)) {
        const auto monitors = cap->Monitors();
        const MonitorInfo mon = cap->ActiveMonitor();
        {
          std::lock_guard<std::mutex> lock(state_mu_);
          monitors_ = monitors;
          active_monitor_ = mon;
        }
        writer_.WriteJson(BuildDisplayListJson(monitors, mon.id));
      }

      const auto frame_interval = std::chrono::milliseconds(std::max(4, 1000 / std::max(1, fps_)));
      const auto before_wait = clock::now();
      int wait_ms = 0;
      if (!need_keyframe_.load(std::memory_order_acquire) && before_wait < next_frame_at) {
        wait_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(next_frame_at - before_wait).count());
        wait_ms = std::clamp(wait_ms, 1, 50);
      }
      bool layout_changed = false;
      const bool damaged = cap->WaitForDamage(wait_ms, &layout_changed, false, false);
      if (damaged) pending_damage = true;

      if (layout_changed) {
        const auto monitors = cap->Monitors();
        const MonitorInfo mon = cap->ActiveMonitor();
        int ow = 0, oh = 0;
        FitAspectEven(mon.width, mon.height, limit_w_, limit_h_, ow, oh);
        if (ow != out_w_ || oh != out_h_ || mon.width != enc_src_w || mon.height != enc_src_h) {
          if (auto next_enc = LinuxFfmpegEncoder::Open(mon.width, mon.height, ow, oh, fps_, bitrate_, hevc_)) {
            enc = std::move(next_enc);
            enc_src_w = mon.width;
            enc_src_h = mon.height;
            std::lock_guard<std::mutex> lock(state_mu_);
            monitors_ = monitors;
            active_monitor_ = mon;
            out_w_ = ow;
            out_h_ = oh;
            encoder_name_ = enc->display_name();
          }
        }
        if (input_) input_->SetMonitor(mon);
        if (!wayland_) cursor_.SetMonitor(mon);
        writer_.WriteJson(BuildDisplayListJson(monitors, mon.id));
        need_keyframe_.store(true, std::memory_order_release);
        pending_damage = true;
      }

      if (video_paused_.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        next_frame_at = clock::now();
        continue;
      }

      const auto now = clock::now();
      const bool want_key = need_keyframe_.load(std::memory_order_acquire);
      if (!want_key && now < next_frame_at) {
        if (pending_damage) {
          const auto rem = std::min<clock::duration>(next_frame_at - now, std::chrono::milliseconds(20));
          std::this_thread::sleep_for(rem);
        }
        continue;
      }
      next_frame_at = std::max(now, next_frame_at + frame_interval);
      const bool keepalive = (now - last_encode_at) >= std::chrono::milliseconds(1000);
      if (!pending_damage && !want_key && !keepalive) {
        continue;
      }

      const bool draw_cursor = remote_cursor_.load(std::memory_order_acquire) &&
                               !cursor_overlay_.load(std::memory_order_acquire);
      if (!cap->Grab(frame, draw_cursor)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        continue;
      }
      pending_damage = false;

      // Guard against mid-grab resolution mismatch.
      if (frame.width != enc_src_w || frame.height != enc_src_h) {
        int ow = 0, oh = 0;
        FitAspectEven(frame.width, frame.height, limit_w_, limit_h_, ow, oh);
        if (auto next_enc = LinuxFfmpegEncoder::Open(frame.width, frame.height, ow, oh, fps_, bitrate_, hevc_)) {
          enc = std::move(next_enc);
          enc_src_w = frame.width;
          enc_src_h = frame.height;
          std::lock_guard<std::mutex> lock(state_mu_);
          active_monitor_.width = frame.width;
          active_monitor_.height = frame.height;
          out_w_ = ow;
          out_h_ = oh;
          encoder_name_ = enc->display_name();
          need_keyframe_.store(true, std::memory_order_release);
        } else {
          continue;
        }
      }

      const bool force_idr = need_keyframe_.exchange(false, std::memory_order_acq_rel);
      const int64_t pts = std::chrono::duration_cast<std::chrono::microseconds>(now - started_at).count() * 9 / 100;
      const auto enc_start = clock::now();
      const bool encoded = enc->EncodeBGRA(
          frame.pixels(), frame.stride, pts, force_idr,
          [this](const uint8_t* data, size_t size, bool) {
            writer_.WriteFrame(kFrameVideo, data, size);
          });
      const auto enc_end = clock::now();
      if (encoded) {
        last_encode_at = enc_end;
        encode_ms_sum += std::chrono::duration<double, std::milli>(enc_end - enc_start).count();
        ++encode_count;
      }

      const double stats_sec = std::chrono::duration<double>(enc_end - last_stats_at).count();
      if (stats_sec >= 1.0) {
        const double fps_actual = static_cast<double>(encode_count) / stats_sec;
        const double avg_enc_ms = encode_count > 0 ? (encode_ms_sum / encode_count) : 0.0;
        writer_.WriteJson(JsonObject{
            {"kind", "frame-stats"},
            {"encodeMs", avg_enc_ms},
            {"presentFps", fps_actual},
        });
        encode_ms_sum = 0.0;
        encode_count = 0;
        last_stats_at = enc_end;
      }
    }
  }

  FrameWriter& writer_;
  pid_t guard_pid_ = -1;
  int guard_fd_ = -1;
  std::thread guard_reader_;
  std::atomic<bool> guard_stop_{false};
  const bool wayland_ = IsWaylandSession();
  std::unique_ptr<DesktopInput> input_ = CreateInput();
  std::unique_ptr<UinputGamepad> gamepad_;
  uint32_t gamepad_epoch_ = 0;
  bool prepared_control_ = false;
  X11Cursor cursor_;
  X11Clipboard clipboard_;
  WaylandClipboard wl_clipboard_;
  LinuxAudioCapture audio_;
  VoiceRouter voice_router_;
  VoiceCapture voice_capture_;
  VoicePlayer voice_player_;
  uint32_t voice_epoch_ = 0;
  bool voice_active_ = false;
  bool voice_capture_on_ = false;
  struct VoiceSourceCfg {
    std::string type;  // mic | monitor | app
    std::string id;    // device name for mic/monitor
    std::string app;   // application.name or process binary for app
    std::string name;  // optional media.name (window title) for app
  };
  struct VoiceSettings {
    std::string playback_sink;  // "": physical/default sink
    std::string system_sink;    // "": current default sink at session start
    std::vector<VoiceSourceCfg> sources;
    bool has_sources = false;  // false: default microphone only
  };
  VoiceSettings voice_settings_;
  LinuxAudioCapture::Callback audio_cb_;
  VoiceCapture::Callback voice_cb_;

  std::mutex state_mu_;
  std::vector<MonitorInfo> monitors_;
  MonitorInfo active_monitor_;
  std::string mode_ = "view";
  int limit_w_ = 1920;
  int limit_h_ = 1080;
  int out_w_ = 1920;
  int out_h_ = 1080;
  int fps_ = 30;
  int bitrate_ = 2000000;
  bool hevc_ = false;
  std::string encoder_name_;
  std::string capture_name_;
  bool clipboard_allowed_ = false;

  std::atomic<bool> running_{false};
  std::atomic<bool> need_keyframe_{true};
  std::atomic<bool> video_paused_{false};
  std::atomic<bool> remote_cursor_{true};
  std::atomic<bool> cursor_overlay_{false};
  std::atomic<bool> want_display_refresh_{false};

  std::mutex ctrl_mu_;
  std::optional<PendingBitrate> pending_bitrate_;
  std::optional<PendingFormat> pending_format_;
  std::optional<PendingCodec> pending_codec_;
  std::optional<PendingDisplay> pending_display_;

  std::thread capture_thread_;
};

int RunProbe(bool display_only) {
  auto cap = CreateCapture();
  const bool ok = cap && cap->Probe();
  if (display_only) return ok ? 0 : 1;
  const auto enc = LinuxFfmpegEncoder::Probe();
  JsonArray displays;
  if (ok) {
    for (const auto& m : cap->Monitors()) {
      displays.push_back(JsonObject{
          {"id", m.id},
          {"name", m.name},
          {"width", m.width},
          {"height", m.height},
          {"primary", m.primary},
          {"refreshMilliHz", m.refresh_millihz},
      });
    }
  }
  JsonArray codecs;
  for (const auto& c : enc.codecs) codecs.push_back(c);

  JsonObject report{
      {"x11", ok && !IsWaylandSession()},
      {"wayland", ok && IsWaylandSession()},
      {"capture", ok ? cap->capture_name() : ""},
      {"ffmpegLoaded", enc.ffmpeg_loaded},
      {"ffmpegDir", enc.ffmpeg_dir},
      {"h264Vaapi", enc.h264_vaapi},
      {"h264Nvenc", enc.h264_nvenc},
      {"h264Openh264", enc.h264_openh264},
      {"hevcVaapi", enc.hevc_vaapi},
      {"vaapiDevice", enc.vaapi_device},
      {"selectedH264", enc.selected_h264},
      {"h264Hardware", enc.h264_hardware},
      {"codecs", std::move(codecs)},
      {"audio", LinuxAudioCapture::Available()},
      {"voice", VoiceAvailable()},
      {"displays", std::move(displays)},
      {"hostEnv", BuildHostEnv()},
  };
  std::printf("%s\n", json::Stringify(JsonValue(std::move(report))).c_str());
  return (ok && !enc.codecs.empty()) ? 0 : 1;
}

// GUI hosts pre-authorize the portal when the host starts, so the compositor's
// RemoteDesktop consent dialog appears when hosting is enabled instead of
// during the first phone connection.
void WarmPortal() {
  const char* warm = std::getenv("OPENREMOTE_PORTAL_WARM");
  if (!warm || !*warm) return;
  auto cap = CreateCapture();
  if (!cap || cap->capture_name() != "portal") return;
  if (!cap->Probe()) {
    std::fprintf(stderr, "openremote portal: prewarm probe failed\n");
    return;
  }
  if (!cap->Open()) {
    std::fprintf(stderr, "openremote portal: prewarm open failed\n");
    return;
  }
  auto input = CreateInput();
  if (input && !input->Start()) {
    std::fprintf(stderr, "openremote portal: prewarm input failed\n");
  }
}

}  // namespace
}  // namespace openremote_linux

int main(int argc, char** argv) {
  ::signal(SIGPIPE, SIG_IGN);
  XInitThreads();

  if (argc > 1 && std::strcmp(argv[1], "--guard") == 0) {
    return openremote_linux::RunGuardWindow();
  }
  if (argc > 1 && std::strcmp(argv[1], "--probe") == 0) {
    return openremote_linux::RunProbe(false);
  }
  if (argc > 1 && std::strcmp(argv[1], "--probe-display") == 0) {
    return openremote_linux::RunProbe(true);
  }

  openremote_linux::FrameWriter writer(STDOUT_FILENO);
  openremote_linux::WorkerSession session(writer);
  // Local-input watcher: host-side physical input takes priority over the
  // remote viewer, and Ctrl+Alt+F12 ends the session (host panic).
  openremote_linux::LocalTakeoverWatcher takeover(
      [&writer](const openremote_linux::JsonObject& msg) { writer.WriteJson(msg); });
  takeover.Start();
  openremote_linux::WarmPortal();

  std::string line;
  while (std::getline(std::cin, line)) {
    if (line.empty()) continue;
    auto parsed = openremote_linux::json::Parse(line);
    if (!parsed) continue;
    if (const auto* obj = parsed->AsObject()) {
      session.HandleCommand(*obj);
    }
  }
  session.StopAll();
  takeover.Stop();
  writer.Close();
  return 0;
}
