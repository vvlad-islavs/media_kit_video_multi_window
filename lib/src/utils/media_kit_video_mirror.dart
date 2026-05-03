import 'package:flutter/services.dart';

class MediaKitVideoMirror {
  static const _channel = MethodChannel('com.alexmercerind/media_kit_video');

  static final List<int> _existingMirrors = [];

  static Future<int?> createMirror(int? origTextureId) async {
    if (origTextureId == null || origTextureId < 0) return null;
    final mirrorId = await _channel.invokeMethod<int>(
      'VideoOutputManager.CreateMirror',
      {'handle': origTextureId.toString()},
    );
    if (mirrorId != null) {
      _existingMirrors.add(mirrorId);
    }

    return mirrorId;
  }

  static void removeMirror({required int? mirrorId, required int? origTextureId}) {
    if (mirrorId == null ||
        mirrorId < 0 ||
        origTextureId == null ||
        origTextureId < 0 ||
        !_existingMirrors.contains(mirrorId)) {
      return;
    }
    _channel.invokeMethod('VideoOutputManager.DisposeMirror', {
      'handle': origTextureId.toString(),
      'id': mirrorId.toString() ?? '',
    }).catchError((_) {});
    _existingMirrors.remove(mirrorId);
  }
}
