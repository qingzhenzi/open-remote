// SPDX-License-Identifier: GPL-3.0-only
// OpenRemote original portions only. Copyright (c) 2026 pepedd864.
// See LICENSE and NOTICE (GPLv3 section 7(b) attribution). No warranty.
// Third-party materials retain their own licenses. See THIRD_PARTY.md.

#include "linux_voice.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <vector>

namespace openremote_linux {
namespace {

constexpr int kRate = 48000;
constexpr int kChannels = 2;
constexpr int kFrameSamples = 960;  // 20 ms at 48 kHz
constexpr size_t kPcmFrameBytes = kFrameSamples * kChannels * sizeof(int16_t);
constexpr int kOpusAppRestrictedLowdelay = 2051;
constexpr int kOpusSetBitrateRequest = 4002;
constexpr const char* kVirtualSink = "openremote-system";
constexpr const char* kAppCaptureSink = "openremote-appcap";
constexpr const char* kSilentSink = "openremote-silent";

std::string FindExecutable(const char* name) {
  const char* path = std::getenv("PATH");
  if (!path) return {};
  std::string_view sv(path);
  while (!sv.empty()) {
    const size_t pos = sv.find(':');
    std::string dir(pos == std::string_view::npos ? sv : sv.substr(0, pos));
    if (!dir.empty()) {
      std::string full = dir + "/" + name;
      if (::access(full.c_str(), X_OK) == 0) return full;
    }
    if (pos == std::string_view::npos) break;
    sv.remove_prefix(pos + 1);
  }
  return {};
}

std::string Trim(std::string s) {
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
  size_t b = 0;
  while (b < s.size() && (s[b] == ' ' || s[b] == '\t')) b++;
  return s.substr(b);
}

// Runs a command, capturing stdout. Returns "" on failure.
std::string RunCapture(const std::vector<std::string>& args) {
  if (args.empty()) return {};
  int pipefd[2];
  if (::pipe(pipefd) != 0) return {};
  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    return {};
  }
  if (pid == 0) {
    ::close(pipefd[0]);
    ::dup2(pipefd[1], STDOUT_FILENO);
    ::close(pipefd[1]);
    const int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      ::dup2(devnull, STDIN_FILENO);
      ::dup2(devnull, STDERR_FILENO);
      ::close(devnull);
    }
    std::vector<char*> argv;
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    ::execv(args[0].c_str(), argv.data());
    ::_exit(127);
  }
  ::close(pipefd[1]);
  std::string out;
  char buf[1024];
  ssize_t r;
  while ((r = ::read(pipefd[0], buf, sizeof(buf))) > 0) out.append(buf, static_cast<size_t>(r));
  ::close(pipefd[0]);
  int status = 0;
  ::waitpid(pid, &status, 0);
  return out;
}

void RunDetached(const std::vector<std::string>& args) {
  RunCapture(args);
}

bool ReadExactlyFd(int fd, uint8_t* dst, size_t n, const std::atomic<bool>& stop) {
  size_t got = 0;
  while (got < n && !stop.load(std::memory_order_acquire)) {
    const ssize_t r = ::read(fd, dst + got, n - got);
    if (r < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (r == 0) return false;
    got += static_cast<size_t>(r);
  }
  return got == n;
}

struct OpusEncoderApi {
  struct State;
  void* lib = nullptr;
  State* (*create)(int32_t, int, int, int*) = nullptr;
  int (*ctl)(State*, int, ...) = nullptr;
  int32_t (*encode)(State*, const int16_t*, int, unsigned char*, int32_t) = nullptr;
  void (*destroy)(State*) = nullptr;
  bool Load() {
    for (const char* name : {"libopus.so.0", "libopus.so"}) {
      lib = ::dlopen(name, RTLD_NOW | RTLD_LOCAL);
      if (lib) break;
    }
    if (!lib) return false;
    create = reinterpret_cast<decltype(create)>(::dlsym(lib, "opus_encoder_create"));
    ctl = reinterpret_cast<decltype(ctl)>(::dlsym(lib, "opus_encoder_ctl"));
    encode = reinterpret_cast<decltype(encode)>(::dlsym(lib, "opus_encode"));
    destroy = reinterpret_cast<decltype(destroy)>(::dlsym(lib, "opus_encoder_destroy"));
    if (!create || !ctl || !encode || !destroy) {
      ::dlclose(lib);
      lib = nullptr;
      return false;
    }
    return true;
  }
  ~OpusEncoderApi() {
    if (lib) ::dlclose(lib);
  }
};

struct OpusDecoderApi {
  struct State;
  void* lib = nullptr;
  State* (*create)(int32_t, int, int*) = nullptr;
  int32_t (*decode)(State*, const unsigned char*, int32_t, int16_t*, int, int) = nullptr;
  void (*destroy)(State*) = nullptr;
  bool Load() {
    for (const char* name : {"libopus.so.0", "libopus.so"}) {
      lib = ::dlopen(name, RTLD_NOW | RTLD_LOCAL);
      if (lib) break;
    }
    if (!lib) return false;
    create = reinterpret_cast<decltype(create)>(::dlsym(lib, "opus_decoder_create"));
    decode = reinterpret_cast<decltype(decode)>(::dlsym(lib, "opus_decode"));
    destroy = reinterpret_cast<decltype(destroy)>(::dlsym(lib, "opus_decoder_destroy"));
    if (!create || !decode || !destroy) {
      ::dlclose(lib);
      lib = nullptr;
      return false;
    }
    return true;
  }
  ~OpusDecoderApi() {
    if (lib) ::dlclose(lib);
  }
};

bool OpusLoadable() {
  OpusEncoderApi api;
  return api.Load();
}

// Spawns a child with a pipe on the given std stream. Returns pid; the parent
// end of the pipe is written to *fd_out.
pid_t SpawnWithPipe(const std::string& prog, const std::vector<std::string>& args, bool stdin_pipe, int* fd_out) {
  int pipefd[2];
  if (::pipe(pipefd) != 0) return -1;
  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    return -1;
  }
  if (pid == 0) {
    const int devnull = ::open("/dev/null", O_RDWR);
    if (stdin_pipe) {
      ::dup2(pipefd[0], STDIN_FILENO);
      if (devnull >= 0) {
        ::dup2(devnull, STDOUT_FILENO);
        ::dup2(devnull, STDERR_FILENO);
      }
    } else {
      ::dup2(pipefd[1], STDOUT_FILENO);
      if (devnull >= 0) {
        ::dup2(devnull, STDIN_FILENO);
        ::dup2(devnull, STDERR_FILENO);
      }
    }
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    if (devnull >= 0) ::close(devnull);
    std::vector<char*> argv;
    argv.push_back(const_cast<char*>(prog.c_str()));
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    ::execv(prog.c_str(), argv.data());
    ::_exit(127);
  }
  if (stdin_pipe) {
    ::close(pipefd[0]);
    *fd_out = pipefd[1];
  } else {
    ::close(pipefd[1]);
    *fd_out = pipefd[0];
  }
  return pid;
}

void KillAndReap(pid_t pid) {
  if (pid <= 0) return;
  ::kill(pid, SIGTERM);
  int status = 0;
  pid_t r = ::waitpid(pid, &status, WNOHANG);
  if (r == 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    ::kill(pid, SIGKILL);
    ::waitpid(pid, &status, 0);
  }
}

std::vector<std::string> SplitLines(const std::string& s) {
  std::vector<std::string> out;
  size_t pos = 0;
  while (pos < s.size()) {
    const size_t nl = s.find('\n', pos);
    out.push_back(s.substr(pos, nl == std::string::npos ? nl : nl - pos));
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  return out;
}

std::string Unquote(std::string s) {
  s = Trim(s);
  if (s.size() >= 2 && s.front() == '"' && s.back() == '"') s = s.substr(1, s.size() - 2);
  return s;
}

struct SinkInputInfo {
  std::string id;
  std::string app;
  std::string media;
  std::string binary;
};

std::vector<SinkInputInfo> ListSinkInputs(const std::string& pactl) {
  std::vector<SinkInputInfo> out;
  SinkInputInfo cur;
  bool have = false;
  auto flush = [&]() {
    if (have && !cur.id.empty()) out.push_back(cur);
    cur = SinkInputInfo{};
    have = false;
  };
  for (const auto& line : SplitLines(RunCapture({pactl, "list", "sink-inputs"}))) {
    const std::string t = Trim(line);
    if (t.rfind("Sink Input #", 0) == 0) {
      flush();
      cur.id = Trim(t.substr(12));
      have = true;
    } else if (t.rfind("application.name = ", 0) == 0) {
      cur.app = Unquote(t.substr(19));
    } else if (t.rfind("media.name = ", 0) == 0) {
      cur.media = Unquote(t.substr(13));
    } else if (t.rfind("application.process.binary = ", 0) == 0) {
      cur.binary = Unquote(t.substr(29));
    }
  }
  flush();
  return out;
}

bool AppMatches(const VoiceAppMatch& m, const SinkInputInfo& in) {
  if (!m.app.empty()) {
    const bool app_ok = m.app == in.app || m.app == in.binary ||
                        in.app.find(m.app) != std::string::npos ||
                        in.binary.find(m.app) != std::string::npos;
    if (!app_ok) return false;
  }
  if (!m.name.empty() && in.media != m.name &&
      in.media.find(m.name) == std::string::npos) {
    return false;
  }
  return true;
}

bool WaitForSink(const std::string& pactl, const std::string& name) {
  for (int i = 0; i < 30; i++) {
    if (RunCapture({pactl, "list", "short", "sinks"}).find(name) != std::string::npos) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  return false;
}

}  // namespace

std::string VoiceDefaultSink() {
  const std::string pactl = FindExecutable("pactl");
  if (pactl.empty()) return {};
  return Trim(RunCapture({pactl, "get-default-sink"}));
}

std::string VoiceDefaultMicSource() {
  const std::string pactl = FindExecutable("pactl");
  if (pactl.empty()) return {};
  const std::string def = Trim(RunCapture({pactl, "get-default-source"}));
  auto is_monitor = [](const std::string& n) {
    return n.size() > 8 && n.compare(n.size() - 8, 8, ".monitor") == 0;
  };
  if (!def.empty() && !is_monitor(def)) return def;
  // Fall back to the first non-monitor source that is not our virtual sink.
  const std::string list = RunCapture({pactl, "list", "short", "sources"});
  for (const auto& line : SplitLines(list)) {
    // Columns: id, name, driver, sample spec, state (tab separated).
    std::vector<std::string> cols;
    size_t p = 0;
    while (p < line.size()) {
      const size_t tab = line.find('\t', p);
      cols.push_back(line.substr(p, tab == std::string::npos ? tab : tab - p));
      if (tab == std::string::npos) break;
      p = tab + 1;
    }
    if (cols.size() >= 2 && !is_monitor(cols[1]) &&
        cols[1].find(kVirtualSink) == std::string::npos) {
      return cols[1];
    }
  }
  return {};
}

bool VoiceAvailable() {
  const bool tools = !FindExecutable("parec").empty() || !FindExecutable("pw-cat").empty();
  return tools && OpusLoadable();
}

// ---------------------------------------------------------------- VoiceRouter

VoiceRouter::~VoiceRouter() { Teardown(); }

bool VoiceRouter::Setup(std::string* physical_out, const std::string& physical_override) {
  if (active_) {
    if (physical_out) *physical_out = physical_sink_;
    return true;
  }
  const std::string pactl = FindExecutable("pactl");
  if (pactl.empty()) return false;

  const std::string original = physical_override.empty() ? VoiceDefaultSink() : physical_override;
  if (original.empty() || original == kVirtualSink) return false;

  // Create the virtual sink every other application plays into. A combine
  // sink whose only slave is the physical sink: the local user keeps hearing
  // system audio, and (unlike a null sink on PipeWire) its monitor source
  // really carries the mixed signal for the system-audio tap.
  const std::string module = Trim(RunCapture({pactl, "load-module", "module-combine-sink",
                                              std::string("sink_name=") + kVirtualSink,
                                              "sink_properties=device.description=OpenRemote-System",
                                              "slave=" + original}));
  if (module.empty()) return false;

  // Wait until the sink shows up (PipeWire may need a moment to register it).
  bool found = false;
  for (int i = 0; i < 30 && !found; i++) {
    const std::string sinks = RunCapture({pactl, "list", "short", "sinks"});
    found = sinks.find(kVirtualSink) != std::string::npos;
    if (!found) std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  if (!found) {
    RunDetached({pactl, "unload-module", module});
    return false;
  }

  physical_sink_ = original;
  original_sink_ = original;
  module_index_ = module;
  active_ = true;

  // New streams now land on the virtual sink; move existing ones over.
  // Our own voice player (pw-cat) targets the physical sink explicitly and
  // must never be moved into the virtual sink.
  RunDetached({pactl, "set-default-sink", kVirtualSink});
  const std::string inputs = RunCapture({pactl, "list", "sink-inputs"});
  std::string current_id;
  auto flush = [&](const std::string& app) {
    if (current_id.empty()) return;
    if (app.find("pw-cat") != std::string::npos) return;
    RunDetached({pactl, "move-sink-input", current_id, kVirtualSink});
  };
  std::string current_app;
  for (const auto& line : SplitLines(inputs)) {
    const std::string t = Trim(line);
    if (t.rfind("Sink Input #", 0) == 0) {
      flush(current_app);
      current_id = t.substr(12);
      current_app.clear();
    } else if (t.rfind("application.name = ", 0) == 0) {
      current_app = t.substr(19);
    }
  }
  flush(current_app);

  std::fprintf(stderr, "openremote voice: system audio isolated on %s (physical %s)\n",
               kVirtualSink, physical_sink_.c_str());
  if (physical_out) *physical_out = physical_sink_;
  return true;
}

void VoiceRouter::Teardown() {
  StopAppWatcher();
  if (!active_ && !app_capture_) return;
  active_ = false;
  const std::string pactl = FindExecutable("pactl");
  if (!pactl.empty()) {
    // Move streams back first so they survive the sink unloading.
    const std::string inputs = RunCapture({pactl, "list", "sink-inputs"});
    std::string current_id;
    auto flush = [&](const std::string& app) {
      if (current_id.empty()) return;
      if (app.find("pw-cat") != std::string::npos) return;
      RunDetached({pactl, "move-sink-input", current_id, original_sink_});
    };
    std::string current_app;
    for (const auto& line : SplitLines(inputs)) {
      const std::string t = Trim(line);
      if (t.rfind("Sink Input #", 0) == 0) {
        flush(current_app);
        current_id = t.substr(12);
        current_app.clear();
      } else if (t.rfind("application.name = ", 0) == 0) {
        current_app = t.substr(19);
      }
    }
    flush(current_app);
    RunDetached({pactl, "set-default-sink", original_sink_});
  }
  KillAndReap(loopback_pid_);
  loopback_pid_ = -1;  // legacy field: combine topology needs no loopback process
  if (!pactl.empty() && !module_index_.empty()) {
    RunDetached({pactl, "unload-module", module_index_});
  }
  module_index_.clear();
  physical_sink_.clear();
  original_sink_.clear();
  if (!pactl.empty() && app_capture_) {
    if (!appcap_module_.empty()) RunDetached({pactl, "unload-module", appcap_module_});
    if (!silent_module_.empty()) RunDetached({pactl, "unload-module", silent_module_});
  }
  app_capture_ = false;
  appcap_module_.clear();
  silent_module_.clear();
}

bool VoiceRouter::SetPhysicalSink(const std::string& name) {
  if (name.empty() || name == kVirtualSink) return false;
  if (active_ && name == physical_sink_) return true;
  const bool had_app = app_capture_;
  std::vector<VoiceAppMatch> matches;
  {
    std::lock_guard<std::mutex> lock(app_mu_);
    matches = app_matches_;
  }
  Teardown();
  std::string out;
  if (!Setup(&out, name)) {
    // The requested sink is gone (unplugged?): fall back to the default.
    if (!Setup(&out, "")) return false;
  }
  if (had_app && EnsureAppCapture() && !matches.empty()) StartAppWatcher(matches);
  return true;
}

bool VoiceRouter::EnsureAppCapture() {
  if (app_capture_) return true;
  const std::string pactl = FindExecutable("pactl");
  if (pactl.empty()) return false;
  const std::string silent = Trim(RunCapture({pactl, "load-module", "module-null-sink",
                                              std::string("sink_name=") + kSilentSink,
                                              "sink_properties=device.description=OpenRemote-Silent"}));
  if (silent.empty() || !WaitForSink(pactl, kSilentSink)) {
    if (!silent.empty()) RunDetached({pactl, "unload-module", silent});
    return false;
  }
  const std::string combine = Trim(RunCapture({pactl, "load-module", "module-combine-sink",
                                               std::string("sink_name=") + kAppCaptureSink,
                                               "sink_properties=device.description=OpenRemote-AppCapture",
                                               std::string("slave=") + kSilentSink}));
  if (combine.empty() || !WaitForSink(pactl, kAppCaptureSink)) {
    if (!combine.empty()) RunDetached({pactl, "unload-module", combine});
    RunDetached({pactl, "unload-module", silent});
    return false;
  }
  silent_module_ = silent;
  appcap_module_ = combine;
  app_capture_ = true;
  return true;
}

void VoiceRouter::MoveAppStreams(const std::vector<VoiceAppMatch>& matches) {
  if (matches.empty() || !app_capture_) return;
  const std::string pactl = FindExecutable("pactl");
  if (pactl.empty()) return;
  for (const auto& input : ListSinkInputs(pactl)) {
    for (const auto& m : matches) {
      if (AppMatches(m, input)) {
        RunDetached({pactl, "move-sink-input", input.id, kAppCaptureSink});
        break;
      }
    }
  }
}

void VoiceRouter::ReleaseAppCapture() {
  StopAppWatcher();
  if (!app_capture_) return;
  const std::string pactl = FindExecutable("pactl");
  if (pactl.empty()) return;
  const std::string dest = !original_sink_.empty() ? original_sink_
                        : !physical_sink_.empty()  ? physical_sink_
                                                    : VoiceDefaultSink();
  if (dest.empty() || dest == kAppCaptureSink) return;
  std::vector<VoiceAppMatch> matches;
  {
    std::lock_guard<std::mutex> lock(app_mu_);
    matches = app_matches_;
  }
  for (const auto& input : ListSinkInputs(pactl)) {
    for (const auto& m : matches) {
      if (AppMatches(m, input)) {
        RunDetached({pactl, "move-sink-input", input.id, dest});
        break;
      }
    }
  }
}

void VoiceRouter::StartAppWatcher(std::vector<VoiceAppMatch> matches) {
  StopAppWatcher();
  {
    std::lock_guard<std::mutex> lock(app_mu_);
    app_matches_ = matches;
  }
  if (matches.empty()) return;
  watcher_stop_.store(false, std::memory_order_release);
  MoveAppStreams(matches);
  watcher_ = std::thread([this]() {
    while (!watcher_stop_.load(std::memory_order_acquire)) {
      for (int i = 0; i < 20 && !watcher_stop_.load(std::memory_order_acquire); i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
      if (watcher_stop_.load(std::memory_order_acquire)) break;
      std::vector<VoiceAppMatch> current;
      {
        std::lock_guard<std::mutex> lock(app_mu_);
        current = app_matches_;
      }
      MoveAppStreams(current);
    }
  });
}

void VoiceRouter::StopAppWatcher() {
  watcher_stop_.store(true, std::memory_order_release);
  if (watcher_.joinable()) watcher_.join();
}

// ---------------------------------------------------------------- VoiceCapture

struct VoiceCapture::Impl {
  struct Source {
    pid_t pid = -1;
    int fd = -1;
    std::thread reader;
    std::mutex mu;
    std::condition_variable cv;
    std::deque<std::vector<int16_t>> frames;
    bool done = false;
  };
  std::atomic<bool> stop{false};
  bool running = false;
  std::vector<std::unique_ptr<Source>> sources;
  std::thread encoder_thread;
  OpusEncoderApi opus;
  OpusEncoderApi::State* encoder = nullptr;
  Callback callback;
};

VoiceCapture::VoiceCapture() : impl_(new Impl) {}
VoiceCapture::~VoiceCapture() {
  Stop();
  delete impl_;
}

bool VoiceCapture::Running() const { return impl_ && impl_->running; }

bool VoiceCapture::Start(const std::vector<std::string>& devices, Callback on_packet) {
  Stop();
  const std::string parec = FindExecutable("parec");
  if (parec.empty()) return false;
  std::vector<std::string> wanted;
  for (const auto& d : devices) {
    if (!d.empty()) wanted.push_back(d);
  }
  if (wanted.empty()) return false;
  if (!impl_->opus.Load()) return false;
  int error = 0;
  impl_->encoder = impl_->opus.create(kRate, kChannels, kOpusAppRestrictedLowdelay, &error);
  if (!impl_->encoder) return false;
  impl_->opus.ctl(impl_->encoder, kOpusSetBitrateRequest, 48000);
  impl_->callback = on_packet;
  impl_->stop.store(false, std::memory_order_release);

  for (const auto& device : wanted) {
    int fd = -1;
    const pid_t pid = SpawnWithPipe(
        parec,
        {"--raw", "--format=s16le", "--rate=48000", "--channels=2",
         "--latency-msec=20", "--process-time-msec=10",
         "--device=" + device},
        false, &fd);
    if (pid < 0 || fd < 0) continue;
    auto src = std::make_unique<Impl::Source>();
    src->pid = pid;
    src->fd = fd;
    Impl::Source* raw = src.get();
    src->reader = std::thread([this, raw]() {
      std::vector<uint8_t> pcm(kPcmFrameBytes);
      while (!impl_->stop.load(std::memory_order_acquire)) {
        if (!ReadExactlyFd(raw->fd, pcm.data(), pcm.size(), impl_->stop)) break;
        std::vector<int16_t> frame(kFrameSamples * kChannels);
        std::memcpy(frame.data(), pcm.data(), kPcmFrameBytes);
        {
          std::lock_guard<std::mutex> lock(raw->mu);
          raw->frames.push_back(std::move(frame));
          while (raw->frames.size() > 64) raw->frames.pop_front();
        }
        raw->cv.notify_one();
      }
      {
        std::lock_guard<std::mutex> lock(raw->mu);
        raw->done = true;
      }
      raw->cv.notify_all();
    });
    impl_->sources.push_back(std::move(src));
  }
  if (impl_->sources.empty()) {
    impl_->opus.destroy(impl_->encoder);
    impl_->encoder = nullptr;
    return false;
  }

  impl_->running = true;
  impl_->encoder_thread = std::thread([this]() {
    std::vector<int32_t> mix(kFrameSamples * kChannels);
    std::vector<int16_t> pcm(kFrameSamples * kChannels);
    uint8_t packet[2048];
    while (!impl_->stop.load(std::memory_order_acquire)) {
      std::fill(mix.begin(), mix.end(), 0);
      for (const auto& src : impl_->sources) {
        std::vector<int16_t> frame;
        {
          std::unique_lock<std::mutex> lock(src->mu);
          src->cv.wait_for(lock, std::chrono::milliseconds(30), [&]() {
            return !src->frames.empty() || src->done ||
                   impl_->stop.load(std::memory_order_acquire);
          });
          if (!src->frames.empty()) {
            frame = std::move(src->frames.front());
            src->frames.pop_front();
          }
        }
        for (size_t i = 0; i < frame.size() && i < mix.size(); i++) mix[i] += frame[i];
      }
      if (impl_->stop.load(std::memory_order_acquire)) break;
      for (size_t i = 0; i < mix.size(); i++) {
        pcm[i] = static_cast<int16_t>(std::clamp(mix[i], static_cast<int32_t>(-32767),
                                                  static_cast<int32_t>(32767)));
      }
      const int32_t n = impl_->opus.encode(impl_->encoder, pcm.data(), kFrameSamples,
                                           packet, static_cast<int32_t>(sizeof(packet)));
      if (n > 0 && impl_->callback) impl_->callback(packet, static_cast<size_t>(n));
    }
  });
  return true;
}

void VoiceCapture::Stop() {
  if (!impl_) return;
  impl_->stop.store(true, std::memory_order_release);
  for (const auto& src : impl_->sources) {
    if (src->pid > 0) ::kill(src->pid, SIGTERM);
    src->cv.notify_all();
  }
  for (const auto& src : impl_->sources) {
    if (src->reader.joinable()) src->reader.join();
  }
  if (impl_->encoder_thread.joinable()) impl_->encoder_thread.join();
  for (const auto& src : impl_->sources) {
    if (src->fd >= 0) ::close(src->fd);
    KillAndReap(src->pid);
  }
  impl_->sources.clear();
  if (impl_->encoder) {
    impl_->opus.destroy(impl_->encoder);
    impl_->encoder = nullptr;
  }
  impl_->callback = nullptr;
  impl_->running = false;
}

// ----------------------------------------------------------------- VoicePlayer

struct VoicePlayer::Impl {
  pid_t pid = -1;
  int fd = -1;
  std::string target;
  OpusDecoderApi opus;
  OpusDecoderApi::State* decoder = nullptr;
};

VoicePlayer::VoicePlayer() : impl_(new Impl) {}
VoicePlayer::~VoicePlayer() {
  Stop();
  delete impl_;
}

bool VoicePlayer::Active() const { return impl_ && impl_->pid > 0; }

bool VoicePlayer::Start(const std::string& target_sink) {
  Stop();
  const std::string pwcat = FindExecutable("pw-cat");
  const std::string paplay = FindExecutable("paplay");
  if (pwcat.empty() && paplay.empty()) {
    std::fprintf(stderr, "openremote voice player: no pw-cat/paplay in PATH\n");
    return false;
  }
  if (!impl_->opus.Load()) {
    std::fprintf(stderr, "openremote voice player: libopus load failed\n");
    return false;
  }
  int error = 0;
  impl_->decoder = impl_->opus.create(kRate, kChannels, &error);
  if (!impl_->decoder) {
    std::fprintf(stderr, "openremote voice player: decoder create failed (%d)\n", error);
    return false;
  }

  int fd = -1;
  pid_t pid = -1;
  if (!pwcat.empty()) {
    std::vector<std::string> args = {"--playback", "--raw", "--media-type", "Audio",
                                     "--format", "s16", "--rate", "48000", "--channels", "2"};
    if (!target_sink.empty()) {
      args.push_back("--target");
      args.push_back(target_sink);
    }
    args.push_back("-");
    pid = SpawnWithPipe(pwcat, args, true, &fd);
  } else {
    std::vector<std::string> args = {"--raw", "--format=s16le", "--rate=48000", "--channels=2"};
    if (!target_sink.empty()) {
      args.push_back("--device=" + target_sink);
    }
    pid = SpawnWithPipe(paplay, args, true, &fd);
  }
  if (pid < 0 || fd < 0) {
    std::fprintf(stderr, "openremote voice player: spawn failed pid=%d fd=%d\n", (int)pid, fd);
    impl_->opus.destroy(impl_->decoder);
    impl_->decoder = nullptr;
    return false;
  }
  impl_->pid = pid;
  impl_->fd = fd;
  impl_->target = target_sink;
  return true;
}

void VoicePlayer::SetTarget(const std::string& target_sink) {
  if (!Active() || impl_->target == target_sink) return;
  Stop();
  Start(target_sink);
}

void VoicePlayer::WritePacket(const uint8_t* opus_packet, size_t size) {
  if (!impl_->decoder || impl_->fd < 0 || size == 0) return;
  int16_t pcm[kFrameSamples * kChannels];
  const int32_t samples = impl_->opus.decode(
      impl_->decoder, opus_packet, static_cast<int32_t>(size), pcm,
      kFrameSamples * kChannels, 0);
  if (samples <= 0) return;
  const uint8_t* bytes = reinterpret_cast<const uint8_t*>(pcm);
  const size_t total = static_cast<size_t>(samples) * kChannels * sizeof(int16_t);
  size_t sent = 0;
  while (sent < total) {
    const ssize_t w = ::write(impl_->fd, bytes + sent, total - sent);
    if (w < 0) {
      if (errno == EINTR) continue;
      break;
    }
    sent += static_cast<size_t>(w);
  }
}

void VoicePlayer::Stop() {
  if (!impl_) return;
  if (impl_->fd >= 0) {
    ::close(impl_->fd);
    impl_->fd = -1;
  }
  KillAndReap(impl_->pid);
  impl_->pid = -1;
  if (impl_->decoder) {
    impl_->opus.destroy(impl_->decoder);
    impl_->decoder = nullptr;
  }
}

}  // namespace openremote_linux
