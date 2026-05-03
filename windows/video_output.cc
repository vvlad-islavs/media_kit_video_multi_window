// This file is a part of media_kit
// (https://github.com/media-kit/media-kit).
//
// Copyright © 2021 & onwards, Hitesh Kumar Saini <saini123hitesh@gmail.com>.
// All rights reserved.
// Use of this source code is governed by MIT license that can be found in the
// LICENSE file.

#include "video_output.h"

#include "mirror_registry.h"

#include <algorithm>
#include <sstream>
#include <thread>

// Prefixed log helper — every line includes the calling thread ID.
#define MK_LOG(msg)                                                        \
  do {                                                                     \
    std::ostringstream _oss;                                               \
    _oss << "[MK][T:" << std::this_thread::get_id() << "] " << msg;       \
    std::cout << _oss.str() << std::endl;                                  \
  } while (0)

// Limit the frame size to 1080p in software rendering.
// This is for performance reasons & to avoid allocating too much memory.
#define SW_RENDERING_MAX_WIDTH 1920
#define SW_RENDERING_MAX_HEIGHT 1080
#define SW_RENDERING_PIXEL_BUFFER_SIZE \
  (SW_RENDERING_MAX_WIDTH) * (SW_RENDERING_MAX_HEIGHT) * (4)

VideoOutput::VideoOutput(int64_t handle,
                         VideoOutputConfiguration configuration,
                         flutter::PluginRegistrarWindows* registrar,
                         ThreadPool* thread_pool_ref)
        : handle_(reinterpret_cast<mpv_handle*>(handle)),
          width_(configuration.width),
          height_(configuration.height),
          configuration_(configuration),
          registrar_(registrar),
          thread_pool_ref_(thread_pool_ref) {
    MK_LOG("VideoOutput::ctor BEGIN handle=" << handle
                                             << " hw=" << configuration.enable_hardware_acceleration);
    auto future = thread_pool_ref_->Post([&]() {
        MK_LOG("VideoOutput::ctor POOL_TASK BEGIN handle=" << handle);
        mpv_set_option_string(handle_, "video-sync", "audio");
        mpv_set_option_string(handle_, "video-timing-offset", "0");
        auto is_hardware_acceleration_enabled = false;
        if (configuration.enable_hardware_acceleration) {
            try {
                MK_LOG("VideoOutput::ctor creating ANGLESurfaceManager");
                surface_manager_ = std::make_unique<ANGLESurfaceManager>(
                        static_cast<int32_t>(width_.value_or(1)),
                        static_cast<int32_t>(height_.value_or(1)));
                MK_LOG("VideoOutput::ctor ANGLESurfaceManager OK, MakeCurrent");
                surface_manager_->MakeCurrent(true);
                MK_LOG("VideoOutput::ctor Resize to initial size");
                Resize(width_.value_or(1), height_.value_or(1));
                MK_LOG("VideoOutput::ctor mpv_render_context_create (H/W)");
                mpv_opengl_init_params gl_init_params{
                        [](auto, auto name) {
                            return reinterpret_cast<void*>(eglGetProcAddress(name));
                        },
                        nullptr,
                };
                mpv_render_param params[] = {
                        {MPV_RENDER_PARAM_API_TYPE, MPV_RENDER_API_TYPE_OPENGL},
                        {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &gl_init_params},
                        {MPV_RENDER_PARAM_INVALID, nullptr},
                };
                if (mpv_render_context_create(&render_context_, handle_, params) == 0) {
                    MK_LOG("VideoOutput::ctor mpv_render_context_create H/W OK, setting callback");
                    mpv_render_context_set_update_callback(
                            render_context_,
                            [](void* context) {
                                auto that = reinterpret_cast<VideoOutput*>(context);
                                that->NotifyRender();
                            },
                            reinterpret_cast<void*>(this));
                    is_hardware_acceleration_enabled = true;
                    MK_LOG("VideoOutput: Using H/W rendering.");
                } else {
                    MK_LOG("VideoOutput::ctor mpv_render_context_create H/W FAILED");
                }
            } catch (const std::exception& e) {
                MK_LOG("VideoOutput::ctor ANGLESurfaceManager exception: " << e.what());
            } catch (...) {
                MK_LOG("VideoOutput::ctor ANGLESurfaceManager unknown exception");
            }
        }
        if (!is_hardware_acceleration_enabled) {
            MK_LOG("VideoOutput: Using S/W rendering.");
            pixel_buffer_ =
                    std::make_unique<uint8_t[]>(SW_RENDERING_PIXEL_BUFFER_SIZE);
            Resize(width_.value_or(1), height_.value_or(1));
            MK_LOG("VideoOutput::ctor mpv_render_context_create (S/W)");
            mpv_render_param params[] = {
                    {MPV_RENDER_PARAM_API_TYPE, MPV_RENDER_API_TYPE_SW},
                    {MPV_RENDER_PARAM_INVALID, nullptr},
            };
            if (mpv_render_context_create(&render_context_, handle_, params) == 0) {
                MK_LOG("VideoOutput::ctor mpv_render_context_create S/W OK");
                mpv_render_context_set_update_callback(
                        render_context_,
                        [](void* context) {
                            auto that = reinterpret_cast<VideoOutput*>(context);
                            that->NotifyRender();
                        },
                        reinterpret_cast<void*>(this));
            } else {
                MK_LOG("VideoOutput::ctor mpv_render_context_create S/W FAILED");
            }
        }
        MK_LOG("VideoOutput::ctor POOL_TASK END handle=" << handle
                                                         << " texture_id=" << texture_id_);
    });
    future.wait();
    MK_LOG("VideoOutput::ctor END handle=" << handle
                                           << " texture_id=" << texture_id_);
}

VideoOutput::~VideoOutput() {
    MK_LOG("VideoOutput::dtor BEGIN handle=" << reinterpret_cast<int64_t>(handle_)
                                             << " texture_id=" << texture_id_
                                             << " destroyed_=" << destroyed_
                                             << " render_ctx=" << reinterpret_cast<int64_t>(render_context_));
    destroyed_ = true;
    auto promise = std::promise<void>();

    // Capture render_context_ before async cleanup so the lambda owns it.
    auto* render_ctx = render_context_;
    render_context_ = nullptr;

    auto pool_cleanup = [&, render_ctx]() {
        // 0. Tombstone the mirror registry entry so secondary-window texture
        //    callbacks return nullptr before the D3D texture is freed.
        MirrorRegistry::DestroySource(reinterpret_cast<int64_t>(handle_));

        // 1. Free mpv render context FIRST.
        //    This stops all mpv update-callbacks (NotifyRender) from firing.
        //    Must happen before VideoOutput is freed — the callback captures `this`.
        //    Calling it here (on the pool thread, same thread as Render) is safe:
        //    no concurrent mpv_render_context_render can run.
        if (render_ctx) {
            MK_LOG("VideoOutput::dtor POOL_CLEANUP mpv_render_context_free BEGIN ctx="
                           << reinterpret_cast<int64_t>(render_ctx));
            mpv_render_context_free(render_ctx);
            MK_LOG("VideoOutput::dtor POOL_CLEANUP mpv_render_context_free DONE");
        }
        // 2. Clear Flutter textures.
        {
            std::lock_guard<std::mutex> lock(textures_mutex_);
            texture_variants_.clear();
            textures_.clear();
            pixel_buffer_textures_.clear();
        }
        // 3. Destroy EGL/D3D resources.
        MK_LOG("VideoOutput::dtor POOL_CLEANUP resetting surface_manager");
        surface_manager_.reset(nullptr);
        MK_LOG("VideoOutput::dtor POOL_CLEANUP done, setting promise");
        promise.set_value();
    };

    if (texture_id_) {
        MK_LOG("VideoOutput::dtor calling UnregisterTexture id=" << texture_id_);
        registrar_->texture_registrar()->UnregisterTexture(
                texture_id_, [&, pool_cleanup = std::move(pool_cleanup),
                        texture_id = texture_id_]() mutable {
                    MK_LOG("VideoOutput::dtor UnregisterTexture callback fired id=" << texture_id
                                                                                    << " — posting pool cleanup task");
                    thread_pool_ref_->Post(std::move(pool_cleanup));
                });
    } else {
        // texture_id_ == 0: no texture to unregister, post cleanup directly.
        MK_LOG("VideoOutput::dtor texture_id_==0, posting cleanup directly");
        thread_pool_ref_->Post(std::move(pool_cleanup));
    }

    MK_LOG("VideoOutput::dtor waiting for promise...");
    promise.get_future().wait();
    MK_LOG("VideoOutput::dtor promise resolved");
    texture_id_ = 0;
    MK_LOG("VideoOutput::dtor END handle=" << reinterpret_cast<int64_t>(handle_));
}

void VideoOutput::NotifyRender() {
    if (destroyed_) {
        // Intentionally not logged — called very frequently from mpv's thread.
        return;
    }
    thread_pool_ref_->Post(std::bind(&VideoOutput::CheckAndResize, this));
    thread_pool_ref_->Post(std::bind(&VideoOutput::Render, this));
}

void VideoOutput::Render() {
    if (!texture_id_) {
        MK_LOG("VideoOutput::Render SKIP: texture_id_==0"
                       << " surface=" << (surface_manager_ != nullptr ? "ok" : "null")
                       << " destroyed=" << destroyed_);
        return;
    }
    // H/W
    if (surface_manager_ != nullptr) {
        surface_manager_->Draw([&]() {
            mpv_opengl_fbo fbo{
                    0,
                    surface_manager_->width(),
                    surface_manager_->height(),
                    0,
            };
            mpv_render_param params[]{
                    {MPV_RENDER_PARAM_OPENGL_FBO, &fbo},
                    {MPV_RENDER_PARAM_INVALID, nullptr},
            };
            auto rc = mpv_render_context_render(render_context_, params);
            if (rc < 0) {
                MK_LOG("VideoOutput::Render mpv_render_context_render error=" << rc);
            }
        });
    }
    // S/W
    if (pixel_buffer_ != nullptr) {
        int32_t size[]{
                static_cast<int32_t>(pixel_buffer_textures_.at(texture_id_)->width),
                static_cast<int32_t>(pixel_buffer_textures_.at(texture_id_)->height),
        };
        auto pitch = 4 * size[0];
        mpv_render_param params[]{
                {MPV_RENDER_PARAM_SW_SIZE, size},
                {MPV_RENDER_PARAM_SW_FORMAT, "rgb0"},
                {MPV_RENDER_PARAM_SW_STRIDE, &pitch},
                {MPV_RENDER_PARAM_SW_POINTER, pixel_buffer_.get()},
                {MPV_RENDER_PARAM_INVALID, nullptr},
        };
        mpv_render_context_render(render_context_, params);
    }
    // Guard: do not call MarkTextureFrameAvailable if the VideoOutput is being
    // torn down. After destroyed_=true the destructor waits for the pool to
    // finish (promise), so texture_id_ might still be non-zero at this point,
    // but the engine / registrar may already be in a shutdown state.
    if (destroyed_) {
        MK_LOG("VideoOutput::Render skip MarkTextureFrameAvailable: destroyed_=true"
                       << " texture_id=" << texture_id_);
        return;
    }
    try {
        registrar_->texture_registrar()->MarkTextureFrameAvailable(texture_id_);
        MirrorRegistry::NotifyMirrors(texture_id_);
    } catch (const std::exception& e) {
        MK_LOG("VideoOutput::Render MarkTextureFrameAvailable exception: " << e.what()
                                                                           << " texture_id=" << texture_id_);
    } catch (...) {
        MK_LOG("VideoOutput::Render MarkTextureFrameAvailable unknown exception"
                       << " texture_id=" << texture_id_);
    }
}

void VideoOutput::SetTextureUpdateCallback(
        std::function<void(int64_t, int64_t, int64_t)> callback) {
    texture_update_callback_ = callback;
    texture_update_callback_(texture_id_, GetVideoWidth(), GetVideoHeight());
}

void VideoOutput::SetSize(std::optional<int64_t> width,
                          std::optional<int64_t> height) {
    thread_pool_ref_->Post([&, width, height]() {
        if (width.has_value()) {
            // H/W
            if (surface_manager_ != nullptr) {
                width_ = width.value();
            }
            // S/W
            if (pixel_buffer_ != nullptr) {
                // Limit width if software rendering is being used.
                width_ = std::clamp(width.value(), static_cast<int64_t>(0),
                                    static_cast<int64_t>(SW_RENDERING_MAX_WIDTH));
            }
        } else {
            width_ = std::nullopt;
        }
        if (height.has_value()) {
            // H/W
            if (surface_manager_ != nullptr) {
                height_ = height.value();
            }
            // S/W
            if (pixel_buffer_ != nullptr) {
                // Limit width if software rendering is being used.
                height_ = std::clamp(height.value(), static_cast<int64_t>(0),
                                     static_cast<int64_t>(SW_RENDERING_MAX_HEIGHT));
            }
        } else {
            height_ = std::nullopt;
        }
    });
}

void VideoOutput::CheckAndResize() {
    if (destroyed_) {
        MK_LOG("VideoOutput::CheckAndResize SKIP: destroyed_=true"
                       << " texture_id=" << texture_id_
                       << " surface=" << (surface_manager_ != nullptr ? "ok" : "null"));
        return;
    }
    auto required_width = GetVideoWidth(), required_height = GetVideoHeight();
    if (required_width < 1 || required_height < 1) {
        return;
    }
    int64_t current_width = -1, current_height = -1;
    if (surface_manager_ != nullptr) {
        current_width = surface_manager_->width();
        current_height = surface_manager_->height();
    }
    if (pixel_buffer_ != nullptr) {
        if (texture_id_ == 0) {
            MK_LOG("VideoOutput::CheckAndResize ERROR: pixel_buffer_ != null but texture_id_==0 — would crash at .at()");
            return;
        }
        current_width = pixel_buffer_textures_.at(texture_id_)->width;
        current_height = pixel_buffer_textures_.at(texture_id_)->height;
    }
    if (current_width <= 0 || current_height <= 0) {
        MK_LOG("VideoOutput::CheckAndResize ERROR: current_width=" << current_width
                                                                   << " current_height=" << current_height
                                                                   << " surface=" << (surface_manager_ != nullptr ? "ok" : "null")
                                                                   << " pixel_buf=" << (pixel_buffer_ != nullptr ? "ok" : "null")
                                                                   << " texture_id=" << texture_id_
                                                                   << " — assert would fire!");
        return;
    }
    if (required_width == current_width && required_height == current_height) {
        return;
    }
    MK_LOG("VideoOutput::CheckAndResize RESIZE " << current_width << "x" << current_height
                                                 << " → " << required_width << "x" << required_height);
    Resize(required_width, required_height);
}

void VideoOutput::Resize(int64_t required_width, int64_t required_height) {
    MK_LOG("VideoOutput::Resize BEGIN " << required_width << "x" << required_height
                                        << " current texture_id=" << texture_id_
                                        << " destroyed=" << destroyed_);
    if (texture_id_) {
        MK_LOG("VideoOutput::Resize UnregisterTexture old id=" << texture_id_);
        // Pause mirrors: signal that the old D3D texture is about to be destroyed.
        // Mirror callbacks will return nullptr until RegisterSource is called again
        // with the new DXGI handle.
        MirrorRegistry::RegisterSource(reinterpret_cast<int64_t>(handle_),
                /*texture_id=*/0, /*dxgi_handle=*/nullptr,
                /*width=*/0, /*height=*/0);
        registrar_->texture_registrar()->UnregisterTexture(
                texture_id_, [&, id = texture_id_]() {
                    if (id) {
                        MK_LOG("VideoOutput::Resize UnregisterTexture callback id=" << id);
                        std::lock_guard<std::mutex> lock(textures_mutex_);
                        if (destroyed_) {
                            return;
                        }
                        if (texture_variants_.find(id) != texture_variants_.end()) {
                            texture_variants_.erase(id);
                        }
                        // H/W
                        if (textures_.find(id) != textures_.end()) {
                            textures_.erase(id);
                        }
                        // S/W
                        if (pixel_buffer_textures_.find(id) !=
                            pixel_buffer_textures_.end()) {
                            pixel_buffer_textures_.erase(id);
                        }
                    }
                });
        texture_id_ = 0;
    }
    // H/W
    if (surface_manager_ != nullptr) {
        // Destroy internal ID3D11Texture2D & EGLSurface & create new with updated
        // dimensions while preserving previous EGLDisplay & EGLContext.
        surface_manager_->SetSize(static_cast<int32_t>(required_width),
                                  static_cast<int32_t>(required_height));
        auto texture = std::make_unique<FlutterDesktopGpuSurfaceDescriptor>();
        texture->struct_size = sizeof(FlutterDesktopGpuSurfaceDescriptor);
        texture->handle = surface_manager_->handle();
        texture->width = texture->visible_width = surface_manager_->width();
        texture->height = texture->visible_height = surface_manager_->height();
        texture->release_context = nullptr;
        texture->release_callback = [](void*) {};
        texture->format = kFlutterDesktopPixelFormatBGRA8888;
        auto texture_variant =
                std::make_unique<flutter::TextureVariant>(flutter::GpuSurfaceTexture(
                        kFlutterDesktopGpuSurfaceTypeDxgiSharedHandle, [&](auto, auto) {
                            std::lock_guard<std::mutex> lock(textures_mutex_);
                            if (texture_id_) {
                                surface_manager_->Read();
                                return textures_.at(texture_id_).get();
                            } else {
                                return (FlutterDesktopGpuSurfaceDescriptor*)nullptr;
                            }
                        }));
        // Register new texture.
        texture_id_ =
                registrar_->texture_registrar()->RegisterTexture(texture_variant.get());
        MK_LOG("VideoOutput::Resize RegisterTexture H/W id=" << texture_id_);
        {
            std::lock_guard<std::mutex> lock(textures_mutex_);
            textures_.emplace(std::make_pair(texture_id_, std::move(texture)));
            texture_variants_.emplace(
                    std::make_pair(texture_id_, std::move(texture_variant)));
        }
        // Register in mirror registry OUTSIDE textures_mutex_ — RegisterSource
        // calls MarkTextureFrameAvailable on existing mirrors, which may internally
        // acquire Flutter's compositor lock.  Holding textures_mutex_ at the same
        // time would create a lock-order inversion with the texture callback
        // (compositor → callback → textures_mutex_).
        MirrorRegistry::RegisterSource(
                reinterpret_cast<int64_t>(handle_), texture_id_,
                surface_manager_->handle(),
                static_cast<int32_t>(required_width),
                static_cast<int32_t>(required_height));
        texture_update_callback_(texture_id_, required_width, required_height);
        MK_LOG("VideoOutput::Resize H/W texture registered id=" << texture_id_);
    }
    // S/W
    if (pixel_buffer_ != nullptr) {
        auto pixel_buffer_texture = std::make_unique<FlutterDesktopPixelBuffer>();
        pixel_buffer_texture->buffer = pixel_buffer_.get();
        pixel_buffer_texture->width = required_width;
        pixel_buffer_texture->height = required_height;
        pixel_buffer_texture->release_context = nullptr;
        pixel_buffer_texture->release_callback = [](void*) {};
        auto texture_variant = std::make_unique<flutter::TextureVariant>(
                flutter::PixelBufferTexture([&](auto, auto) {
                    std::lock_guard<std::mutex> lock(textures_mutex_);
                    if (texture_id_) {
                        return pixel_buffer_textures_.at(texture_id_).get();
                    } else {
                        return (FlutterDesktopPixelBuffer*)nullptr;
                    }
                }));
        texture_id_ =
                registrar_->texture_registrar()->RegisterTexture(texture_variant.get());
        MK_LOG("VideoOutput::Resize RegisterTexture S/W id=" << texture_id_);
        {
            std::lock_guard<std::mutex> lock(textures_mutex_);
            pixel_buffer_textures_.emplace(
                    std::make_pair(texture_id_, std::move(pixel_buffer_texture)));
            texture_variants_.emplace(
                    std::make_pair(texture_id_, std::move(texture_variant)));
        }
        texture_update_callback_(texture_id_, required_width, required_height);
        MK_LOG("VideoOutput::Resize S/W texture registered id=" << texture_id_);
    }
    MK_LOG("VideoOutput::Resize END texture_id=" << texture_id_);
}

int64_t VideoOutput::GetVideoWidth() {
    // Fixed width.
    if (width_) {
        return width_.value();
    }
    // Video resolution dependent width.
    int64_t width = 0;
    int64_t height = 0;

    mpv_node params;
    mpv_get_property(handle_, "video-out-params", MPV_FORMAT_NODE, &params);

    int64_t dw = 0, dh = 0, rotate = 0;
    if (params.format == MPV_FORMAT_NODE_MAP) {
        for (int32_t i = 0; i < params.u.list->num; i++) {
            char* key = params.u.list->keys[i];
            auto value = params.u.list->values[i];
            if (value.format == MPV_FORMAT_INT64) {
                if (strcmp(key, "dw") == 0) {
                    dw = value.u.int64;
                }
                if (strcmp(key, "dh") == 0) {
                    dh = value.u.int64;
                }
                if (strcmp(key, "rotate") == 0) {
                    rotate = value.u.int64;
                }
            }
        }
        mpv_free_node_contents(&params);
    }

    width = rotate == 0 || rotate == 180 ? dw : dh;
    height = rotate == 0 || rotate == 180 ? dh : dw;

    if (pixel_buffer_ != nullptr) {
        // Make sure |width| & |height| fit between |SW_RENDERING_MAX_WIDTH| &
        // |SW_RENDERING_MAX_HEIGHT| while maintaining aspect-ratio.
        if (width >= SW_RENDERING_MAX_WIDTH) {
            return SW_RENDERING_MAX_WIDTH;
        }
        if (height >= SW_RENDERING_MAX_HEIGHT) {
            return width / height * SW_RENDERING_MAX_HEIGHT;
        }
    }

    return width;
}

int64_t VideoOutput::GetVideoHeight() {
    // Fixed height.
    if (height_) {
        return height_.value();
    }
    // Video resolution dependent height.
    int64_t width = 0;
    int64_t height = 0;

    mpv_node params;
    mpv_get_property(handle_, "video-out-params", MPV_FORMAT_NODE, &params);

    int64_t dw = 0, dh = 0, rotate = 0;
    if (params.format == MPV_FORMAT_NODE_MAP) {
        for (int32_t i = 0; i < params.u.list->num; i++) {
            char* key = params.u.list->keys[i];
            auto value = params.u.list->values[i];
            if (value.format == MPV_FORMAT_INT64) {
                if (strcmp(key, "dw") == 0) {
                    dw = value.u.int64;
                }
                if (strcmp(key, "dh") == 0) {
                    dh = value.u.int64;
                }
                if (strcmp(key, "rotate") == 0) {
                    rotate = value.u.int64;
                }
            }
        }
        mpv_free_node_contents(&params);
    }

    width = rotate == 0 || rotate == 180 ? dw : dh;
    height = rotate == 0 || rotate == 180 ? dh : dw;

    if (pixel_buffer_ != NULL) {
        // Make sure |width| & |height| fit between |SW_RENDERING_MAX_WIDTH| &
        // |SW_RENDERING_MAX_HEIGHT| while maintaining aspect-ratio.
        if (height >= SW_RENDERING_MAX_HEIGHT) {
            return SW_RENDERING_MAX_HEIGHT;
        }
        if (width >= SW_RENDERING_MAX_WIDTH) {
            return height / width * SW_RENDERING_MAX_WIDTH;
        }
    }

    return height;
}
