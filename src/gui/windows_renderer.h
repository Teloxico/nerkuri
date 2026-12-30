#pragma once

#include "imgui_impl_dx11.h"
#include "windows_hud.h"
#include <memory>
#include <GLFW/glfw3.h>
#include <d3d11.h>
#include <wrl/client.h>
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>

// Owned by the UI thread. The HWND, ImGui state and collectors outlive the
// graphics device, so a minimized window need not retain any render surfaces.
class WindowsRenderer {
    template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;
    Ptr<ID3D11Device> device_;
    Ptr<ID3D11DeviceContext> context_;
    Ptr<IDXGISwapChain> chain_;
    Ptr<ID3D11RenderTargetView> target_;
    int width_ = 0, height_ = 0;
    bool backend_ = false;
    bool compact_ = false;
    bool useCompactD3D_ = false;
    std::unique_ptr<WindowsHud> hud_;

    bool open(HWND hwnd, int w, int h, D3D_DRIVER_TYPE type) {
        DXGI_SWAP_CHAIN_DESC desc{};
        desc.BufferDesc.Width = w;
        desc.BufferDesc.Height = h;
        desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.OutputWindow = hwnd;
        desc.Windowed = TRUE;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        const D3D_FEATURE_LEVEL levels[]{D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
        // Only the UI thread touches this device. Avoid extra driver workers
        // and their private pools for an event-driven 2D interface.
        constexpr UINT flags = D3D11_CREATE_DEVICE_SINGLETHREADED |
                               D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS;
        if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, type, nullptr, flags,
                levels, 2, D3D11_SDK_VERSION, &desc, &chain_, &device_, nullptr, &context_))) return false;
        Ptr<IDXGIFactory> factory;
        if (FAILED(chain_->GetParent(IID_PPV_ARGS(&factory))) ||
            FAILED(factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER))) return false;
        backend_ = ImGui_ImplDX11_Init(device_.Get(), context_.Get());
        return backend_ && attach(w, h) && upload();
    }

    bool upload() {
        ImGui_ImplDX11_InvalidateDeviceObjects();
        return ImGui_ImplDX11_CreateDeviceObjects() && ImGui::GetIO().Fonts->TexID;
    }

    bool attach(int w, int h) {
        Ptr<ID3D11Texture2D> buffer;
        if (FAILED(chain_->GetBuffer(0, IID_PPV_ARGS(&buffer))) ||
            FAILED(device_->CreateRenderTargetView(buffer.Get(), nullptr, &target_))) return false;
        width_ = w;
        height_ = h;
        return true;
    }

public:
    WindowsRenderer() = default;
    WindowsRenderer(const WindowsRenderer&) = delete;
    WindowsRenderer& operator=(const WindowsRenderer&) = delete;
    ~WindowsRenderer() { release(); }

    void release() {
        hud_.reset();
        if (backend_) ImGui_ImplDX11_Shutdown();
        backend_ = false;
        target_.Reset();
        chain_.Reset();
        if (context_) {
            // Complete deferred destruction before reusing this HWND.
            context_->ClearState();
            context_->Flush();
        }
        context_.Reset();
        device_.Reset();
    }

    bool prepare(GLFWwindow* window, int w, int h, bool hud) {
        // A small HUD needs no persistent hardware rendering context. Keep
        // large high-DPI surfaces on the GPU to bound software drawing work.
        const bool compact = hud && static_cast<unsigned long long>(w) * h <= 512 * 1024;
        if (compact != compact_) {
            release();
            compact_ = compact;
            useCompactD3D_ = false;
        }
        if (compact && !useCompactD3D_) {
            if (!hud_ || width_ != w || height_ != h) {
                hud_.reset();
                hud_ = std::make_unique<WindowsHud>(w, h);
                width_ = w;
                height_ = h;
            }
            if (hud_->prepare(glfwGetWin32Window(window))) return true;
            hud_.reset();
            useCompactD3D_ = true;
        }
        if (target_ && (w != width_ || h != height_)) {
            context_->OMSetRenderTargets(0, nullptr, nullptr);
            target_.Reset();
            if (FAILED(chain_->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0)) || !attach(w, h))
                release();
        }
        if (target_ && !ImGui::GetIO().Fonts->TexID && !upload()) release();
        if (!target_) {
            HWND hwnd = glfwGetWin32Window(window);
            const auto first = compact ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE;
            const auto fallback = compact ? D3D_DRIVER_TYPE_HARDWARE : D3D_DRIVER_TYPE_WARP;
            if (!open(hwnd, w, h, first)) {
                release();
                if (!open(hwnd, w, h, fallback)) {
                    release();
                    return false;
                }
            }
        }
        ImGui_ImplDX11_NewFrame();
        return true;
    }

    bool present(ImVec4 bg) {
        if (hud_) {
            if (hud_->present(bg)) return true;
            // Unexpected texture, callback or GDI failure. Rebuild the next
            // frame with the general backend, staying there until HUD exit.
            hud_.reset();
            useCompactD3D_ = true;
            return false;
        }
        const float color[]{bg.x, bg.y, bg.z, 1.f};
        context_->OMSetRenderTargets(1, target_.GetAddressOf(), nullptr);
        context_->ClearRenderTargetView(target_.Get(), color);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        if (SUCCEEDED(chain_->Present(1, 0))) return true;
        release();
        return false;
    }
};
