#pragma once

#include "Desktop.h"
#include <stdexcept>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

namespace tv {
class GraphicsCapture {
    using FramePool = winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool;
    FramePool pool_{nullptr};
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession session_{nullptr};
    HANDLE frameEvent_ = nullptr;
    winrt::event_token frameArrivedToken_{};
    bool cursorEnabled_ = false;

    void cleanup() noexcept {
        if (pool_ && frameArrivedToken_) {
            try { pool_.FrameArrived(frameArrivedToken_); } catch (const winrt::hresult_error&) {}
            frameArrivedToken_ = {};
        }
        try { if (session_) session_.Close(); } catch (const winrt::hresult_error&) {}
        session_ = nullptr;
        try { if (pool_) pool_.Close(); } catch (const winrt::hresult_error&) {}
        pool_ = nullptr;
        if (frameEvent_) {
            CloseHandle(frameEvent_);
            frameEvent_ = nullptr;
        }
    }
public:
    GraphicsCapture(const GraphicsCapture&) = delete;
    GraphicsCapture& operator=(const GraphicsCapture&) = delete;

    GraphicsCapture(HMONITOR monitor, ID3D11Device* device, HWND window = nullptr, bool showCursor = false, bool requireBorderless = false) : cursorEnabled_(showCursor) {
        using namespace winrt::Windows::Graphics;
        using namespace winrt::Windows::Graphics::Capture;
        try {
            auto interop = winrt::get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
            GraphicsCaptureItem item{nullptr};
            if (window) winrt::check_hresult(interop->CreateForWindow(window, winrt::guid_of<GraphicsCaptureItem>(), winrt::put_abi(item)));
            else winrt::check_hresult(interop->CreateForMonitor(monitor, winrt::guid_of<GraphicsCaptureItem>(), winrt::put_abi(item)));
            ComPtr<IDXGIDevice> dxgi;
            winrt::check_hresult(device->QueryInterface(IID_PPV_ARGS(&dxgi)));
            winrt::Windows::Foundation::IInspectable inspectable;
            winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), reinterpret_cast<IInspectable**>(winrt::put_abi(inspectable))));
            pool_ = FramePool::CreateFreeThreaded(inspectable.as<winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>(),
                winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, item.Size());
            session_ = pool_.CreateCaptureSession(item);
            const bool hasCursorCtrl = static_cast<bool>(session_.try_as<IGraphicsCaptureSession2>());
            const bool hasBorderCtrl = static_cast<bool>(session_.try_as<IGraphicsCaptureSession3>());
            if (requireBorderless && (!hasCursorCtrl || !hasBorderCtrl)) {
                throw std::runtime_error("WGC borderless cursor control unavailable");
            }
            if (hasCursorCtrl) session_.IsCursorCaptureEnabled(showCursor);
            if (hasBorderCtrl) session_.IsBorderRequired(false);
            frameEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!frameEvent_) throw std::runtime_error("WGC CreateEventW failed");
            frameArrivedToken_ = pool_.FrameArrived([ev = frameEvent_](auto&&, auto&&) {
                SetEvent(ev);
            });
            session_.StartCapture();
        } catch (...) {
            cleanup();
            throw;
        }
    }
    void setCursor(bool enabled) {
        if (cursorEnabled_ == enabled) return;
        cursorEnabled_ = enabled;
        try {
            if (session_ && session_.try_as<winrt::Windows::Graphics::Capture::IGraphicsCaptureSession2>())
                session_.IsCursorCaptureEnabled(enabled);
        } catch (const winrt::hresult_error&) {}
    }
    template<class F> bool read(unsigned timeout, F convert) {
        auto tryRead = [&]() -> bool {
            if (auto frame = pool_.TryGetNextFrame()) {
                // Drain queued frames and convert only the newest one to avoid extra capture-pool latency.
                while (auto newer = pool_.TryGetNextFrame()) frame = std::move(newer);
                auto surface = frame.Surface().as<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                ComPtr<ID3D11Texture2D> texture;
                winrt::check_hresult(surface->GetInterface(IID_PPV_ARGS(&texture)));
                convert(texture.Get(), frame.ContentSize());
                return true;
            }
            return false;
        };
        if (tryRead()) return true;
        if (timeout == 0) return false;
        const ULONGLONG end = GetTickCount64() + timeout;
        while (true) {
            const ULONGLONG now = GetTickCount64();
            if (now >= end) break;
            const DWORD remaining = static_cast<DWORD>(end - now);
            const DWORD wait = WaitForSingleObject(frameEvent_, remaining);
            if (tryRead()) return true;
            if (wait != WAIT_OBJECT_0) break;
        }
        return false;
    }
    ~GraphicsCapture() {
        cleanup();
    }
};
}
