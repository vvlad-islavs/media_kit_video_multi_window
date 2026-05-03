// This file is a part of media_kit
// (https://github.com/media-kit/media-kit).
//
// Copyright © 2021 & onwards, Hitesh Kumar Saini <saini123hitesh@gmail.com>.
// All rights reserved.
// Use of this source code is governed by MIT license that can be found in the
// LICENSE file.

#include "mirror_registry.h"

#include <flutter/texture_registrar.h>
#include <flutter/standard_method_codec.h>

#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <vector>

#define MR_LOG(msg)                                                             \
  do {                                                                          \
    std::ostringstream _oss;                                                    \
    _oss << "[MK][Mirror][T:" << std::this_thread::get_id() << "] " << msg;   \
    std::cout << _oss.str() << std::endl;                                       \
  } while (0)

// ─────────────────────────────────────────────────────────────────────────────
// Internal data structures
// ─────────────────────────────────────────────────────────────────────────────

namespace {

    struct MirrorEntry {
        flutter::TextureRegistrar* registrar = nullptr;
        int64_t texture_id = 0;
        // shared_ptr so they can be captured in UnregisterTexture callbacks to keep
        // the objects alive until Flutter is done compositing the last frame.
        std::shared_ptr<flutter::TextureVariant> variant;
        std::shared_ptr<FlutterDesktopGpuSurfaceDescriptor> descriptor;
    };

    struct SourceEntry {
        int64_t current_texture_id = 0;
        HANDLE dxgi_handle = nullptr;  // nullptr = paused/destroyed; mirror callbacks return nullptr
        int32_t width = 0;
        int32_t height = 0;
        std::vector<MirrorEntry> mirrors;
    };

// g_mutex serialises all registry operations AND mirror texture callbacks
// (which run on Flutter's rasterizer thread). Locks are brief — microseconds.
    std::mutex g_mutex;

// mpv_id → SourceEntry.  shared_ptr gives mirror callbacks a stable address
// even after the entry is removed from this map (via DestroySource).
    std::unordered_map<int64_t /*mpv_id*/, std::shared_ptr<SourceEntry>> g_sources;

// Fast lookups.
    std::unordered_map<int64_t /*primary texture_id*/, int64_t /*mpv_id*/> g_tex_to_mpv;
    std::unordered_map<int64_t /*mirror texture_id*/, int64_t /*mpv_id*/> g_mirror_to_mpv;

}  // namespace

// ─────────────────────────────────────────────────────────────────────────────
// MirrorRegistry implementation
// ─────────────────────────────────────────────────────────────────────────────

void MirrorRegistry::RegisterSource(int64_t mpv_id,
                                    int64_t texture_id,
                                    HANDLE dxgi_handle,
                                    int32_t width,
                                    int32_t height) {
    std::vector<std::pair<flutter::TextureRegistrar*, int64_t>> to_notify;

    {
        std::lock_guard<std::mutex> lock(g_mutex);

        auto& entry_ptr = g_sources[mpv_id];
        if (!entry_ptr) {
            entry_ptr = std::make_shared<SourceEntry>();
        }
        auto& entry = *entry_ptr;

        // Update texture_id → mpv_id mapping (old texture_id may have changed on resize).
        if (entry.current_texture_id && entry.current_texture_id != texture_id) {
            g_tex_to_mpv.erase(entry.current_texture_id);
        }
        entry.current_texture_id = texture_id;
        entry.dxgi_handle = dxgi_handle;
        entry.width = width;
        entry.height = height;

        if (texture_id) {
            g_tex_to_mpv[texture_id] = mpv_id;
        }

        MR_LOG("RegisterSource mpv_id=" << mpv_id
                                        << " texture_id=" << texture_id
                                        << " dxgi=" << dxgi_handle
                                        << " " << width << "x" << height
                                        << " mirrors=" << entry.mirrors.size());

        // Propagate updated handle and dimensions to existing mirror descriptors.
        // Mirror callbacks will read the updated values on the next composite cycle.
        for (auto& m : entry.mirrors) {
            m.descriptor->handle = dxgi_handle;
            m.descriptor->width = m.descriptor->visible_width =
                    static_cast<size_t>(width);
            m.descriptor->height = m.descriptor->visible_height =
                    static_cast<size_t>(height);
            if (dxgi_handle) {
                to_notify.emplace_back(m.registrar, m.texture_id);
            }
        }
    }

    // Notify mirrors outside the lock to avoid potential deadlock with Flutter's
    // compositor lock.
    for (auto& [reg, id] : to_notify) {
        reg->MarkTextureFrameAvailable(id);
    }
}

void MirrorRegistry::DestroySource(int64_t mpv_id) {
    std::vector<MirrorEntry> orphans;

    {
        std::lock_guard<std::mutex> lock(g_mutex);

        auto it = g_sources.find(mpv_id);
        if (it == g_sources.end()) {
            MR_LOG("DestroySource SKIP mpv_id=" << mpv_id << " not found");
            return;
        }
        auto& entry = *it->second;

        MR_LOG("DestroySource mpv_id=" << mpv_id
                                       << " texture_id=" << entry.current_texture_id
                                       << " mirrors=" << entry.mirrors.size());

        // Tombstone: mirror callbacks will now return nullptr safely.
        entry.dxgi_handle = nullptr;

        // Remove lookup mappings.
        if (entry.current_texture_id) {
            g_tex_to_mpv.erase(entry.current_texture_id);
        }
        for (auto& m : entry.mirrors) {
            g_mirror_to_mpv.erase(m.texture_id);
        }

        // Move mirrors out for async unregistration outside the lock.
        orphans = std::move(entry.mirrors);
        g_sources.erase(it);
    }

    // Unregister mirror textures outside the lock.
    // The lambda captures shared_ptrs so variant/descriptor outlive this call and
    // are freed only after Flutter completes the final composite for each texture.
    for (auto& m : orphans) {
        auto variant_keeper = m.variant;
        auto descriptor_keeper = m.descriptor;
        m.registrar->UnregisterTexture(
                m.texture_id,
                [variant_keeper, descriptor_keeper]() {
                    // Objects freed here once Flutter is done.
                });
    }
}

void MirrorRegistry::NotifyMirrors(int64_t texture_id) {
    std::vector<std::pair<flutter::TextureRegistrar*, int64_t>> to_notify;

    {
        std::lock_guard<std::mutex> lock(g_mutex);

        auto tid_it = g_tex_to_mpv.find(texture_id);
        if (tid_it == g_tex_to_mpv.end()) return;

        auto src_it = g_sources.find(tid_it->second);
        if (src_it == g_sources.end()) return;

        for (auto& m : src_it->second->mirrors) {
            to_notify.emplace_back(m.registrar, m.texture_id);
        }
    }

    for (auto& [reg, id] : to_notify) {
        reg->MarkTextureFrameAvailable(id);
    }
}

int64_t MirrorRegistry::CreateMirror(int64_t source_texture_id,
                                     flutter::TextureRegistrar* registrar) {
    // Phase 1: locate source entry under lock.
    std::shared_ptr<SourceEntry> entry_ptr;
    int64_t mpv_id = 0;
    HANDLE initial_handle = nullptr;
    int32_t initial_width = 0, initial_height = 0;

    {
        std::lock_guard<std::mutex> lock(g_mutex);

        auto tid_it = g_tex_to_mpv.find(source_texture_id);
        if (tid_it == g_tex_to_mpv.end()) {
            MR_LOG("CreateMirror FAIL: source_texture_id=" << source_texture_id
                                                           << " not registered");
            return 0;
        }
        mpv_id = tid_it->second;

        auto src_it = g_sources.find(mpv_id);
        if (src_it == g_sources.end() || !src_it->second->dxgi_handle) {
            MR_LOG("CreateMirror FAIL: source not ready mpv_id=" << mpv_id);
            return 0;
        }
        entry_ptr = src_it->second;
        initial_handle = entry_ptr->dxgi_handle;
        initial_width = entry_ptr->width;
        initial_height = entry_ptr->height;
    }

    // Phase 2: build descriptor and variant outside the lock.
    // descriptor is shared_ptr so the texture callback can capture it and keep
    // it alive independently of MirrorEntry lifetime.
    auto descriptor = std::make_shared<FlutterDesktopGpuSurfaceDescriptor>();
    descriptor->struct_size = sizeof(FlutterDesktopGpuSurfaceDescriptor);
    descriptor->handle = initial_handle;
    descriptor->width = descriptor->visible_width =
            static_cast<size_t>(initial_width);
    descriptor->height = descriptor->visible_height =
            static_cast<size_t>(initial_height);
    descriptor->release_context = nullptr;
    descriptor->release_callback = [](void*) {};
    descriptor->format = kFlutterDesktopPixelFormatBGRA8888;

    auto* desc_ptr = descriptor.get();
    // weak_ptr: if DestroySource fires while this mirror still exists (e.g. very
    // late unregister callback), lock() returns nullptr → we return nullptr.
    std::weak_ptr<SourceEntry> entry_weak(entry_ptr);

    auto variant = std::make_shared<flutter::TextureVariant>(
            flutter::GpuSurfaceTexture(
                    kFlutterDesktopGpuSurfaceTypeDxgiSharedHandle,
                    [desc_ptr, entry_weak](size_t, size_t) -> FlutterDesktopGpuSurfaceDescriptor* {
                        std::lock_guard<std::mutex> lock(g_mutex);
                        auto entry = entry_weak.lock();
                        if (!entry || !entry->dxgi_handle) {
                            return nullptr;
                        }
                        // Descriptor is kept in sync with dxgi_handle by RegisterSource.
                        return desc_ptr;
                    }));

    // Phase 3: register texture outside any lock.
    int64_t mirror_id = registrar->RegisterTexture(variant.get());

    // Phase 4: store mirror entry under lock.
    {
        std::lock_guard<std::mutex> lock(g_mutex);

        if (!entry_ptr->dxgi_handle) {
            // Source was destroyed between phases 2 and 4 — abort.
            auto v = variant;
            registrar->UnregisterTexture(mirror_id, [v]() {});
            MR_LOG("CreateMirror ABORT: source gone after RegisterTexture");
            return 0;
        }

        MirrorEntry m;
        m.registrar = registrar;
        m.texture_id = mirror_id;
        m.variant = std::move(variant);
        m.descriptor = std::move(descriptor);
        entry_ptr->mirrors.push_back(std::move(m));
        g_mirror_to_mpv[mirror_id] = mpv_id;

        MR_LOG("CreateMirror OK source_texture_id=" << source_texture_id
                                                    << " mirror_texture_id=" << mirror_id
                                                    << " total_mirrors=" << entry_ptr->mirrors.size());
    }

    return mirror_id;
}

void MirrorRegistry::CleanupRegistrar(flutter::TextureRegistrar* registrar) {
    // Mirrors removed in this call — freed after the lock so their destructors
    // don't run while g_mutex is held.
    std::vector<MirrorEntry> orphans;

    {
        std::lock_guard<std::mutex> lock(g_mutex);

        for (auto& [mpv_id, entry_ptr] : g_sources) {
            auto& mirrors = entry_ptr->mirrors;
            auto it = mirrors.begin();
            while (it != mirrors.end()) {
                if (it->registrar == registrar) {
                    g_mirror_to_mpv.erase(it->texture_id);
                    orphans.push_back(std::move(*it));
                    it = mirrors.erase(it);
                } else {
                    ++it;
                }
            }
        }
    }

    if (orphans.empty()) {
        return;
    }

    // Stale mirrors found — DisposeMirror was not called before the engine shut
    // down.  Log each one so it is traceable.
    std::ostringstream warn;
    warn << "[MK][Mirror][WARN][T:" << std::this_thread::get_id() << "]"
         << " CleanupRegistrar: " << orphans.size()
         << " stale mirror(s) for registrar=" << static_cast<void*>(registrar)
         << " (DisposeMirror was not called). ids:";
    for (auto& m : orphans) {
        warn << " " << m.texture_id;
    }
    std::cout << warn.str() << std::endl;

    // Do NOT call UnregisterTexture — the engine is shutting down and will free
    // its own textures.  We only drop our shared_ptrs so variant/descriptor are
    // released here, not left dangling in the registry.
    // (orphans goes out of scope → shared_ptrs released → objects freed)
}

void MirrorRegistry::DisposeMirror(int64_t source_texture_id,
                                   int64_t mirror_texture_id,
                                   flutter::TextureRegistrar* registrar) {
    MirrorEntry orphan;
    bool found = false;

    {
        std::lock_guard<std::mutex> lock(g_mutex);

        // Use mirror_texture_id for lookup — stable even if source was resized
        // (source_texture_id might have changed since CreateMirror was called).
        auto mit = g_mirror_to_mpv.find(mirror_texture_id);
        if (mit == g_mirror_to_mpv.end()) {
            MR_LOG("DisposeMirror SKIP mirror_texture_id=" << mirror_texture_id
                                                           << " not found");
            return;
        }
        int64_t mpv_id = mit->second;
        g_mirror_to_mpv.erase(mit);

        auto sit = g_sources.find(mpv_id);
        if (sit != g_sources.end()) {
            auto& mirrors = sit->second->mirrors;
            for (auto it = mirrors.begin(); it != mirrors.end(); ++it) {
                if (it->texture_id == mirror_texture_id) {
                    orphan = std::move(*it);
                    mirrors.erase(it);
                    found = true;
                    MR_LOG("DisposeMirror OK mirror_texture_id=" << mirror_texture_id
                                                                 << " remaining=" << mirrors.size());
                    break;
                }
            }
        }
    }

    if (found) {
        auto variant_keeper = orphan.variant;
        auto descriptor_keeper = orphan.descriptor;
        registrar->UnregisterTexture(
                mirror_texture_id,
                [variant_keeper, descriptor_keeper]() {});
    }
}
