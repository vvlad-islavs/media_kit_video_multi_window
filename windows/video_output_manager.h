// This file is a part of media_kit
// (https://github.com/media-kit/media-kit).
//
// Copyright © 2021 & onwards, Hitesh Kumar Saini <saini123hitesh@gmail.com>.
// All rights reserved.
// Use of this source code is governed by MIT license that can be found in the
// LICENSE file.

#ifndef VIDEO_OUTPUT_MANAGER_H_
#define VIDEO_OUTPUT_MANAGER_H_

#include <flutter/plugin_registrar_windows.h>

#include <unordered_map>

#include "thread_pool.h"
#include "video_output.h"

// Creates & disposes |VideoOutput| instances for video embedding.
//
// The methods in this class are thread-safe & run on separate worker thread so
// that they don't block Flutter's UI thread while platform channels are being
// invoked.
class VideoOutputManager {
public:
    VideoOutputManager(flutter::PluginRegistrarWindows* registrar);

    // Creates a new |VideoOutput| instance. It's texture ID may be used to render
    // the video. The changes in it's texture ID & video dimensions will be
    // notified via the |texture_update_callback|.
    void Create(
            int64_t handle,
            VideoOutputConfiguration configuration,
            std::function<void(int64_t, int64_t, int64_t)> texture_update_callback);

    // Sets the required video output size.
    // This forces |VideoOutput| to resize the internal OpenGL surface / D3D
    // texture.
    void SetSize(int64_t handle,
                 std::optional<int64_t> width,
                 std::optional<int64_t> height);

    // Destroys the |VideoOutput| with given handle.
    void Dispose(int64_t handle);

    ~VideoOutputManager();

private:
    std::mutex mutex_ = std::mutex();
    // All the operations involving ANGLE or EGL or libmpv must be performed on
    // same single thread to prevent any race conditions or invalid ANGLE usage.
    // Not doing so results in access violations & crashes.
    //
    // Technically, the correct place to do all the video rendering (& thus
    // resize) etc. is on Flutter's render thread itself (exposed as callback in
    // |flutter::GpuSurfaceTexture| & |flutter::PixelBufferTexture|). However,
    // this slows down the UI too much. So, a good idea seemed to have a separate
    // worker thread which queues all the rendering related jobs & performs them
    // orderly. |ThreadPool| is exactly that.
    //
    // All ANGLE / EGL / libmpv operations (render, create, resize, dispose) are
    // performed through this pool.  The pool runs a single worker thread, which
    // guarantees sequential execution and eliminates EGL / D3D race conditions
    // without any additional locking.
    //
    // IMPORTANT: the pool is a process-wide singleton (see GetSharedThreadPool()
    // in the .cc file).  All VideoOutputManager instances – one per Flutter window
    // – share the same pool.  This is the key invariant that prevents cross-window
    // races: without a shared pool each window's pool thread runs concurrently,
    // causing ANGLE state corruption when one window renders while another
    // initialises its VideoOutput (ANGLESurfaceManager::Create /
    // mpv_render_context_create).
    ThreadPool* thread_pool_ = nullptr;
    flutter::PluginRegistrarWindows* registrar_ = nullptr;
    std::unordered_map<int64_t, std::unique_ptr<VideoOutput>> video_outputs_ = {};
};

#endif  // VIDEO_OUTPUT_MANAGER_H_
