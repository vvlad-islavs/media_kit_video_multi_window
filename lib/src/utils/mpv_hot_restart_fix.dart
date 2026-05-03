import 'dart:ffi';
import 'dart:io';

import 'package:flutter/foundation.dart';
// ignore: implementation_imports
import 'package:media_kit/src/player/native/core/native_library.dart';

/// Количество слотов в буфере [NativeReferenceHolder].
/// Должно совпадать с [NativeReferenceHolder.kReferenceBufferSize] в media_kit.
const _kReferenceBufferSize = 512;

typedef _SetWakeupCbNative = Void Function(
  Pointer<Void>,
  Pointer<NativeFunction<Void Function(Pointer<Void>)>>,
  Pointer<Void>,
);
typedef _SetWakeupCbDart = void Function(
  Pointer<Void>,
  Pointer<NativeFunction<Void Function(Pointer<Void>)>>,
  Pointer<Void>,
);

/// Обнуляет wakeup-колбеки у всех "осиротевших" mpv-хендлов
/// из буфера [NativeReferenceHolder].
///
/// ## Проблема
///
/// `NativeReferenceHolder` хранит адреса mpv-хендлов в разделяемом буфере
/// (его адрес персистируется в temp-файле по PID). При hot-restart Dart VM
/// перезапускается, уничтожая все [NativeCallable] — в том числе wakeup-колбек
/// mpv, зарегистрированный через `mpv_set_wakeup_callback` в `InitializerNativeCallable`.
/// Сами mpv-хендлы в нативной памяти остаются живыми; их указатель на
/// wakeup-функцию теперь указывает на удалённый callable.
///
/// Когда следующий Dart-сеанс вызывает `MediaKit.ensureInitialized()`,
/// `NativeReferenceHolder` находит осиротевшие хендлы и шлёт им `"quit"`.
/// mpv обрабатывает quit-событие и пытается вызвать wakeup-колбек —
/// Dart VM детектирует вызов удалённого callable и падает:
/// **"Callback invoked after it has been deleted"** (`runtime_entry.cc:5113`).
///
/// ## Решение
///
/// До того как `NativeReferenceHolder` успеет прочитать буфер и послать `"quit"`,
/// обнуляем wakeup-колбек у каждого хендла через `mpv_set_wakeup_callback(ctx, null, null)`.
/// После этого mpv больше не пытается вызвать никакой колбек при обработке quit.
///
/// ## Когда вызывать
///
/// Строго **до** `MediaKit.ensureInitialized()` — ещё до того, как
/// `NativeReferenceHolder` начнёт асинхронно читать temp-файл.
/// В release-сборке (`!kDebugMode`) функция является no-op,
/// потому что `NativeReferenceHolder` в release не активируется.
///
/// ```dart
/// // В главном окне (main isolate):
/// clearOrphanedMpvWakeupCallbacks();
/// MediaKit.ensureInitialized();
/// ```
void clearOrphanedMpvWakeupCallbacks() {
  if (!kDebugMode) return;
  if (!Platform.isWindows && !Platform.isLinux && !Platform.isMacOS) return;

  try {
    final filePath =
        '${Directory.systemTemp.path}'
        '${Platform.pathSeparator}'
        'com.alexmercerind.media_kit.NativeReferenceHolder.$pid';

    final file = File(filePath);
    if (!file.existsSync()) return;

    final content = file.readAsStringSync().trim();
    if (content.isEmpty) return;

    final bufferAddress = int.tryParse(content);
    if (bufferAddress == null || bufferAddress == 0) return;

    // Адрес буфера сохраняется между hot-restart (тот же PID, тот же процесс).
    final buffer = Pointer<IntPtr>.fromAddress(bufferAddress);

    // NativeLibrary.ensureInitialized() idempotent — просто убеждаемся что
    // NativeLibrary.path доступен (MediaKit.ensureInitialized ещё не вызван).
    NativeLibrary.ensureInitialized();
    final libmpv = DynamicLibrary.open(NativeLibrary.path);
    final setWakeupCb =
        libmpv.lookupFunction<_SetWakeupCbNative, _SetWakeupCbDart>(
      'mpv_set_wakeup_callback',
    );

    var cleared = 0;
    for (var i = 0; i < _kReferenceBufferSize; i++) {
      final handleAddress = (buffer + i).value;
      if (handleAddress != 0) {
        setWakeupCb(
          Pointer.fromAddress(handleAddress),
          Pointer.fromAddress(0), // nullptr — очищаем колбек
          Pointer.fromAddress(0),
        );
        cleared++;
      }
    }

    if (cleared > 0) {
      debugPrint(
        '[media_kit_video] Hot-restart: обнулены wakeup-колбеки '
        'у $cleared осиротевшего(-их) mpv-хендла(-ов).',
      );
    }
  } catch (e, stack) {
    debugPrint(
      '[media_kit_video] clearOrphanedMpvWakeupCallbacks: $e\n$stack',
    );
  }
}
