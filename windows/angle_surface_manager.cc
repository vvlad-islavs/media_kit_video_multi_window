// This file is a part of media_kit
// (https://github.com/media-kit/media-kit).
//
// Copyright © 2021 & onwards, Hitesh Kumar Saini <saini123hitesh@gmail.com>.
// All rights reserved.
// Use of this source code is governed by MIT license that can be found in the
// LICENSE file.
#include "angle_surface_manager.h"

#include <iostream>
#include <sstream>
#include <thread>

#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3d11.lib")

#define ASM_LOG(msg)                                                         \
  do {                                                                       \
    std::ostringstream _oss;                                                 \
    _oss << "[MK][ASM][T:" << std::this_thread::get_id() << "] " << msg;    \
    std::cout << _oss.str() << std::endl;                                    \
  } while (0)

#define FAIL(message)                                                          \
  std::cout << "[MK][ASM] Failure: " << message << std::endl;                 \
  return false

#define CHECK_HRESULT(message) \
  if (FAILED(hr)) {            \
    FAIL(message);             \
  }

std::atomic<int32_t> ANGLESurfaceManager::instance_count_ = 0;

ANGLESurfaceManager::ANGLESurfaceManager(int32_t width, int32_t height)
        : width_(width), height_(height) {
    ASM_LOG("ctor BEGIN " << width << "x" << height
                          << " instance_count=" << instance_count_.load());
    mutex_ = ::CreateMutex(NULL, FALSE, NULL);
    instance_count_++;
    ASM_LOG("ctor calling Create(), instance_count=" << instance_count_.load());
    Create();
    ASM_LOG("ctor END instance_count=" << instance_count_.load()
                                       << " handle=" << handle_ << " internal_handle=" << internal_handle_);
}

ANGLESurfaceManager::~ANGLESurfaceManager() {
    ASM_LOG("dtor BEGIN instance_count=" << instance_count_.load()
                                         << " display=" << display_
                                         << " context=" << context_
                                         << " surface=" << surface_);
    CleanUp(true);
    ASM_LOG("dtor CleanUp done, instance_count=" << instance_count_.load());
    ::ReleaseMutex(mutex_);
    ::CloseHandle(mutex_);
    ASM_LOG("dtor END");
}

void ANGLESurfaceManager::SetSize(int32_t width, int32_t height) {
    if (width == width_ && height == height_) {
        return;
    }
    ASM_LOG("SetSize " << width_ << "x" << height_ << " → " << width << "x" << height);
    width_ = width;
    height_ = height;
    Create();
    ASM_LOG("SetSize done handle=" << handle_);
}

void ANGLESurfaceManager::Draw(std::function<void()> callback) {
    ::WaitForSingleObject(mutex_, INFINITE);
    MakeCurrent(true);
    callback();
    SwapBuffers();
    MakeCurrent(false);
    ::ReleaseMutex(mutex_);
}

void ANGLESurfaceManager::Read() {
    ::WaitForSingleObject(mutex_, INFINITE);
    if (d3d_11_device_context_ != nullptr) {
        d3d_11_device_context_->CopyResource(d3d_11_texture_2D_.Get(),
                                             internal_d3d_11_texture_2D_.Get());
        d3d_11_device_context_->Flush();
    }
    ::ReleaseMutex(mutex_);
}

void ANGLESurfaceManager::MakeCurrent(bool value) {
    if (value) {
        eglMakeCurrent(display_, surface_, surface_, context_);
    } else {
        eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
}

void ANGLESurfaceManager::SwapBuffers() {
    glFinish();
}

void ANGLESurfaceManager::Create() {
    ASM_LOG("Create BEGIN " << width_ << "x" << height_);
    CleanUp(false);
    ASM_LOG("Create CleanUp(false) done, CreateD3DTexture...");
    if (!CreateD3DTexture()) {
        ASM_LOG("Create CreateD3DTexture FAILED");
        throw std::runtime_error("Unable to create Windows Direct3D device.");
        return;
    }
    ASM_LOG("Create CreateD3DTexture OK, CreateEGLDisplay...");
    if (!CreateEGLDisplay()) {
        ASM_LOG("Create CreateEGLDisplay FAILED");
        throw std::runtime_error("Unable to create ANGLE EGL display.");
        return;
    }
    ASM_LOG("Create CreateEGLDisplay OK display=" << display_
                                                  << ", CreateAndBindEGLSurface...");
    if (!CreateAndBindEGLSurface()) {
        ASM_LOG("Create CreateAndBindEGLSurface FAILED");
        throw std::runtime_error("Unable to create ANGLE EGL surface.");
        return;
    }
    if (internal_handle_ == nullptr || handle_ == nullptr) {
        ASM_LOG("Create shared HANDLE is null: internal=" << internal_handle_
                                                          << " handle=" << handle_);
        throw std::runtime_error("Unable to retrieve Direct3D shared HANDLE.");
        return;
    }
    ASM_LOG("Create END OK surface=" << surface_
                                     << " context=" << context_
                                     << " handle=" << handle_);
}

void ANGLESurfaceManager::CleanUp(bool release_context) {
    if (release_context) {
        ASM_LOG("CleanUp(true) BEGIN display=" << display_
                                               << " context=" << context_
                                               << " surface=" << surface_
                                               << " instance_count=" << instance_count_.load());
        if (display_ != EGL_NO_DISPLAY && surface_ != EGL_NO_SURFACE) {
            ASM_LOG("CleanUp eglReleaseTexImage");
            eglReleaseTexImage(display_, surface_, EGL_BACK_BUFFER);
        }
        if (display_ != EGL_NO_DISPLAY && context_ != EGL_NO_CONTEXT) {
            ASM_LOG("CleanUp eglDestroyContext");
            eglDestroyContext(display_, context_);
            context_ = EGL_NO_CONTEXT;
        }
        if (surface_ != EGL_NO_SURFACE) {
            ASM_LOG("CleanUp eglDestroySurface");
            eglDestroySurface(display_, surface_);
            surface_ = EGL_NO_SURFACE;
        }
        auto remaining = --instance_count_;
        if (remaining == 0 && display_ != EGL_NO_DISPLAY) {
            ASM_LOG("CleanUp last instance — eglTerminate display=" << display_);
            eglTerminate(display_);
        } else {
            ASM_LOG("CleanUp instance_count after decrement=" << remaining
                                                              << " (no eglTerminate)");
        }
        display_ = EGL_NO_DISPLAY;
        if (d3d_11_device_context_) {
            ASM_LOG("CleanUp releasing D3D context");
            d3d_11_device_context_->Release();
            d3d_11_device_context_ = nullptr;
        }
        if (d3d_11_device_) {
            ASM_LOG("CleanUp releasing D3D device");
            d3d_11_device_->Release();
            d3d_11_device_ = nullptr;
        }
        ASM_LOG("CleanUp(true) END");
    } else {
        eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, context_);
        if (display_ != EGL_NO_DISPLAY && surface_ != EGL_NO_SURFACE) {
            eglDestroySurface(display_, surface_);
        }
        surface_ = EGL_NO_SURFACE;
    }
    if (internal_d3d_11_texture_2D_) {
        internal_d3d_11_texture_2D_->Release();
        internal_d3d_11_texture_2D_ = nullptr;
    }
    if (d3d_11_texture_2D_) {
        d3d_11_texture_2D_->Release();
        d3d_11_texture_2D_ = nullptr;
    }
}

bool ANGLESurfaceManager::CreateD3DTexture() {
    if (d3d_11_device_ == nullptr) {
        // NOTE: Not enabling Feature Level 12. It crashes directly on Windows 7.
        const auto feature_levels = {
                D3D_FEATURE_LEVEL_11_0,
                D3D_FEATURE_LEVEL_10_1,
                D3D_FEATURE_LEVEL_10_0,
                D3D_FEATURE_LEVEL_9_3,
        };

        IDXGIAdapter* adapter = nullptr;
        D3D_DRIVER_TYPE driver_type = D3D_DRIVER_TYPE_UNKNOWN;

        // NOTE: Automatically selecting adapter on Windows 10 RTM or greater.
        if (Utils::IsWindows10RTMOrGreater()) {
            adapter = NULL;
            driver_type = D3D_DRIVER_TYPE_HARDWARE;
        } else {
            IDXGIFactory* dxgi = nullptr;
            ::CreateDXGIFactory(__uuidof(IDXGIFactory), (void**)&dxgi);
            // As far as my experience goes, this is the safest approach. Passing NULL
            // (so-called default) seems to cause issues on Windows 7 or maybe some
            // older graphics drivers. First adapter is the default.
            // D3D_DRIVER_TYPE_UNKNOWN| must be passed with manual adapter selection.
            dxgi->EnumAdapters(0, &adapter);
            dxgi->Release();
        }

        auto hr = ::D3D11CreateDevice(
                adapter, driver_type, 0, 0, feature_levels.begin(),
                static_cast<UINT>(feature_levels.size()), D3D11_SDK_VERSION,
                &d3d_11_device_, 0, &d3d_11_device_context_);
        CHECK_HRESULT("D3D11CreateDevice");
    }

    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi_device = nullptr;
    auto dxgi_device_success = d3d_11_device_->QueryInterface(
            __uuidof(IDXGIDevice), (void**)&dxgi_device);
    if (SUCCEEDED(dxgi_device_success) && dxgi_device != nullptr) {
        dxgi_device->SetGPUThreadPriority(5);  // Must be in interval [-7, 7].
    }

    auto level = d3d_11_device_->GetFeatureLevel();
    std::cout << "media_kit: ANGLESurfaceManager: Direct3D Feature Level: "
              << (((unsigned)level) >> 12) << "_"
              << ((((unsigned)level) >> 8) & 0xf) << std::endl;
    auto d3d11_texture2D_desc = D3D11_TEXTURE2D_DESC{0};
    d3d11_texture2D_desc.Width = width_;
    d3d11_texture2D_desc.Height = height_;
    d3d11_texture2D_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d3d11_texture2D_desc.MipLevels = 1;
    d3d11_texture2D_desc.ArraySize = 1;
    d3d11_texture2D_desc.SampleDesc.Count = 1;
    d3d11_texture2D_desc.SampleDesc.Quality = 0;
    d3d11_texture2D_desc.Usage = D3D11_USAGE_DEFAULT;
    d3d11_texture2D_desc.BindFlags =
            D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    d3d11_texture2D_desc.CPUAccessFlags = 0;
    d3d11_texture2D_desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;

    // The general idea is to create two textures, one that is used to |Draw|
    // using ANGLE & another one that is used for |Read| the rendered content
    // using |handle|.
    // The internal texture is copied to the public texture once a frame is
    // requested using |ID3D11DeviceContext::CopyResource|. This prevents any kind
    // of synchronization issues.

    // Internal.
    auto hr = d3d_11_device_->CreateTexture2D(&d3d11_texture2D_desc, nullptr,
                                              &internal_d3d_11_texture_2D_);
    CHECK_HRESULT("ID3D11Device::CreateTexture2D");
    auto resource = Microsoft::WRL::ComPtr<IDXGIResource>{};
    hr = internal_d3d_11_texture_2D_.As(&resource);
    CHECK_HRESULT("ID3D11Texture2D::As");
    // Retrieve the shared |HANDLE| for interop.
    hr = resource->GetSharedHandle(&internal_handle_);
    CHECK_HRESULT("IDXGIResource::GetSharedHandle");
    internal_d3d_11_texture_2D_->AddRef();

    // External.
    hr = d3d_11_device_->CreateTexture2D(&d3d11_texture2D_desc, nullptr,
                                         &d3d_11_texture_2D_);
    CHECK_HRESULT("ID3D11Device::CreateTexture2D");
    hr = d3d_11_texture_2D_.As(&resource);
    CHECK_HRESULT("ID3D11Texture2D::As");
    // Retrieve the shared |HANDLE| for interop.
    hr = resource->GetSharedHandle(&handle_);
    CHECK_HRESULT("IDXGIResource::GetSharedHandle");
    d3d_11_texture_2D_->AddRef();

    return true;
}

bool ANGLESurfaceManager::CreateEGLDisplay() {
    if (display_ == EGL_NO_DISPLAY) {
        auto eglGetPlatformDisplayEXT =
                reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(
                        eglGetProcAddress("eglGetPlatformDisplayEXT"));
        if (eglGetPlatformDisplayEXT) {
            display_ = eglGetPlatformDisplayEXT(EGL_PLATFORM_ANGLE_ANGLE,
                                                EGL_DEFAULT_DISPLAY,
                                                kD3D11DisplayAttributes);
            if (eglInitialize(display_, 0, 0) == EGL_FALSE) {
                display_ = eglGetPlatformDisplayEXT(EGL_PLATFORM_ANGLE_ANGLE,
                                                    EGL_DEFAULT_DISPLAY,
                                                    kD3D11_9_3DisplayAttributes);
                if (eglInitialize(display_, 0, 0) == EGL_FALSE) {
                    display_ = eglGetPlatformDisplayEXT(EGL_PLATFORM_ANGLE_ANGLE,
                                                        EGL_DEFAULT_DISPLAY,
                                                        kD3D9DisplayAttributes);
                    if (eglInitialize(display_, 0, 0) == EGL_FALSE) {
                        display_ = eglGetPlatformDisplayEXT(EGL_PLATFORM_ANGLE_ANGLE,
                                                            EGL_DEFAULT_DISPLAY,
                                                            kWrapDisplayAttributes);
                        if (eglInitialize(display_, 0, 0) == EGL_FALSE) {
                            FAIL("eglGetPlatformDisplayEXT");
                        }
                    }
                }
            }
        } else {
            FAIL("eglGetProcAddress");
        }
    }
    return true;
}

bool ANGLESurfaceManager::CreateAndBindEGLSurface() {
    // Do not create |context_| again, likely due to |Resize|.
    if (context_ == EGL_NO_CONTEXT) {
        // First time from the constructor itself.
        auto count = 0;
        auto result = eglChooseConfig(display_, kEGLConfigurationAttributes,
                                      &config_, 1, &count);
        if (result == EGL_FALSE || count == 0) {
            FAIL("eglChooseConfig");
        }
        context_ = eglCreateContext(display_, config_, EGL_NO_CONTEXT,
                                    kEGLContextAttributes);
        if (context_ == EGL_NO_CONTEXT) {
            FAIL("eglCreateContext");
        }
    }
    EGLint buffer_attributes[] = {
            EGL_WIDTH,          width_,         EGL_HEIGHT,         height_,
            EGL_TEXTURE_TARGET, EGL_TEXTURE_2D, EGL_TEXTURE_FORMAT, EGL_TEXTURE_RGBA,
            EGL_NONE,
    };
    surface_ = eglCreatePbufferFromClientBuffer(
            display_, EGL_D3D_TEXTURE_2D_SHARE_HANDLE_ANGLE, internal_handle_,
            config_, buffer_attributes);
    if (surface_ == EGL_NO_SURFACE) {
        FAIL("eglCreatePbufferFromClientBuffer");
    }
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    eglBindTexImage(display_, surface_, EGL_BACK_BUFFER);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    return true;
}
