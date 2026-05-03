#if canImport(Flutter)
  import Flutter
#elseif canImport(FlutterMacOS)
  import FlutterMacOS
#endif

// Process-wide registry that maps primary VideoOutput textures to their
// mirror textures in secondary Flutter engine windows.
//
// Allows multiple windows to display the same decoded video stream without
// additional network connections or decode pipelines. Only pixel-buffer
// (CVPixelBuffer) textures are supported — the mirror delegates copyPixelBuffer()
// directly to the primary texture's closure.
//
// All public methods are thread-safe.
class MirrorRegistry {
  static let shared = MirrorRegistry()
  private init() {}

  private let lock = NSLock()

  private struct MirrorEntry {
    let textureId: Int64
    let registry: FlutterTextureRegistry
  }

  private struct SourceEntry {
    // Weakly captures the primary FlutterTexture; returns nil if destroyed.
    let copyBuffer: () -> Unmanaged<CVPixelBuffer>?
    var mirrors: [MirrorEntry] = []
  }

  // source textureId → SourceEntry
  private var sources: [Int64: SourceEntry] = [:]
  // mirror textureId → source textureId (fast lookup for dispose)
  private var mirrorToSource: [Int64: Int64] = [:]

  // MARK: - Primary VideoOutput API

  // Register a source texture. Must be called by VideoOutput after registering
  // its texture with Flutter (inside registerTextureId on the main thread).
  func registerSource(textureId: Int64, texture: FlutterTexture, registry: FlutterTextureRegistry) {
    weak var weakObj: AnyObject? = texture as AnyObject
    let copyBuffer: () -> Unmanaged<CVPixelBuffer>? = {
      (weakObj as? FlutterTexture)?.copyPixelBuffer()
    }
    lock.lock()
    sources[textureId] = SourceEntry(copyBuffer: copyBuffer)
    lock.unlock()
    NSLog("[MK][Mirror] registerSource textureId=\(textureId)")
  }

  // Unregister a source texture and dispose all its mirrors.
  // Must be called by VideoOutput before unregistering from Flutter.
  func unregisterSource(textureId: Int64) {
    var orphans: [MirrorEntry] = []

    lock.lock()
    if let entry = sources.removeValue(forKey: textureId) {
      orphans = entry.mirrors
      for m in orphans {
        mirrorToSource.removeValue(forKey: m.textureId)
      }
    }
    lock.unlock()

    if !orphans.isEmpty {
      NSLog("[MK][Mirror] unregisterSource textureId=\(textureId) disposing \(orphans.count) mirror(s)")
    }

    for m in orphans {
      let reg = m.registry
      let id = m.textureId
      if Thread.isMainThread {
        reg.unregisterTexture(id)
      } else {
        DispatchQueue.main.async { reg.unregisterTexture(id) }
      }
    }
  }

  // Notify all mirrors that a new frame is available.
  // Must be called by VideoOutput from the main thread after textureFrameAvailable.
  func notifyMirrors(textureId: Int64) {
    var toNotify: [(FlutterTextureRegistry, Int64)] = []

    lock.lock()
    if let entry = sources[textureId] {
      toNotify = entry.mirrors.map { ($0.registry, $0.textureId) }
    }
    lock.unlock()

    for (reg, id) in toNotify {
      reg.textureFrameAvailable(id)
    }
  }

  // MARK: - Secondary window API

  // Create a mirror texture for sourceTextureId in the given secondary registry.
  // Returns the mirror's local textureId, or -1 on failure (source not found, etc.).
  // sourceTextureId: textureId returned to Dart by VideoOutput.Create in the
  //                  primary engine.
  func createMirror(sourceTextureId: Int64, mirrorRegistry: FlutterTextureRegistry) -> Int64 {
    lock.lock()
    guard let entry = sources[sourceTextureId] else {
      lock.unlock()
      NSLog("[MK][Mirror] createMirror FAIL: sourceTextureId=\(sourceTextureId) not registered")
      return -1
    }
    let copyBuffer = entry.copyBuffer
    lock.unlock()

    let mirrorTexture = MirrorTexture(pixelBufferProvider: copyBuffer)

    // Textures must be registered on the platform (main) thread.
    var mirrorId: Int64 = -1
    if Thread.isMainThread {
      mirrorId = mirrorRegistry.register(mirrorTexture)
    } else {
      DispatchQueue.main.sync {
        mirrorId = mirrorRegistry.register(mirrorTexture)
      }
    }

    // Store mirror entry under lock.
    lock.lock()
    if sources[sourceTextureId] != nil {
      sources[sourceTextureId]!.mirrors.append(
        MirrorEntry(textureId: mirrorId, registry: mirrorRegistry)
      )
      mirrorToSource[mirrorId] = sourceTextureId
      let total = sources[sourceTextureId]!.mirrors.count
      lock.unlock()
      NSLog("[MK][Mirror] createMirror OK source=\(sourceTextureId) mirror=\(mirrorId) total=\(total)")
    } else {
      // Source was unregistered between lock releases — abort.
      lock.unlock()
      let reg = mirrorRegistry
      let id = mirrorId
      DispatchQueue.main.async { reg.unregisterTexture(id) }
      NSLog("[MK][Mirror] createMirror ABORT: source=\(sourceTextureId) gone after registration")
      return -1
    }

    return mirrorId
  }

  // Dispose a previously created mirror.
  // sourceTextureId: the textureId passed to CreateMirror.
  // mirrorTextureId: the value returned by CreateMirror.
  func disposeMirror(
    sourceTextureId: Int64,
    mirrorTextureId: Int64,
    mirrorRegistry: FlutterTextureRegistry
  ) {
    var found = false

    lock.lock()
    mirrorToSource.removeValue(forKey: mirrorTextureId)
    if sources[sourceTextureId] != nil {
      let before = sources[sourceTextureId]!.mirrors.count
      sources[sourceTextureId]!.mirrors.removeAll { $0.textureId == mirrorTextureId }
      found = sources[sourceTextureId]!.mirrors.count < before
    }
    lock.unlock()

    if found {
      let reg = mirrorRegistry
      let id = mirrorTextureId
      if Thread.isMainThread {
        reg.unregisterTexture(id)
      } else {
        DispatchQueue.main.async { reg.unregisterTexture(id) }
      }
      NSLog("[MK][Mirror] disposeMirror OK mirror=\(mirrorTextureId)")
    } else {
      NSLog("[MK][Mirror] disposeMirror SKIP: mirror=\(mirrorTextureId) not found")
    }
  }

  // Remove all mirrors registered via the given secondary registry from internal maps.
  // Must be called from MediaKitVideoPlugin deinit to handle the case where a
  // secondary window closes without DisposeMirror being called from Dart.
  // Does NOT call unregisterTexture — the shutting-down engine cleans its own textures.
  func cleanupRegistry(_ registry: FlutterTextureRegistry) {
    let registryId = ObjectIdentifier(registry as AnyObject)
    var staleCount = 0

    lock.lock()
    for key in sources.keys {
      let before = sources[key]!.mirrors.count
      sources[key]!.mirrors.removeAll { m in
        if ObjectIdentifier(m.registry as AnyObject) == registryId {
          mirrorToSource.removeValue(forKey: m.textureId)
          return true
        }
        return false
      }
      staleCount += before - sources[key]!.mirrors.count
    }
    lock.unlock()

    if staleCount > 0 {
      NSLog("[MK][Mirror][WARN] cleanupRegistry: \(staleCount) stale mirror(s) found (DisposeMirror was not called)")
    }
  }
}
