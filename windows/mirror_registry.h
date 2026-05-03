// This file is a part of media_kit
// (https://github.com/media-kit/media-kit).
//
// Copyright © 2021 & onwards, Hitesh Kumar Saini <saini123hitesh@gmail.com>.
// All rights reserved.
// Use of this source code is governed by MIT license that can be found in the
// LICENSE file.

#ifndef MIRROR_REGISTRY_H_
#define MIRROR_REGISTRY_H_

#include <Windows.h>
#include <flutter/plugin_registrar_windows.h>

#include <cstdint>

// Process-wide registry that maps primary H/W VideoOutput textures to their
// mirror textures in secondary Flutter engine windows.
//
// Allows multiple windows to display the same decoded video stream without
// additional network connections or decode pipelines.  Only H/W (ANGLE/DXGI)
// rendering is supported — S/W pixel-buffer textures cannot be shared.
//
// All public methods are thread-safe.
class MirrorRegistry {
public:
    // ── Primary VideoOutput API ───────────────────────────────────────────────

    // Register or update the DXGI handle for a primary H/W texture.
    //
    //   mpv_id     – stable process-wide identifier: mpv_handle* cast to int64_t.
    //   texture_id – current Flutter texture ID in the primary engine.
    //   dxgi_handle – DXGI shared handle of the D3D11 texture; nullptr to pause.
    //   width/height – frame dimensions.
    //
    // Must be called on every VideoOutput::Resize() after the new texture_id is
    // known.  Passing dxgi_handle=nullptr disables mirrors temporarily (e.g.
    // during resize while the old D3D texture is being destroyed).
    static void RegisterSource(int64_t mpv_id,
                               int64_t texture_id,
                               HANDLE dxgi_handle,
                               int32_t width,
                               int32_t height);

    // Fully destroy the source and all its mirrors.
    //
    // Sets dxgi_handle to nullptr so mirror callbacks safely return nullptr, then
    // asynchronously unregisters mirror textures from their secondary engines.
    // Must be called before D3D resources are freed (i.e. before
    // surface_manager_.reset()).
    static void DestroySource(int64_t mpv_id);

    // Notify all mirrors that a new frame is available.
    // Call after MarkTextureFrameAvailable on the primary texture.
    static void NotifyMirrors(int64_t texture_id);

    // ── Secondary window API ──────────────────────────────────────────────────

    // Create a mirror texture for source_texture_id in the given registrar
    // (the secondary Flutter engine's TextureRegistrar).
    //
    // Returns the mirror's local texture_id (valid in the secondary engine's
    // context), or 0 on failure (source not found, source uses S/W rendering,
    // etc.).
    static int64_t CreateMirror(int64_t source_texture_id,
                                flutter::TextureRegistrar* registrar);

    // Dispose a previously created mirror.
    // source_texture_id: the textureId that was used when calling CreateMirror.
    // mirror_texture_id: the value returned by CreateMirror.
    static void DisposeMirror(int64_t source_texture_id,
                              int64_t mirror_texture_id,
                              flutter::TextureRegistrar* registrar);

    // Remove ALL mirrors that belong to the given registrar from the registry.
    //
    // Must be called from MediaKitVideoPlugin::~MediaKitVideoPlugin() to handle
    // the case where a secondary window closes without DisposeMirror being called.
    // Does NOT call UnregisterTexture — the shutting-down engine cleans its own
    // textures.  Logs a warning if any stale mirrors are found.
    static void CleanupRegistrar(flutter::TextureRegistrar* registrar);
};

#endif  // MIRROR_REGISTRY_H_
