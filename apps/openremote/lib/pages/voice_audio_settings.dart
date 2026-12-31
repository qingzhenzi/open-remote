// SPDX-License-Identifier: GPL-3.0-only
// OpenRemote original portions only. Copyright (c) 2026 pepedd864.
// See LICENSE and NOTICE (GPLv3 section 7(b) attribution). No warranty.
// Third-party materials retain their own licenses. See THIRD_PARTY.md.

import 'dart:convert';
import 'dart:io';

import 'package:flutter/foundation.dart' show defaultTargetPlatform, TargetPlatform;
import 'package:material_ui/material_ui.dart';
import 'package:openremote_native/openremote_native.dart';
import 'package:openremote_ui/openremote_ui.dart';

import '../strings.dart';
import '../voice_config.dart';

class _Device {
  const _Device(this.name, this.description);
  final String name;
  final String description;
}

class _AppStream {
  const _AppStream(this.app, this.title);
  final String app;
  final String title;
  String get key => 'app:$app\u0000$title';
}

/// Linux-only call audio routing: which physical sink the peer's voice
/// plays on, which sink the system-audio tap follows, and which sources
/// (microphones, sink monitors, or specific app streams) are sent as the
/// host's voice during a call. Changes apply to the running session
/// immediately and are remembered for the next one.
class VoiceAudioSettings extends StatefulWidget {
  const VoiceAudioSettings({super.key});

  @override
  State<VoiceAudioSettings> createState() => _VoiceAudioSettingsState();
}

class _VoiceAudioSettingsState extends State<VoiceAudioSettings> {
  List<_Device> _sinks = const [];
  List<_Device> _mics = const [];
  List<_Device> _monitors = const [];
  List<_AppStream> _apps = const [];
  String? _playbackSink;
  String? _systemSink;
  final Set<String> _sourceKeys = {};
  bool _loaded = false;

  bool get _isLinux =>
      defaultTargetPlatform == TargetPlatform.linux && Platform.isLinux;

  bool get _isWindows =>
      defaultTargetPlatform == TargetPlatform.windows && Platform.isWindows;

  bool get _supported => _isLinux || _isWindows;

  @override
  void initState() {
    super.initState();
    _init();
  }

  Future<void> _init() async {
    final saved = await loadVoiceConfig();
    if (!mounted) return;
    setState(() {
      _playbackSink = saved.playbackSink;
      _systemSink = saved.systemSink;
      _sourceKeys
        ..clear()
        ..addAll(saved.sources?.map(_sourceKeyOf) ?? const <String>[]);
      _loaded = true;
    });
    await _refresh();
    if (!saved.isEmpty) await _apply();
  }

  static String _sourceKeyOf(Map<String, Object?> source) {
    final type = source['type'];
    if (type == 'app') {
      return 'app:${source['app'] ?? ''}\u0000${source['name'] ?? ''}';
    }
    if (type == 'monitor') return 'mon:${source['id'] ?? ''}';
    return 'mic:${source['id'] ?? ''}';
  }

  Future<List<dynamic>> _pactlJson(List<String> args) async {
    try {
      final result = await Process.run('pactl', ['-f', 'json', ...args])
          .timeout(const Duration(seconds: 5));
      if (result.exitCode != 0) return const [];
      final decoded = jsonDecode('${result.stdout}');
      return decoded is List ? decoded : const [];
    } catch (_) {
      return const [];
    }
  }

  Future<void> _refresh() async {
    if (_isWindows) {
      // WASAPI endpoints: playback/system pick a render endpoint, the
      // source list is capture endpoints. No monitors/app streams here.
      final outs = await ORRemote.audioOutputs();
      final ins = await ORRemote.microphoneInputs();
      if (!mounted) return;
      setState(() {
        _sinks = [for (final d in outs) _Device(d.uid, d.name)];
        _mics = [for (final d in ins) _Device(d.uid, d.name)];
        _monitors = const [];
        _apps = const [];
      });
      return;
    }
    List<_Device> devices(List<dynamic> rows) => [
      for (final row in rows)
        if (row is Map && row['name'] is String)
          _Device(
            row['name'] as String,
            (row['description'] as String?) ?? (row['name'] as String),
          ),
    ];
    final sinks = devices(await _pactlJson(['list', 'sinks']))
        .where((d) => !d.name.startsWith('openremote-'))
        .toList();
    final sources = devices(await _pactlJson(['list', 'sources']))
        .where((d) => !d.name.startsWith('openremote-'))
        .toList();
    final inputs = await _pactlJson(['list', 'sink-inputs']);
    final seen = <String>{};
    final apps = <_AppStream>[];
    for (final row in inputs) {
      if (row is! Map) continue;
      final props = row['properties'];
      if (props is! Map) continue;
      final app = props['application.name'] as String? ?? '';
      if (app.isEmpty || app.toLowerCase().contains('openremote')) continue;
      final title = props['media.name'] as String? ?? app;
      final stream = _AppStream(app, title);
      if (seen.add(stream.key)) apps.add(stream);
    }
    if (!mounted) return;
    setState(() {
      _sinks = sinks;
      _mics = sources.where((d) => !d.name.endsWith('.monitor')).toList();
      _monitors = sources.where((d) => d.name.endsWith('.monitor')).toList();
      _apps = apps;
    });
  }

  VoiceConfig _current() => VoiceConfig(
    playbackSink: _playbackSink,
    systemSink: _systemSink,
    sources: [
      for (final d in _mics)
        if (_sourceKeys.contains('mic:${d.name}'))
          {'type': 'mic', 'id': d.name},
      for (final d in _monitors)
        if (_sourceKeys.contains('mon:${d.name}'))
          {'type': 'monitor', 'id': d.name},
      for (final a in _apps)
        if (_sourceKeys.contains(a.key))
          {'type': 'app', 'app': a.app, 'name': a.title},
      // Keep selections for devices that are currently unplugged so a
      // refresh does not silently drop them from the saved config.
      for (final key in _sourceKeys)
        if (key.startsWith('mic:') &&
            !_mics.any((d) => 'mic:${d.name}' == key))
          {'type': 'mic', 'id': key.substring(4)},
      for (final key in _sourceKeys)
        if (key.startsWith('mon:') &&
            !_monitors.any((d) => 'mon:${d.name}' == key))
          {'type': 'monitor', 'id': key.substring(4)},
      for (final key in _sourceKeys)
        if (key.startsWith('app:') && !_apps.any((a) => a.key == key))
          {
            'type': 'app',
            'app': key.substring(4).split('\u0000').first,
            'name': key.substring(4).split('\u0000').skip(1).join('\u0000'),
          },
    ],
  );

  Future<void> _apply() async {
    final config = _current();
    await saveVoiceConfig(config);
    await ORRemote.setVoiceConfig(config.toWire());
  }

  String? _known(String? value) =>
      value != null && _sinks.any((d) => d.name == value) ? value : null;

  Widget _sinkDropdown(
    BuildContext context,
    S s,
    String? value,
    ValueChanged<String?> onChanged,
  ) {
    final t = context.or.text;
    return DropdownButtonFormField<String?>(
      initialValue: _known(value),
      isExpanded: true,
      decoration: const InputDecoration(
        border: OutlineInputBorder(),
        isDense: true,
      ),
      items: [
        DropdownMenuItem<String?>(value: null, child: Text(s.voiceDefaultDevice, style: t.body)),
        for (final d in _sinks)
          DropdownMenuItem<String?>(
            value: d.name,
            child: Text(d.description, style: t.body, overflow: TextOverflow.ellipsis),
          ),
      ],
      onChanged: onChanged,
    );
  }

  Widget _checkRow(BuildContext context, String label, bool value, ValueChanged<bool?> onChanged) {
    final t = context.or.text;
    return CheckboxListTile(
      dense: true,
      controlAffinity: ListTileControlAffinity.leading,
      contentPadding: EdgeInsets.zero,
      title: Text(label, style: t.body),
      value: value,
      onChanged: onChanged,
    );
  }

  @override
  Widget build(BuildContext context) {
    if (!_supported) return const SizedBox.shrink();
    final s = S.of(context);
    final t = context.or.text;
    if (!_loaded) return const SizedBox.shrink();
    return Column(
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: [
        ORSectionHeader(
          title: s.voiceAudioSettings,
          trailing: IconButton(
            icon: const Icon(Icons.refresh),
            tooltip: s.voiceRefreshDevices,
            onPressed: _refresh,
          ),
        ),
        Text(s.voicePlaybackSink, style: t.caption),
        const SizedBox(height: 4),
        _sinkDropdown(context, s, _playbackSink, (v) {
          setState(() => _playbackSink = v);
          _apply();
        }),
        const SizedBox(height: ORSpace.md),
        Text(s.voiceSystemSink, style: t.caption),
        const SizedBox(height: 4),
        _sinkDropdown(context, s, _systemSink, (v) {
          setState(() => _systemSink = v);
          _apply();
        }),
        const SizedBox(height: ORSpace.lg),
        ORSectionHeader(title: s.voiceCaptureSources),
        for (final d in _mics)
          _checkRow(context, s.voiceSourceMic(d.description), _sourceKeys.contains('mic:${d.name}'), (v) {
            setState(() {
              v == true ? _sourceKeys.add('mic:${d.name}') : _sourceKeys.remove('mic:${d.name}');
            });
            _apply();
          }),
        for (final d in _monitors)
          _checkRow(context, s.voiceSourceMonitor(d.description), _sourceKeys.contains('mon:${d.name}'), (v) {
            setState(() {
              v == true ? _sourceKeys.add('mon:${d.name}') : _sourceKeys.remove('mon:${d.name}');
            });
            _apply();
          }),
        if (_apps.isNotEmpty) ...[
          const SizedBox(height: ORSpace.md),
          Text(s.voiceAppStreams, style: t.caption),
          for (final a in _apps)
            _checkRow(context, a.title == a.app ? a.app : '${a.app} — ${a.title}', _sourceKeys.contains(a.key), (v) {
              setState(() {
                v == true ? _sourceKeys.add(a.key) : _sourceKeys.remove(a.key);
              });
              _apply();
            }),
        ],
        if (_mics.isEmpty && _monitors.isEmpty && _apps.isEmpty)
          Padding(
            padding: const EdgeInsets.only(top: ORSpace.sm),
            child: Text(s.voiceNoSources, style: t.caption),
          ),
      ],
    );
  }
}
