#if canImport(Flutter)
  import Flutter
#elseif canImport(FlutterMacOS)
  import FlutterMacOS
#endif

// A FlutterTexture that mirrors a primary VideoOutput texture.
//
// Instead of rendering video itself, it delegates copyPixelBuffer() to a
// closure that reads the current frame from the primary texture.
// This allows multiple Flutter engine windows to display the same decoded
// video stream without additional decode pipelines.
class MirrorTexture: NSObject, FlutterTexture {
  private let pixelBufferProvider: () -> Unmanaged<CVPixelBuffer>?

  init(pixelBufferProvider: @escaping () -> Unmanaged<CVPixelBuffer>?) {
    self.pixelBufferProvider = pixelBufferProvider
  }

  public func copyPixelBuffer() -> Unmanaged<CVPixelBuffer>? {
    return pixelBufferProvider()
  }
}
