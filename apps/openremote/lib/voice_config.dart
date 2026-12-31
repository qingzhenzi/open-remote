// SPDX-License-Identifier: GPL-3.0-only
// OpenRemote original portions only. Copyright (c) 2026 pepedd864.
// See LICENSE and NOTICE (GPLv3 section 7(b) attribution). No warranty.
// Third-party materials retain their own licenses. See THIRD_PARTY.md.

import 'dart:convert';

import 'package:shared_preferences/shared_preferences.dart';

/// Persisted Linux voice/audio device choices (see
/// pages/voice_audio_settings.dart). The same map is handed to the host at
/// start and forwarded live through the native channel; the capture worker
/// applies it immediately, including mid-session.
const _kPlaybackSink = 'voice.playbackSink';
const _kSystemSink = 'voice.systemSink';
const _kSources = 'voice.sources';

class VoiceConfig {
  const VoiceConfig({this.playbackSink, this.systemSink, this.sources});
  final String? playbackSink;
  final String? systemSink;
  final List<Map<String, Object?>>? sources;

  bool get isEmpty => playbackSink == null && systemSink == null && sources == null;

  Map<String, Object?> toWire() => {
    if (playbackSink != null) 'playbackSink': playbackSink,
    if (systemSink != null) 'systemSink': systemSink,
    if (sources != null) 'sources': sources,
  };
}

Future<VoiceConfig> loadVoiceConfig() async {
  final prefs = await SharedPreferences.getInstance();
  List<Map<String, Object?>>? sources;
  final raw = prefs.getString(_kSources);
  if (raw != null) {
    try {
      final decoded = jsonDecode(raw);
      if (decoded is List) {
        sources = [
          for (final e in decoded)
            if (e is Map) e.map((k, v) => MapEntry('$k', v)),
        ];
      }
    } on FormatException {
      sources = null;
    }
  }
  return VoiceConfig(
    playbackSink: prefs.getString(_kPlaybackSink),
    systemSink: prefs.getString(_kSystemSink),
    sources: sources,
  );
}

/// Wire map for the next host start, or null when nothing was saved.
Future<Map<String, Object?>?> loadVoiceConfigWire() async {
  final config = await loadVoiceConfig();
  return config.isEmpty ? null : config.toWire();
}

Future<void> saveVoiceConfig(VoiceConfig config) async {
  final prefs = await SharedPreferences.getInstance();
  Future<void> put(String key, String? value) =>
      value == null ? prefs.remove(key) : prefs.setString(key, value);
  await put(_kPlaybackSink, config.playbackSink);
  await put(_kSystemSink, config.systemSink);
  await put(
    _kSources,
    config.sources == null ? null : jsonEncode(config.sources),
  );
}
