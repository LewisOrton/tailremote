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
    bool cursorEnabled_ = false;
public:
    GraphicsCapture(HMONITOR monitor, ID3D11Device* device, HWND window = nullptr, bool showCursor = false, bool requireBorderless = false) : cursorEnabled_(showCursor) {
        using namespace winrt::Windows::Graphics;
        using namespace winrt::Windows::Graphics::Capture;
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
            session_.Close();
            pool_.Close();
            throw std::runtime_error("WGC borderless cursor control unavailable");
        }
        if (hasCursorCtrl) session_.IsCursorCaptureEnabled(showCursor);
        if (hasBorderCtrl) session_.IsBorderRequired(false);
        session_.StartCapture();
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
        auto end = GetTickCount64() + timeout;
        do {
            if (auto frame = pool_.TryGetNextFrame()) {
                // Drain queued frames and convert only the newest one to avoid extra capture-pool latency.
                while (auto newer = pool_.TryGetNextFrame()) frame = std::move(newer);
                auto surface = frame.Surface().as<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                ComPtr<ID3D11Texture2D> texture;
                winrt::check_hresult(surface->GetInterface(IID_PPV_ARGS(&texture)));
                convert(texture.Get(), frame.ContentSize());
                return true;
            }
            if (GetTickCount64() >= end) break;
            Sleep(1);
        } while (true);
        return false;
    }
    ~GraphicsCapture() {
        try { if (session_) session_.Close(); } catch (const winrt::hresult_error&) {}
        try { if (pool_) pool_.Close(); } catch (const winrt::hresult_error&) {}
    }
};
}
