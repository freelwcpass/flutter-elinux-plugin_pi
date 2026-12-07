// Copyright 2023 Sony Group Corporation. All rights reserved.
// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

import 'dart:async';

import 'package:flutter/foundation.dart';
import 'package:flutter/services.dart';
import 'package:flutter/widgets.dart';
import 'package:video_player_platform_interface/video_player_platform_interface.dart';

import 'messages.g.dart';

/// Native eLinux playback-health values for an optional diagnostics display.
@immutable
class ELinuxPlaybackDiagnostics {
  const ELinuxPlaybackDiagnostics({
    required this.sessionId,
    required this.bufferAheadSeconds,
    required this.bufferIsEstimate,
    required this.decodedFrames,
    required this.noFrameForMs,
    required this.isPlaying,
  });

  final String sessionId;
  final double? bufferAheadSeconds;
  final bool bufferIsEstimate;
  final int decodedFrames;
  final int noFrameForMs;
  final bool isPlaying;
}

/// An eLinux implementation of [VideoPlayerPlatform] that uses the
/// Pigeon-generated [VideoPlayerApi].
class ELinuxVideoPlayer extends VideoPlayerPlatform {
  static final StreamController<ELinuxPlaybackDiagnostics>
      _playbackDiagnosticsController =
      StreamController<ELinuxPlaybackDiagnostics>.broadcast();

  final ELinuxVideoPlayerApi _api = ELinuxVideoPlayerApi();
  static const List<String> _defaultSupportedVideoCodecs = <String>['h264'];
  static ELinuxVideoPlayer? _instance;
  List<String> _supportedVideoCodecs = _defaultSupportedVideoCodecs;
  final Map<int, String> _diagnosticsSessionIds = <int, String>{};

  /// Registers this class as the default instance of [PathProviderPlatform].
  static void registerWith() {
    final player = ELinuxVideoPlayer();
    _instance = player;
    VideoPlayerPlatform.instance = player;
  }

  /// Sets the codecs allowed for the next eLinux video-player creations.
  ///
  /// The capability belongs to the box, so this configuration is shared by
  /// players created by this process. An empty list safely falls back to H.264.
  static void setSupportedVideoCodecs(Iterable<String> codecs) {
    final normalized = <String>{
      for (final codec in codecs) codec.trim().toLowerCase(),
    }..removeWhere((codec) => codec.isEmpty);
    _instance?._supportedVideoCodecs = List.unmodifiable(
      normalized.isEmpty ? _defaultSupportedVideoCodecs : normalized,
    );
  }

  /// Emits native playback-health updates for a `diagnostics_id` carried in
  /// the source URI's `soatv:` fragment.
  static Stream<ELinuxPlaybackDiagnostics> playbackDiagnosticsForSession(
    String sessionId,
  ) =>
      _playbackDiagnosticsController.stream
          .where((event) => event.sessionId == sessionId);

  @override
  Future<void> init() {
    return _api.initialize();
  }

  @override
  Future<void> dispose(int textureId) {
    _diagnosticsSessionIds.remove(textureId);
    return _api.dispose(TextureMessage(textureId: textureId));
  }

  @override
  Future<int?> create(DataSource dataSource) async {
    String? asset;
    String? packageName;
    String? uri;
    String? formatHint;
    Map<String, String> httpHeaders = <String, String>{};
    switch (dataSource.sourceType) {
      case DataSourceType.asset:
        asset = dataSource.asset;
        packageName = dataSource.package;
        break;
      case DataSourceType.network:
        uri = dataSource.uri;
        formatHint = _videoFormatStringMap[dataSource.formatHint];
        httpHeaders = dataSource.httpHeaders;
        break;
      case DataSourceType.file:
        uri = dataSource.uri;
        httpHeaders = dataSource.httpHeaders;
        break;
      case DataSourceType.contentUri:
        uri = dataSource.uri;
        break;
    }
    final CreateMessage message = CreateMessage(
      asset: asset,
      packageName: packageName,
      uri: uri,
      httpHeaders: httpHeaders,
      formatHint: formatHint,
      supportedVideoCodecs: _supportedVideoCodecs,
    );

    final TextureMessage response = await _api.create(message);
    final sessionId = _diagnosticsSessionId(dataSource.uri);
    if (sessionId != null) {
      _diagnosticsSessionIds[response.textureId] = sessionId;
    }
    return response.textureId;
  }

  String? _diagnosticsSessionId(String? source) {
    final fragment = Uri.tryParse(source ?? '')?.fragment ?? '';
    if (!fragment.startsWith('soatv:')) return null;
    for (final pair in fragment.substring('soatv:'.length).split('&')) {
      final separator = pair.indexOf('=');
      if (separator <= 0) continue;
      if (pair.substring(0, separator) == 'diagnostics_id') {
        return pair.substring(separator + 1);
      }
    }
    return null;
  }

  @override
  Future<void> setLooping(int textureId, bool looping) {
    return _api.setLooping(LoopingMessage(
      textureId: textureId,
      isLooping: looping,
    ));
  }

  @override
  Future<void> play(int textureId) {
    return _api.play(TextureMessage(textureId: textureId));
  }

  @override
  Future<void> pause(int textureId) {
    return _api.pause(TextureMessage(textureId: textureId));
  }

  @override
  Future<void> setVolume(int textureId, double volume) {
    return _api.setVolume(VolumeMessage(
      textureId: textureId,
      volume: volume,
    ));
  }

  @override
  Future<void> setPlaybackSpeed(int textureId, double speed) {
    assert(speed > 0);

    return _api.setPlaybackSpeed(PlaybackSpeedMessage(
      textureId: textureId,
      speed: speed,
    ));
  }

  @override
  Future<void> seekTo(int textureId, Duration position) {
    return _api.seekTo(PositionMessage(
      textureId: textureId,
      position: position.inMilliseconds,
    ));
  }

  @override
  Future<Duration> getPosition(int textureId) async {
    final PositionMessage response =
        await _api.position(TextureMessage(textureId: textureId));
    return Duration(milliseconds: response.position);
  }

  @override
  Stream<VideoEvent> videoEventsFor(int textureId) {
    return _eventChannelFor(textureId)
        .receiveBroadcastStream()
        .map((dynamic event) {
      final Map<dynamic, dynamic> map = event as Map<dynamic, dynamic>;
      switch (map['event']) {
        case 'initialized':
          return VideoEvent(
            eventType: VideoEventType.initialized,
            duration: Duration(milliseconds: map['duration'] as int),
            size: Size((map['width'] as num?)?.toDouble() ?? 0.0,
                (map['height'] as num?)?.toDouble() ?? 0.0),
            rotationCorrection: map['rotationCorrection'] as int? ?? 0,
          );
        case 'completed':
          return VideoEvent(
            eventType: VideoEventType.completed,
          );
        case 'bufferingUpdate':
          final List<dynamic> values = map['values'] as List<dynamic>;

          return VideoEvent(
            buffered: values.map<DurationRange>(_toDurationRange).toList(),
            eventType: VideoEventType.bufferingUpdate,
          );
        case 'bufferingStart':
          return VideoEvent(eventType: VideoEventType.bufferingStart);
        case 'bufferingEnd':
          return VideoEvent(eventType: VideoEventType.bufferingEnd);
        case 'playbackDiagnostics':
          final bufferAhead = map['bufferAheadSeconds'];
          _playbackDiagnosticsController.add(
            ELinuxPlaybackDiagnostics(
              sessionId: _diagnosticsSessionIds[textureId] ?? '',
              bufferAheadSeconds:
                  bufferAhead is num ? bufferAhead.toDouble() : null,
              bufferIsEstimate: map['bufferIsEstimate'] as bool? ?? false,
              decodedFrames: (map['decodedFrames'] as num?)?.toInt() ?? 0,
              noFrameForMs: (map['noFrameForMs'] as num?)?.toInt() ?? 0,
              isPlaying: map['isPlaying'] as bool? ?? false,
            ),
          );
          return VideoEvent(eventType: VideoEventType.unknown);
        case 'isPlayingStateUpdate':
          return VideoEvent(
            eventType: VideoEventType.isPlayingStateUpdate,
            isPlaying: map['isPlaying'] as bool,
          );
        default:
          return VideoEvent(eventType: VideoEventType.unknown);
      }
    });
  }

  @override
  Widget buildView(int textureId) {
    return Texture(textureId: textureId);
  }

  @override
  Future<void> setMixWithOthers(bool mixWithOthers) {
    return _api
        .setMixWithOthers(MixWithOthersMessage(mixWithOthers: mixWithOthers));
  }

  EventChannel _eventChannelFor(int textureId) {
    return EventChannel('flutter.io/videoPlayer/videoEvents$textureId');
  }

  static const Map<VideoFormat, String> _videoFormatStringMap =
      <VideoFormat, String>{
    VideoFormat.ss: 'ss',
    VideoFormat.hls: 'hls',
    VideoFormat.dash: 'dash',
    VideoFormat.other: 'other',
  };

  DurationRange _toDurationRange(dynamic value) {
    final List<dynamic> pair = value as List<dynamic>;
    return DurationRange(
      Duration(milliseconds: pair[0] as int),
      Duration(milliseconds: pair[1] as int),
    );
  }
}
