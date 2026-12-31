// SPDX-License-Identifier: GPL-3.0-only
// OpenRemote original portions only. Copyright (c) 2026 pepedd864.
// See LICENSE and NOTICE (GPLv3 section 7(b) attribution). No warranty.
// Third-party materials retain their own licenses. See THIRD_PARTY.md.

// Mutual voice calls for the Linux worker with system-audio isolation.
//
// Topology (Helvum/PipeWire patchbay equivalent, created programmatically):
//   - Other applications play into the virtual sink "openremote-system",
//     a PulseAudio combine sink whose only slave is the physical sink, so
//     the local user still hears system audio on the speakers.
//   - The worker taps openremote-system.monitor for the system-audio track.
//     (A null sink's monitor ports carry no signal on PipeWire; the combine
//     sink is a real mixing node and its monitor works — verified by
//     recording a test tone through it.)
//   - Voice playback (viewer's microphone) goes to the physical sink via an
//     explicit --target, never into the virtual sink, so it cannot leak into
//     the system-audio tap.
//   - Voice capture reads the physical microphone directly and never touches
//     any monitor source, so system audio never leaks into the voice track.
#pragma once

#include <cstdint>
#include <functional>
#include <string>

namespace openremote_linux {

// True when the tools/libraries for voice exist (parec or pw-cat, libopus).
bool VoiceAvailable();

// Current default sink name via pactl ("" when unavailable).
std::string VoiceDefaultSink();

// The physical microphone source to capture (never a monitor), "" if none.
std::string VoiceDefaultMicSource();

// Creates the isolated system-audio routing described above. Teardown
// restores the original default sink and unloads the virtual sink.
class VoiceRouter {
 public:
  VoiceRouter() = default;
  ~VoiceRouter();
  VoiceRouter(const VoiceRouter&) = delete;
  VoiceRouter& operator=(const VoiceRouter&) = delete;

  // On success physical_out names the original (physical) sink. Returns
  // false (routing untouched) when PipeWire/Pulse tools are unavailable.
  bool Setup(std::string* physical_out);
  void Teardown();
  bool Active() const { return active_; }
  const std::string& PhysicalSink() const { return physical_sink_; }

 private:
  bool active_ = false;
  std::string physical_sink_;
  std::string original_sink_;
  std::string module_index_;
  int loopback_pid_ = -1;
};

// Host microphone -> Opus packets (48 kHz stereo, 20 ms) via parec.
class VoiceCapture {
 public:
  using Callback = std::function<void(const uint8_t* opus_packet, size_t size)>;
  VoiceCapture();
  ~VoiceCapture();
  VoiceCapture(const VoiceCapture&) = delete;
  VoiceCapture& operator=(const VoiceCapture&) = delete;

  bool Start(const std::string& source, Callback on_packet);
  void Stop();

 private:
  struct Impl;
  Impl* impl_ = nullptr;
};

// Viewer microphone Opus packets -> physical sink playback (pw-cat).
class VoicePlayer {
 public:
  VoicePlayer();
  ~VoicePlayer();
  VoicePlayer(const VoicePlayer&) = delete;
  VoicePlayer& operator=(const VoicePlayer&) = delete;

  // target_sink empty means the current default sink.
  bool Start(const std::string& target_sink);
  void WritePacket(const uint8_t* opus_packet, size_t size);
  void Stop();
  bool Active() const;

 private:
  struct Impl;
  Impl* impl_ = nullptr;
};

}  // namespace openremote_linux
