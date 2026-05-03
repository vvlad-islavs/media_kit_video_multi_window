// This file is a part of media_kit
// (https://github.com/media-kit/media-kit).
//
// Copyright © 2021 & onwards, Hitesh Kumar Saini <saini123hitesh@gmail.com>.
// All rights reserved.
// Use of this source code is governed by MIT license that can be found in the
// LICENSE file.

#include "video_output_manager.h"

#include <iostream>
#include <sstream>
#include <thread>

#define VOM_LOG(msg)                                                         \
  do {                                                                       \
    std::ostringstream _oss;                                                 \
    _oss << "[MK][VOM][T:" << std::this_thread::get_id() << "] " << msg;    \
    std::cout << _oss.str() << std::endl;                                    \
  } while (0)

// Returns the single process-wide render thread pool.
//
// All VideoOutputManager instances (one per Flutter window) share this pool.
// Because the pool has exactly one worker thread, every EGL / D3D / mpv
// operation – rendering, creation, resize, disposal – is serialised globally.
// This is the correct multi-window extension of the original single-window
// design: the original code relied on one pool per window to prevent intra-
// window races; sharing the pool across windows prevents inter-window races.
static ThreadPool* GetSharedThreadPool() {
    static ThreadPool pool(1);
    return &pool;
}

VideoOutputManager::VideoOutputManager(
        flutter::PluginRegistrarWindows* registrar)
        : registrar_(registrar), thread_pool_(GetSharedThreadPool()) {}

void VideoOutputManager::Create(
        int64_t handle,
        VideoOutputConfiguration configuration,
        std::function<void(int64_t, int64_t, int64_t)> texture_update_callback) {
    VOM_LOG("Create REQUESTED handle=" << handle);
    std::thread([=]() {
        VOM_LOG("Create THREAD START handle=" << handle << " acquiring mutex...");
        std::lock_guard<std::mutex> lock(mutex_);
        VOM_LOG("Create THREAD mutex acquired handle=" << handle);
        if (video_outputs_.find(handle) == video_outputs_.end()) {
            VOM_LOG("Create constructing VideoOutput handle=" << handle);
            auto instance = std::make_unique<VideoOutput>(
                    handle, configuration, registrar_, thread_pool_);
            instance->SetTextureUpdateCallback(texture_update_callback);
            video_outputs_.insert(std::make_pair(handle, std::move(instance)));
            VOM_LOG("Create DONE handle=" << handle
                                          << " total outputs=" << video_outputs_.size());
        } else {
            VOM_LOG("Create SKIP: handle=" << handle << " already exists");
        }
    }).detach();
}

void VideoOutputManager::SetSize(int64_t handle,
                                 std::optional<int64_t> width,
                                 std::optional<int64_t> height) {
    std::thread([=]() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (video_outputs_.find(handle) != video_outputs_.end()) {
            video_outputs_[handle]->SetSize(width, height);
        }
    }).detach();
}

void VideoOutputManager::Dispose(int64_t handle) {
    VOM_LOG("Dispose REQUESTED handle=" << handle);
    std::thread([=]() {
        VOM_LOG("Dispose THREAD START handle=" << handle << " acquiring mutex...");
        std::lock_guard<std::mutex> lock(mutex_);
        VOM_LOG("Dispose THREAD mutex acquired handle=" << handle);
        if (video_outputs_.find(handle) != video_outputs_.end()) {
            VOM_LOG("Dispose erasing VideoOutput handle=" << handle
                                                          << " total before=" << video_outputs_.size());
            video_outputs_.erase(handle);
            VOM_LOG("Dispose DONE handle=" << handle
                                           << " total after=" << video_outputs_.size());
        } else {
            VOM_LOG("Dispose SKIP: handle=" << handle << " not found");
        }
    }).detach();
}

VideoOutputManager::~VideoOutputManager() {
    std::lock_guard<std::mutex> lock(mutex_);
    // |VideoOutput| destructor will do the relevant cleanup.
    video_outputs_.clear();
    // This destructor is only called when the plugin is being destroyed i.e. the
    // application is being closed. So, doesn't really matter on the other hand.
}
