#include "Desktop.h"
#include "DesktopSync.h"
#include <d3d10.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <shellscalingapi.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include "GraphicsCapture.h"
#include "WgcTrayBridge.h"

namespace tv {
Desktop::~Desktop() = default;
std::string formatHr(HRESULT result, const char* operation) {
    char message[200];
    std::snprintf(message, sizeof(message), "%s (HRESULT 0x%08lx)", operation, static_cast<unsigned long>(result));
    return message;
}

namespace {
struct DisplayOwner {
    std::wstring deviceName;
    LUID adapterLuid{};
};

bool sameLuid(LUID a, LUID b) {
    return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
}

std::vector<DisplayOwner> queryDisplayOwners() {
    UINT32 pathCount = 0, modeCount = 0;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    LONG status = ERROR_GEN_FAILURE;
    for (int attempt = 0; attempt < 3; ++attempt) {
        status = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount);
        if (status != ERROR_SUCCESS || pathCount == 0) return {};
        paths.resize(pathCount);
        modes.resize(modeCount);
        status = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(),
                                    &modeCount, modes.data(), nullptr);
        if (status == ERROR_SUCCESS) break;
        if (status != ERROR_INSUFFICIENT_BUFFER) return {};
    }
    if (status != ERROR_SUCCESS) return {};

    std::vector<DisplayOwner> owners;
    owners.reserve(pathCount);
    for (UINT32 i = 0; i < pathCount; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME sourceName{};
        sourceName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        sourceName.header.size = sizeof(sourceName);
        sourceName.header.adapterId = paths[i].sourceInfo.adapterId;
        sourceName.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&sourceName.header) != ERROR_SUCCESS || !sourceName.viewGdiDeviceName[0])
            continue;
        bool seen = false;
        for (const auto& existing : owners) {
            if (_wcsicmp(existing.deviceName.c_str(), sourceName.viewGdiDeviceName) == 0) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            owners.push_back({sourceName.viewGdiDeviceName, paths[i].sourceInfo.adapterId});
        }
    }
    return owners;
}

bool findHardwareAdapterByLuid(IDXGIFactory1* factory, LUID luid, ComPtr<IDXGIAdapter1>& out,
                               DXGI_ADAPTER_DESC1& descOut) {
    ComPtr<IDXGIFactory4> factory4;
    if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(&factory4)))) {
        ComPtr<IDXGIAdapter1> candidate;
        if (SUCCEEDED(factory4->EnumAdapterByLuid(luid, IID_PPV_ARGS(&candidate))) && candidate) {
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(candidate->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
                out = std::move(candidate);
                descOut = desc;
                return true;
            }
        }
        return false;
    }
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> candidate;
        if (factory->EnumAdapters1(i, &candidate) != S_OK) break;
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(candidate->GetDesc1(&desc)) &&
            sameLuid(desc.AdapterLuid, luid) &&
            (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
            out = std::move(candidate);
            descOut = desc;
            return true;
        }
    }
    return false;
}

bool findOutputOnAdapter(IDXGIAdapter1* adapter, const wchar_t* deviceName, ComPtr<IDXGIOutput1>& out) {
    for (UINT o = 0;; ++o) {
        ComPtr<IDXGIOutput> output;
        if (adapter->EnumOutputs(o, &output) != S_OK) break;
        DXGI_OUTPUT_DESC desc{};
        if (SUCCEEDED(output->GetDesc(&desc)) && desc.AttachedToDesktop &&
            _wcsicmp(desc.DeviceName, deviceName) == 0) {
            return SUCCEEDED(output.As(&out)) && out;
        }
    }
    return false;
}
} // namespace

std::vector<Display> displays(std::string* err) {
    ComPtr<IDXGIFactory1> factory;
    if (!setHrError(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1", err)) return {};
    ComPtr<IDXGIFactory6> factory6;
    factory.As(&factory6);
    const auto owners = queryDisplayOwners();
    std::vector<Display> result;
    for (UINT a = 0;; ++a) {
        ComPtr<IDXGIAdapter1> adapter;
        HRESULT hr = factory6
            ? factory6->EnumAdapterByGpuPreference(a, DXGI_GPU_PREFERENCE_MINIMUM_POWER, IID_PPV_ARGS(&adapter))
            : factory->EnumAdapters1(a, &adapter);
        if (hr == DXGI_ERROR_NOT_FOUND) break;
        if (!setHrError(hr, "EnumAdapters1", err)) return {};
        DXGI_ADAPTER_DESC1 gpu{};
        if (!setHrError(adapter->GetDesc1(&gpu), "Adapter description", err)) return {};
        for (UINT o = 0;; ++o) {
            ComPtr<IDXGIOutput> output;
            hr = adapter->EnumOutputs(o, &output);
            if (hr == DXGI_ERROR_NOT_FOUND) break;
            if (!setHrError(hr, "EnumOutputs", err)) return {};
            DXGI_OUTPUT_DESC desc{};
            if (!setHrError(output->GetDesc(&desc), "Output description", err)) return {};
            if (!desc.AttachedToDesktop) continue;
            bool duplicate = false;
            for (auto& existing : result) {
                if (_wcsicmp(existing.name.c_str(), desc.DeviceName) == 0) {
                    if (!existing.output && existing.adapter) {
                        DXGI_ADAPTER_DESC1 existingGpu{};
                        if (SUCCEEDED(existing.adapter->GetDesc1(&existingGpu)) &&
                            sameLuid(existingGpu.AdapterLuid, gpu.AdapterLuid)) {
                            output.As(&existing.output);
                        }
                    }
                    duplicate = true;
                    break;
                }
            }
            if (duplicate) continue;

            // On MSHybrid / Optimus laptops, DXGI may expose an iGPU-owned output under the
            // dGPU adapter. Resolve the physical owning adapter via QueryDisplayConfig's
            // sourceInfo.adapterId so capture and status bind to the GPU driving the panel.
            ComPtr<IDXGIAdapter1> ownerAdapter = adapter;
            DXGI_ADAPTER_DESC1 ownerGpu = gpu;
            ComPtr<IDXGIOutput1> ownerOutput;
            if (!setHrError(output.As(&ownerOutput), "DXGI output", err)) return {};
            for (const auto& owner : owners) {
                if (_wcsicmp(owner.deviceName.c_str(), desc.DeviceName) != 0) continue;
                if (!sameLuid(owner.adapterLuid, gpu.AdapterLuid)) {
                    ComPtr<IDXGIAdapter1> resolvedAdapter;
                    DXGI_ADAPTER_DESC1 resolvedGpu{};
                    if (findHardwareAdapterByLuid(factory.Get(), owner.adapterLuid, resolvedAdapter, resolvedGpu)) {
                        ownerAdapter = std::move(resolvedAdapter);
                        ownerGpu = resolvedGpu;
                        ownerOutput.Reset();
                        findOutputOnAdapter(ownerAdapter.Get(), desc.DeviceName, ownerOutput);
                    }
                }
                break;
            }

            MONITORINFO mi{sizeof(mi)};
            GetMonitorInfoW(desc.Monitor, &mi);
            Display item{};
            item.adapter = std::move(ownerAdapter);
            item.output = std::move(ownerOutput);
            item.monitor = desc.Monitor;
            item.rotation = desc.Rotation;
            UINT dpiX = 96, dpiY = 96;
            if (SUCCEEDED(GetDpiForMonitor(desc.Monitor, MDT_EFFECTIVE_DPI, &dpiX, &dpiY)) && dpiX)
                item.dpi = dpiX;
            item.name = desc.DeviceName;
            DEVMODEW mode{};
            mode.dmSize = sizeof(mode);
            if (EnumDisplaySettingsW(desc.DeviceName, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1)
                item.refreshRate = static_cast<int>(mode.dmDisplayFrequency);
            item.id.reserve(item.name.size());
            for (wchar_t ch : item.name) item.id.push_back(static_cast<char>(ch));
            item.id = item.id.substr(item.id.find_last_of('\\') + 1);
            item.bounds = desc.DesktopCoordinates;
            item.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
            item.vendor = ownerGpu.VendorId;
            if (ownerGpu.Description[0]) {
                int len = static_cast<int>(wcsnlen(ownerGpu.Description, 128));
                int bytes = WideCharToMultiByte(CP_UTF8, 0, ownerGpu.Description, len, nullptr, 0, nullptr, nullptr);
                if (bytes > 0) {
                    item.gpu.resize(bytes);
                    WideCharToMultiByte(CP_UTF8, 0, ownerGpu.Description, len, item.gpu.data(), bytes, nullptr, nullptr);
                }
            }
            ComPtr<IDXGIOutput6> output6;
            if (SUCCEEDED(output.As(&output6))) {
                DXGI_OUTPUT_DESC1 desc1{};
                if (SUCCEEDED(output6->GetDesc1(&desc1))) {
                    item.hdr = (desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
                }
            }
            result.push_back(std::move(item));
        }
    }
    return result;
}

namespace {
bool switchToInputDesktop() {
    return syncThreadInputDesktop();
}

bool isSecureDesktopActive() {
    HDESK input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!input) return false;
    wchar_t name[128]{};
    DWORD needed = 0;
    bool got = GetUserObjectInformationW(input, UOI_NAME, name, sizeof(name), &needed) != FALSE;
    CloseDesktop(input);
    return got && _wcsicmp(name, L"Default") != 0;
}

const char* querySystemCursorShape() {
    struct Entry { HCURSOR handle; const char* css; };
    static const Entry kCursors[] = {
        {LoadCursorW(nullptr, IDC_IBEAM),       "text"},
        {LoadCursorW(nullptr, IDC_HAND),        "pointer"},
        {LoadCursorW(nullptr, IDC_SIZEWE),      "ew-resize"},
        {LoadCursorW(nullptr, IDC_SIZENS),      "ns-resize"},
        {LoadCursorW(nullptr, IDC_SIZENWSE),    "nwse-resize"},
        {LoadCursorW(nullptr, IDC_SIZENESW),    "nesw-resize"},
        {LoadCursorW(nullptr, IDC_SIZEALL),     "move"},
        {LoadCursorW(nullptr, IDC_WAIT),        "wait"},
        {LoadCursorW(nullptr, IDC_APPSTARTING), "progress"},
        {LoadCursorW(nullptr, IDC_CROSS),       "crosshair"},
        {LoadCursorW(nullptr, IDC_NO),          "not-allowed"},
        {LoadCursorW(nullptr, IDC_ARROW),       "default"},
    };
    CURSORINFO ci{sizeof(ci)};
    if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor)
        return "default";
    for (const auto& e : kCursors) {
        if (ci.hCursor == e.handle) return e.css;
    }
    return "default";
}
const char kRgbToNv12Hlsl[] = R"(
Texture2D srcTex : register(t0);
SamplerState srcSampler : register(s0);

struct VSOut {
    float4 pos : SV_Position;
};

VSOut vsMain(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

float psY(VSOut i) : SV_Target {
    float3 rgb = srcTex.Load(int3(int2(i.pos.xy), 0)).rgb;
    return saturate((16.0 + 219.0 * dot(rgb, float3(0.2126, 0.7152, 0.0722))) / 255.0);
}

float2 psUV(VSOut i) : SV_Target {
    uint texW, texH;
    srcTex.GetDimensions(texW, texH);
    // BT.709 4:2:0 left-sited [1,2,1]/4 horizontal + [1,1]/2 vertical chroma prefilter.
    // Two bilinear taps at (2x, 2y+1) and (2x+1, 2y+1) average cols (2x-1, 2x, 2x+1) with
    // weights (0.25, 0.5, 0.25) across rows (2y, 2y+1), attenuating 1px ClearType color fringes.
    float2 inv = 1.0 / float2(texW, texH);
    float2 base = float2(2.0, 2.0) * floor(i.pos.xy);
    float3 rgbL = srcTex.SampleLevel(srcSampler, (base + float2(0.0, 1.0)) * inv, 0).rgb;
    float3 rgbR = srcTex.SampleLevel(srcSampler, (base + float2(1.0, 1.0)) * inv, 0).rgb;
    float3 rgb = 0.5 * (rgbL + rgbR);
    float cb = (128.0 + 224.0 * dot(rgb, float3(-0.114572, -0.385428, 0.5))) / 255.0;
    float cr = (128.0 + 224.0 * dot(rgb, float3(0.5, -0.454153, -0.045847))) / 255.0;
    return saturate(float2(cb, cr));
}
)";

DXGI_FORMAT resolveSrvFormat(DXGI_FORMAT format) {
    if (format == DXGI_FORMAT_B8G8R8A8_TYPELESS) return DXGI_FORMAT_B8G8R8A8_UNORM;
    if (format == DXGI_FORMAT_R8G8B8A8_TYPELESS) return DXGI_FORMAT_R8G8B8A8_UNORM;
    return format;
}

bool compileHlsl(const char* entry, const char* target, ComPtr<ID3DBlob>& blob) {
    ComPtr<ID3DBlob> errors;
    HRESULT hr = D3DCompile(kRgbToNv12Hlsl, sizeof(kRgbToNv12Hlsl) - 1, nullptr, nullptr, nullptr,
        entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &errors);
    return SUCCEEDED(hr) && blob;
}
} // namespace

std::unique_ptr<Desktop> Desktop::create(const Display& display, std::string* err) {
    std::unique_ptr<Desktop> d(new Desktop());
    if (!d->init(display, err)) return nullptr;
    return d;
}

bool Desktop::init(const Display& display, std::string* err) {
    bounds_ = display.bounds;
    displayName_ = display.name;
    outputDevice_ = display.output;
    if (!setHrError(D3D11CreateDevice(display.adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
            nullptr, 0, D3D11_SDK_VERSION, &device_, nullptr, &context_), "Create capture device", err))
        return false;
    ComPtr<ID3D10Multithread> protection;
    if (!setHrError(context_.As(&protection), "D3D multithread protection", err)) return false;
    protection->SetMultithreadProtected(TRUE);
    DXGI_MODE_ROTATION rotation = display.rotation;
    monitor_ = display.monitor;
    if (display.output) {
        DXGI_OUTPUT_DESC desc{};
        if (!setHrError(display.output->GetDesc(&desc), "Get display geometry", err)) return false;
        monitor_ = desc.Monitor;
        rotation = desc.Rotation;
    } else if (!monitor_) {
        POINT center{(display.bounds.left + display.bounds.right) / 2,
                     (display.bounds.top + display.bounds.bottom) / 2};
        monitor_ = MonitorFromPoint(center, MONITOR_DEFAULTTONEAREST);
    }
    DXGI_ADAPTER_DESC1 adapter{};
    if (!setHrError(display.adapter->GetDesc1(&adapter), "Get capture adapter LUID", err)) return false;
    adapterLuid_ = adapter.AdapterLuid;
    monitorCapture_ = !display.window;
    if (monitorCapture_) switchToInputDesktop();
    if (display.window) {
        graphics_ = GraphicsCapture::create(monitor_, device_.Get(), display.window, false, false, err);
        if (!graphics_) return false;
    } else if (isSecureDesktopActive()) {
        if (outputDevice_) outputDevice_->DuplicateOutput(device_.Get(), &duplication_);
    } else if (!openDefaultCapture(false)) {
        if (rotation != DXGI_MODE_ROTATION_IDENTITY || !outputDevice_ ||
            FAILED(outputDevice_->DuplicateOutput(device_.Get(), &duplication_))) {
            graphics_ = GraphicsCapture::create(monitor_, device_.Get(), nullptr, false, false, err);
            if (!graphics_) return false;
            firstWgcFrameBy_ = GetTickCount64() + 2000;
        }
    }
    const UINT w = display.bounds.right - display.bounds.left, h = display.bounds.bottom - display.bounds.top;
    width_ = std::max(2, int(w) & ~1);
    height_ = std::max(2, int(h) & ~1);
    D3D11_TEXTURE2D_DESC target{};
    target.Width = width_;
    target.Height = height_;
    target.MipLevels = target.ArraySize = target.SampleDesc.Count = 1;
    target.Format = DXGI_FORMAT_NV12;
    target.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device_->CreateTexture2D(&target, nullptr, &surface_))) {
        target.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (!setHrError(device_->CreateTexture2D(&target, nullptr, &surface_), "Create NV12 surface", err))
            return false;
    }
    if (!initNv12Shader()) {
        if (!initVideoProcessorFallback(w, h, err)) return false;
    }
    return true;
}

const char* Desktop::captureMode() const {
    if (wgcBridge_) return "wgc_bridge";
    if (graphics_) return "wgc";
    if (duplication_) return "dxgi";
    return "none";
}

bool Desktop::initNv12Shader() {
    D3D11_RENDER_TARGET_VIEW_DESC yDesc{};
    yDesc.Format = DXGI_FORMAT_R8_UNORM;
    yDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    if (FAILED(device_->CreateRenderTargetView(surface_.Get(), &yDesc, &yRtv_))) return false;

    D3D11_RENDER_TARGET_VIEW_DESC uvDesc{};
    uvDesc.Format = DXGI_FORMAT_R8G8_UNORM;
    uvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    if (FAILED(device_->CreateRenderTargetView(surface_.Get(), &uvDesc, &uvRtv_))) {
        yRtv_.Reset();
        return false;
    }

    ComPtr<ID3DBlob> vsBlob, yBlob, uvBlob;
    if (!compileHlsl("vsMain", "vs_4_0", vsBlob) ||
        !compileHlsl("psY", "ps_4_0", yBlob) ||
        !compileHlsl("psUV", "ps_4_0", uvBlob) ||
        FAILED(device_->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &fullscreenVs_)) ||
        FAILED(device_->CreatePixelShader(yBlob->GetBufferPointer(), yBlob->GetBufferSize(), nullptr, &yPs_)) ||
        FAILED(device_->CreatePixelShader(uvBlob->GetBufferPointer(), uvBlob->GetBufferSize(), nullptr, &uvPs_))) {
        yRtv_.Reset();
        uvRtv_.Reset();
        fullscreenVs_.Reset();
        yPs_.Reset();
        uvPs_.Reset();
        return false;
    }

    D3D11_SAMPLER_DESC samp{};
    samp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.ComparisonFunc = D3D11_COMPARISON_NEVER;
    samp.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device_->CreateSamplerState(&samp, &linearSampler_))) {
        yRtv_.Reset();
        uvRtv_.Reset();
        return false;
    }

    D3D11_RASTERIZER_DESC rast{};
    rast.FillMode = D3D11_FILL_SOLID;
    rast.CullMode = D3D11_CULL_NONE;
    rast.DepthClipEnable = FALSE;
    if (FAILED(device_->CreateRasterizerState(&rast, &rasterizer_))) {
        yRtv_.Reset();
        uvRtv_.Reset();
        return false;
    }
    colorConvertMode_ = "hlsl_bt709";
    return true;
}

bool Desktop::initVideoProcessorFallback(UINT srcWidth, UINT srcHeight, std::string* err) {
    if (!setHrError(device_.As(&video_), "D3D video device", err)) return false;
    if (!setHrError(context_.As(&processorContext_), "D3D video context", err)) return false;
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
    content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    content.InputWidth = srcWidth;
    content.InputHeight = srcHeight;
    content.OutputWidth = width_;
    content.OutputHeight = height_;
    content.InputFrameRate = content.OutputFrameRate = {60, 1};
    content.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    if (!setHrError(video_->CreateVideoProcessorEnumerator(&content, &formats_), "Video conversion formats", err)) return false;
    if (!setHrError(video_->CreateVideoProcessor(formats_.Get(), 0, &processor_), "Video processor", err)) return false;
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC view{};
    view.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    if (!setHrError(video_->CreateVideoProcessorOutputView(surface_.Get(), formats_.Get(), &view, &output_), "NV12 output view", err))
        return false;
    processorContext_->VideoProcessorSetStreamAutoProcessingMode(processor_.Get(), 0, FALSE);
    ComPtr<ID3D11VideoContext1> vc1;
    ComPtr<ID3D11VideoProcessorEnumerator1> enum1;
    BOOL supported = FALSE;
    if (SUCCEEDED(processorContext_.As(&vc1)) && SUCCEEDED(formats_.As(&enum1)) &&
        SUCCEEDED(enum1->CheckVideoProcessorFormatConversion(
            DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709,
            DXGI_FORMAT_NV12, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709, &supported)) &&
        supported) {
        vc1->VideoProcessorSetStreamColorSpace1(processor_.Get(), 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        vc1->VideoProcessorSetOutputColorSpace1(processor_.Get(), DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
        colorConvertMode_ = "video_processor_cs1";
    } else {
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE rgb{};
        rgb.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
        processorContext_->VideoProcessorSetStreamColorSpace(processor_.Get(), 0, &rgb);
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE color{};
        color.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        color.YCbCr_Matrix = 1; // BT.709
        processorContext_->VideoProcessorSetOutputColorSpace(processor_.Get(), &color);
        colorConvertMode_ = "video_processor_legacy";
    }
    return true;
}

bool Desktop::openDefaultCapture(bool showCursor) {
    // Try the user-session tray bridge first: returns in 0ms when absent (normal user mode or lock screen),
    // and avoids a 2s in-process WGC stall when running as SYSTEM in service mode.
    if (openBridge(showCursor)) return true;
    graphics_ = GraphicsCapture::create(monitor_, device_.Get(), nullptr, showCursor, true);
    if (graphics_) {
        firstWgcFrameBy_ = GetTickCount64() + 2000;
        return true;
    }
    return false;
}

bool Desktop::openBridge(bool showCursor) {
    if (bridgeUnsupported_) return false;
    BridgeConnectStatus status = BridgeConnectStatus::Transient;
    wgcBridge_ = WgcBridgeClient::connect(device_.Get(), adapterLuid_, displayName_,
        bounds_.right - bounds_.left, bounds_.bottom - bounds_.top, showCursor, &status);
    if (status == BridgeConnectStatus::Unsupported) {
        bridgeUnsupported_ = true;
    }
    return bool(wgcBridge_);
}

ID3D11Texture2D* Desktop::compositeCursor(ID3D11Texture2D* texture) {
    D3D11_TEXTURE2D_DESC srcDesc{};
    texture->GetDesc(&srcDesc);
    if (!composited_) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = srcDesc.Width;
        desc.Height = srcDesc.Height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags = D3D11_RESOURCE_MISC_GDI_COMPATIBLE;
        if (FAILED(device_->CreateTexture2D(&desc, nullptr, &composited_)) ||
            FAILED(composited_.As(&compositedSurface_))) {
            composited_.Reset();
            compositedSurface_.Reset();
            return texture;
        }
    }
    context_->CopyResource(composited_.Get(), texture);
    CURSORINFO ci{sizeof(ci)};
    if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) && ci.hCursor) {
        ICONINFO ii{};
        int hotX = 0, hotY = 0;
        if (GetIconInfo(ci.hCursor, &ii)) {
            hotX = static_cast<int>(ii.xHotspot);
            hotY = static_cast<int>(ii.yHotspot);
            if (ii.hbmMask) DeleteObject(ii.hbmMask);
            if (ii.hbmColor) DeleteObject(ii.hbmColor);
        }
        const int x = ci.ptScreenPos.x - bounds_.left - hotX;
        const int y = ci.ptScreenPos.y - bounds_.top - hotY;
        if (x > -256 && y > -256 && x < static_cast<int>(srcDesc.Width) && y < static_cast<int>(srcDesc.Height)) {
            HDC hdc = nullptr;
            if (SUCCEEDED(compositedSurface_->GetDC(FALSE, &hdc))) {
                DrawIconEx(hdc, x, y, ci.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
                compositedSurface_->ReleaseDC(nullptr);
            }
        }
    }
    return composited_.Get();
}

CaptureResult Desktop::captureFrame(unsigned timeout, bool showCursor, std::string* err) {
    cursorShape_ = querySystemCursorShape();
    bool sizeMismatch = false;
    bool convertFailed = false;
    auto convertFrame = [this, &sizeMismatch, &convertFailed, err](ID3D11Texture2D* texture, auto size) {
        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        if ((monitorCapture_ && (size.Width != bounds_.right - bounds_.left || size.Height != bounds_.bottom - bounds_.top)) ||
            int(desc.Width) != (bounds_.right - bounds_.left) || int(desc.Height) != (bounds_.bottom - bounds_.top)) {
            sizeMismatch = true;
            return;
        }
        if (!convert(texture, err)) convertFailed = true;
    };
    if (wgcBridge_) {
        cursorEmbedded_ = false;
        if (!isSecureDesktopActive()) {
            bool convErr = false;
            auto result = wgcBridge_->read(timeout, showCursor, [this, &convErr, err](auto* texture) {
                if (!convert(texture, err)) { convErr = true; return false; }
                return true;
            });
            if (convErr) return CaptureResult::Error;
            if (result == BridgeResult::Frame) return CaptureResult::Frame;
            if (result == BridgeResult::Timeout) return CaptureResult::Timeout;
            if (result == BridgeResult::Recreate) return CaptureResult::Recreate;
        }
        wgcBridge_.reset();
        nextBridgeRetryAt_ = GetTickCount64() + 2000;
        received_ = false;
        lastFrame_.Reset();
    }
    if (graphics_) {
        cursorEmbedded_ = false;
        graphics_->setCursor(showCursor);
        bool readErr = false;
        if (graphics_->read(timeout, convertFrame, &readErr, err)) {
            if (convertFailed) return CaptureResult::Error;
            firstWgcFrameBy_ = 0;
            return sizeMismatch ? CaptureResult::Recreate : CaptureResult::Frame;
        }
        if (readErr) {
            if (!monitorCapture_) return CaptureResult::Error;
            if (device_->GetDeviceRemovedReason() != S_OK) return CaptureResult::Recreate;
        } else if (!monitorCapture_ || (!isSecureDesktopActive() &&
            (!firstWgcFrameBy_ || GetTickCount64() < firstWgcFrameBy_))) {
            return CaptureResult::Timeout;
        }
        graphics_.reset();
        firstWgcFrameBy_ = 0;
        if (!isSecureDesktopActive() && openBridge(showCursor)) return CaptureResult::Timeout;
    }
    if (monitorCapture_ && !bridgeUnsupported_ && !isSecureDesktopActive()) {
        const ULONGLONG now = GetTickCount64();
        if (now >= nextBridgeRetryAt_) {
            nextBridgeRetryAt_ = now + 2000;
            if (openBridge(showCursor)) {
                duplication_.Reset();
                received_ = false;
                lastFrame_.Reset();
                cursorEmbedded_ = false;
                return CaptureResult::Timeout;
            }
        }
    }
    if (!duplication_) {
        if (device_->GetDeviceRemovedReason() != S_OK) return CaptureResult::Recreate;
        switchToInputDesktop();
        if (!outputDevice_ || FAILED(outputDevice_->DuplicateOutput(device_.Get(), &duplication_))) {
            if (monitorCapture_ && !isSecureDesktopActive()) {
                graphics_ = GraphicsCapture::create(monitor_, device_.Get(), nullptr, showCursor);
                if (graphics_) firstWgcFrameBy_ = GetTickCount64() + 2000;
            }
            return CaptureResult::Timeout;
        }
    }
    DXGI_OUTDUPL_FRAME_INFO info{};
    ComPtr<IDXGIResource> resource;
    auto hr = duplication_->AcquireNextFrame(timeout, &info, &resource);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT && (received_ || isSecureDesktopActive())) {
        if (showCursor != lastShowCursor_ && lastFrame_) {
            lastShowCursor_ = showCursor;
            if (!convert(showCursor ? compositeCursor(lastFrame_.Get()) : lastFrame_.Get(), err))
                return CaptureResult::Error;
            return CaptureResult::Frame;
        }
        return CaptureResult::Timeout;
    }
    if (hr == DXGI_ERROR_ACCESS_LOST) {
        cursorEmbedded_ = false;
        // Switch thread desktop (e.g., Default <-> Winlogon for lock screen / UAC).
        switchToInputDesktop();
        duplication_.Reset();
        // When returning from Winlogon to Default desktop, switch back to borderless WGC so drag cursors stay hidden.
        received_ = false;
        lastFrame_.Reset();
        if (monitorCapture_ && !isSecureDesktopActive() && openDefaultCapture(showCursor))
            return CaptureResult::Timeout;
        if (outputDevice_ && SUCCEEDED(outputDevice_->DuplicateOutput(device_.Get(), &duplication_)))
            return CaptureResult::Timeout;
        if (isSecureDesktopActive())
            return CaptureResult::Timeout;
    }
    if (hr == DXGI_ERROR_WAIT_TIMEOUT || hr == DXGI_ERROR_ACCESS_LOST) {
        graphics_ = GraphicsCapture::create(monitor_, device_.Get(), nullptr, showCursor);
        if (!graphics_) {
            if (hr == DXGI_ERROR_WAIT_TIMEOUT) return CaptureResult::Timeout;
            duplication_.Reset();
            if (outputDevice_) outputDevice_->DuplicateOutput(device_.Get(), &duplication_);
            return CaptureResult::Timeout;
        }
        duplication_.Reset();
        firstWgcFrameBy_ = GetTickCount64() + 2000;
        bool readErr = false;
        if (graphics_->read(timeout, convertFrame, &readErr, err)) {
            if (convertFailed) return CaptureResult::Error;
            firstWgcFrameBy_ = 0;
            return sizeMismatch ? CaptureResult::Recreate : CaptureResult::Frame;
        }
        return readErr ? CaptureResult::Error : CaptureResult::Timeout;
    }
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        return CaptureResult::Recreate;
    }
    if (!setHrError(hr, "Acquire desktop frame", err)) return CaptureResult::Error;
    struct Release { IDXGIOutputDuplication* duplication; ~Release(){ duplication->ReleaseFrame(); } } release{duplication_.Get()};
    if (info.LastMouseUpdateTime.QuadPart != 0) {
        if (info.PointerPosition.Visible) {
            cursorEmbedded_ = false;
        } else {
            CURSORINFO ci{sizeof(ci)};
            cursorEmbedded_ = !showCursor && GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) != 0;
        }
    }
    ComPtr<ID3D11Texture2D> texture;
    if (!setHrError(resource.As(&texture), "Desktop texture", err)) return CaptureResult::Error;
    D3D11_TEXTURE2D_DESC frameDesc{};
    texture->GetDesc(&frameDesc);
    if (int(frameDesc.Width) != (bounds_.right - bounds_.left) || int(frameDesc.Height) != (bounds_.bottom - bounds_.top)) {
        return CaptureResult::Recreate;
    }
    if (!lastFrame_) {
        D3D11_TEXTURE2D_DESC desc = frameDesc;
        desc.MiscFlags = 0;
        device_->CreateTexture2D(&desc, nullptr, &lastFrame_);
    }
    if (lastFrame_) context_->CopyResource(lastFrame_.Get(), texture.Get());
    lastShowCursor_ = showCursor;
    if (!convert(showCursor ? compositeCursor(texture.Get()) : texture.Get(), err))
        return CaptureResult::Error;
    received_ = true;
    return CaptureResult::Frame;
}
bool Desktop::convertWithShader(ID3D11Texture2D* texture, std::string* err) {
    D3D11_TEXTURE2D_DESC srcDesc{};
    texture->GetDesc(&srcDesc);

    const DXGI_FORMAT viewFormat = resolveSrvFormat(srcDesc.Format);
    ComPtr<ID3D11ShaderResourceView> directSrv;
    ID3D11ShaderResourceView* srv = nullptr;
    if ((srcDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0) {
        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        const D3D11_SHADER_RESOURCE_VIEW_DESC* descPtr = nullptr;
        if (viewFormat != srcDesc.Format) {
            srvDesc.Format = viewFormat;
            srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srvDesc.Texture2D.MipLevels = 1;
            descPtr = &srvDesc;
        }
        if (SUCCEEDED(device_->CreateShaderResourceView(texture, descPtr, &directSrv))) {
            srv = directSrv.Get();
        }
    }
    if (!srv) {
        bool recreate = !srvScratch_ || !srvScratchView_;
        if (!recreate) {
            D3D11_TEXTURE2D_DESC cached{};
            srvScratch_->GetDesc(&cached);
            recreate = (cached.Width != srcDesc.Width || cached.Height != srcDesc.Height || cached.Format != viewFormat);
        }
        if (recreate) {
            srvScratch_.Reset();
            srvScratchView_.Reset();
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = srcDesc.Width;
            desc.Height = srcDesc.Height;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = viewFormat;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (!setHrError(device_->CreateTexture2D(&desc, nullptr, &srvScratch_), "Create NV12 shader scratch texture", err))
                return false;
            if (!setHrError(device_->CreateShaderResourceView(srvScratch_.Get(), nullptr, &srvScratchView_), "Create NV12 shader scratch SRV", err))
                return false;
        }
        context_->CopyResource(srvScratch_.Get(), texture);
        srv = srvScratchView_.Get();
    }

    ID3D11SamplerState* sampler = linearSampler_.Get();
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->RSSetState(rasterizer_.Get());
    context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    context_->OMSetDepthStencilState(nullptr, 0);
    context_->VSSetShader(fullscreenVs_.Get(), nullptr, 0);
    context_->PSSetSamplers(0, 1, &sampler);
    context_->PSSetShaderResources(0, 1, &srv);

    // Y Pass (width_ x height_)
    D3D11_VIEWPORT yVp{0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_), 0.0f, 1.0f};
    ID3D11RenderTargetView* rtv = yRtv_.Get();
    context_->RSSetViewports(1, &yVp);
    context_->OMSetRenderTargets(1, &rtv, nullptr);
    context_->PSSetShader(yPs_.Get(), nullptr, 0);
    context_->Draw(3, 0);

    // UV Pass ((width_ / 2) x (height_ / 2))
    D3D11_VIEWPORT uvVp{0.0f, 0.0f, static_cast<float>(width_ / 2), static_cast<float>(height_ / 2), 0.0f, 1.0f};
    rtv = uvRtv_.Get();
    context_->RSSetViewports(1, &uvVp);
    context_->OMSetRenderTargets(1, &rtv, nullptr);
    context_->PSSetShader(uvPs_.Get(), nullptr, 0);
    context_->Draw(3, 0);

    ID3D11RenderTargetView* nullRtv = nullptr;
    ID3D11ShaderResourceView* nullSrv = nullptr;
    context_->OMSetRenderTargets(1, &nullRtv, nullptr);
    context_->PSSetShaderResources(0, 1, &nullSrv);
    return true;
}

bool Desktop::convert(ID3D11Texture2D* texture, std::string* err) {
    if (yRtv_ && uvRtv_ && fullscreenVs_ && yPs_ && uvPs_) {
        return convertWithShader(texture, err);
    }
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC view{};
    view.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11VideoProcessorInputView> input;
    if (!setHrError(video_->CreateVideoProcessorInputView(texture, formats_.Get(), &view, &input), "Desktop input view", err))
        return false;
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = input.Get();
    return setHrError(processorContext_->VideoProcessorBlt(processor_.Get(), output_.Get(), 0, 1, &stream), "Convert desktop to NV12", err);
}
}
