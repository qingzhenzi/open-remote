// SPDX-License-Identifier: GPL-3.0-only
// OpenRemote original portions only. Copyright (c) 2026 pepedd864.
// See LICENSE and NOTICE (GPLv3 section 7(b) attribution). No warranty.
// Third-party materials retain their own licenses. See THIRD_PARTY.md.

#include "linux_wayland_clipboard.h"

#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>

namespace openremote_linux {

namespace {

constexpr size_t kClipboardV1Max = 4096;
constexpr size_t kClipboardV2TextMax = 128 << 10;

std::optional<std::string> FindInPath(const char* name) {
  if (const char* path = std::getenv("PATH")) {
    std::string_view sv(path);
    while (!sv.empty()) {
      const size_t pos = sv.find(':');
      const std::string dir = std::string(sv.substr(0, pos));
      const std::string candidate = (dir.empty() ? std::string(".") : dir) + "/" + name;
      if (::access(candidate.c_str(), X_OK) == 0) return candidate;
      if (pos == std::string_view::npos) break;
      sv.remove_prefix(pos + 1);
    }
  }
  const std::string usr_bin = std::string("/usr/bin/") + name;
  if (::access(usr_bin.c_str(), X_OK) == 0) return usr_bin;
  return std::nullopt;
}

bool IsValidText(const std::string& s) {
  size_t i = 0;
  auto byte_at = [&](size_t idx) -> unsigned char {
    return static_cast<unsigned char>(s[idx]);
  };
  while (i < s.size()) {
    const unsigned char c = byte_at(i);
    if (c == 0) return false;
    if (c < 0x80) {
      ++i;
    } else if ((c & 0xe0) == 0xc0) {
      if (i + 1 >= s.size() || (byte_at(i + 1) & 0xc0) != 0x80) return false;
      const uint32_t cp = ((c & 0x1fu) << 6) | (byte_at(i + 1) & 0x3fu);
      if (cp < 0x80) return false;
      i += 2;
    } else if ((c & 0xf0) == 0xe0) {
      if (i + 2 >= s.size() || (byte_at(i + 1) & 0xc0) != 0x80 || (byte_at(i + 2) & 0xc0) != 0x80) return false;
      const uint32_t cp = ((c & 0x0fu) << 12) | ((byte_at(i + 1) & 0x3fu) << 6) | (byte_at(i + 2) & 0x3fu);
      if (cp < 0x800 || (cp >= 0xd800 && cp <= 0xdfff)) return false;
      i += 3;
    } else if ((c & 0xf0) == 0xf0) {
      if (i + 3 >= s.size() || (byte_at(i + 1) & 0xc0) != 0x80 || (byte_at(i + 2) & 0xc0) != 0x80 ||
          (byte_at(i + 3) & 0xc0) != 0x80) {
        return false;
      }
      const uint32_t cp = ((c & 0x07u) << 18) | ((byte_at(i + 1) & 0x3fu) << 12) |
                          ((byte_at(i + 2) & 0x3fu) << 6) | (byte_at(i + 3) & 0x3fu);
      if (cp < 0x10000 || cp > 0x10ffff) return false;
      i += 4;
    } else {
      return false;
    }
  }
  return true;
}

// Content hash used as the clipboard-v2 revision: changes whenever the
// selection text changes, stable while it does not.
std::string RevisionOf(const std::string& text) {
  uint64_t hash = 1469598103934665603ULL;
  for (const unsigned char ch : text) {
    hash ^= ch;
    hash *= 1099511628211ULL;
  }
  char buf[40];
  std::snprintf(buf, sizeof(buf), "%016llx-%zu",
                static_cast<unsigned long long>(hash), text.size());
  return buf;
}

struct ReadResult {
  bool ok = false;
  std::string text;
  std::string revision;
};

struct WaylandClipboardImpl {
  std::optional<std::string> paste_bin;
  std::optional<std::string> copy_bin;

  ReadResult Read() {
    ReadResult result;
    if (!paste_bin) return result;
    int pipefd[2];
    if (::pipe(pipefd) < 0) return result;
    const pid_t pid = ::fork();
    if (pid < 0) {
      ::close(pipefd[0]);
      ::close(pipefd[1]);
      return result;
    }
    if (pid == 0) {
      ::dup2(pipefd[1], STDOUT_FILENO);
      ::close(pipefd[0]);
      ::close(pipefd[1]);
      const int devnull = ::open("/dev/null", O_WRONLY);
      if (devnull >= 0) {
        ::dup2(devnull, STDERR_FILENO);
        ::close(devnull);
      }
      ::execl(paste_bin->c_str(), "wl-paste", "--no-newline", static_cast<char*>(nullptr));
      _exit(127);
    }
    ::close(pipefd[1]);
    std::string text;
    char buf[8192];
    bool overflow = false;
    for (;;) {
      const ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
      if (n < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (n == 0) break;
      if (text.size() + static_cast<size_t>(n) > kClipboardV2TextMax + 1) {
        overflow = true;
      } else if (!overflow) {
        text.append(buf, static_cast<size_t>(n));
      }
    }
    ::close(pipefd[0]);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (overflow || !WIFEXITED(status) || WEXITSTATUS(status) != 0) return result;
    if (!IsValidText(text)) return result;
    result.ok = true;
    result.text = text;
    result.revision = RevisionOf(text);
    return result;
  }

  bool Write(const std::string& text) {
    if (!copy_bin) return false;
    int pipefd[2];
    if (::pipe(pipefd) < 0) return false;
    const pid_t pid = ::fork();
    if (pid < 0) {
      ::close(pipefd[0]);
      ::close(pipefd[1]);
      return false;
    }
    if (pid == 0) {
      ::dup2(pipefd[0], STDIN_FILENO);
      ::close(pipefd[0]);
      ::close(pipefd[1]);
      const int devnull = ::open("/dev/null", O_WRONLY);
      if (devnull >= 0) {
        ::dup2(devnull, STDERR_FILENO);
        ::close(devnull);
      }
      // wl-copy daemonizes itself to hold the selection after this parent
      // exits; no --foreground needed.
      ::execl(copy_bin->c_str(), "wl-copy", static_cast<char*>(nullptr));
      _exit(127);
    }
    ::close(pipefd[0]);
    size_t sent = 0;
    bool ok = true;
    while (sent < text.size()) {
      const ssize_t n = ::write(pipefd[1], text.data() + sent, text.size() - sent);
      if (n < 0) {
        if (errno == EINTR) continue;
        ok = false;
        break;
      }
      sent += static_cast<size_t>(n);
    }
    ::close(pipefd[1]);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return ok && WIFEXITED(status) && WEXITSTATUS(status) == 0;
  }
};

}  // namespace

struct WaylandClipboard::Impl {
  WaylandClipboardImpl inner;
};

WaylandClipboard::WaylandClipboard() : impl_(new Impl()) {}
WaylandClipboard::~WaylandClipboard() { delete impl_; }

bool WaylandClipboard::Start(const std::string&) {
  impl_->inner.paste_bin = FindInPath("wl-paste");
  impl_->inner.copy_bin = FindInPath("wl-copy");
  if (!impl_->inner.paste_bin || !impl_->inner.copy_bin) {
    std::fprintf(stderr,
                 "wayland_clipboard: wl-copy/wl-paste not found (install wl-clipboard)\n");
    return false;
  }
  return true;
}

void WaylandClipboard::Stop() {
  // wl-copy/wl-paste invocations are short-lived; nothing to tear down.
  impl_->inner.paste_bin.reset();
  impl_->inner.copy_bin.reset();
}

JsonObject WaylandClipboard::HandleV1(const JsonObject& clip) {
  const std::string action = json::Str(clip, "action");
  if (action == "read") {
    const auto res = impl_->inner.Read();
    if (res.ok && res.text.size() <= kClipboardV1Max) {
      return JsonObject{{"action", "text"}, {"text", res.text}};
    }
    return JsonObject{{"action", "unavailable"}};
  }
  if (action == "write") {
    const std::string text = json::Str(clip, "text");
    if (text.size() <= kClipboardV1Max && impl_->inner.Write(text)) {
      return JsonObject{{"action", "written"}};
    }
    return JsonObject{{"action", "unavailable"}};
  }
  return JsonObject{{"action", "unavailable"}};
}

JsonObject WaylandClipboard::HandleV2(const JsonObject& rich_clip) {
  const std::string id = json::Str(rich_clip, "id");
  const std::string action = json::Str(rich_clip, "action");
  JsonObject reply{{"id", id}, {"action", "unavailable"}};

  if (action == "read") {
    const auto res = impl_->inner.Read();
    if (!res.ok) return reply;
    reply["revision"] = res.revision;
    const std::string known = json::Str(rich_clip, "revision");
    if (known == "baseline" || known == res.revision) {
      reply["action"] = "unchanged";
      return reply;
    }
    if (!res.text.empty() && res.text.size() <= kClipboardV2TextMax) {
      reply["action"] = "data";
      reply["revision"] = res.revision;
      reply["format"] = "text/plain";
      reply["data"] = Base64Encode(reinterpret_cast<const uint8_t*>(res.text.data()), res.text.size());
    }
    return reply;
  }

  if (action == "write") {
    if (json::Str(rich_clip, "format") != "text/plain") return reply;
    auto decoded = Base64Decode(json::Str(rich_clip, "data"));
    if (!decoded || decoded->empty() || decoded->size() > kClipboardV2TextMax) return reply;
    std::string text(reinterpret_cast<const char*>(decoded->data()), decoded->size());
    if (!IsValidText(text)) return reply;
    if (impl_->inner.Write(text)) {
      reply["action"] = "written";
      reply["revision"] = RevisionOf(text);
    }
    return reply;
  }

  return reply;
}

}  // namespace openremote_linux
