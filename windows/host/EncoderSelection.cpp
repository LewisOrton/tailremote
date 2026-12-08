#include "Encoder.h"
#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <map>
#include <mutex>
#include <tuple>
#include <d3d10.h>
#include <dxgi1_6.h>

namespace tv {
namespace {
using Clock = std::chrono::steady_clock;
struct Candidate { std::string name, label; ComPtr<ID3D11Device> device; };
struct Measured { Candidate candidate; double p95; };
using CacheKey = std::tuple<LONG, DWORD, int, int, int, VideoCodec>;
std::mutex cacheMutex;
std::map<CacheKey, std::string> cache;

bool measure(Encoder& enc, ID3D11Texture2D* sample, int fps, double& p95Out, std::string* err) {
    std::map<int64_t, Clock::time_point> submits;
    std::vector<double> latency;
    bool key = false;
    for (int i = 0; i < 16; ++i) {
        int64_t pts = i * 90000 / fps;
        submits.emplace(pts, Clock::now());
        if (!enc.encode(sample, pts, i == 0 || i == 8, [&](const EncodedPacket& p) {
            key |= p.key;
            if (auto it = submits.find(p.pts); it != submits.end() && p.pts > 0) {
                // The probe submits in bursts. A backend that waits for a later input
                // also incurs the intervening frame periods during interactive capture.
                double elapsed = std::chrono::duration<double, std::milli>(Clock::now() - it->second).count();
                latency.push_back(std::max(elapsed, (pts - p.pts) / 90.0));
            }
        }, err)) {
            return false;
        }
    }
    if (!key || latency.size() < 6) {
        if (err) *err = "No usable low-delay stream";
        return false;
    }
    std::sort(latency.begin(), latency.end());
    p95Out = latency[size_t(std::ceil(.95 * latency.size())) - 1];
    return true;
}
} // namespace

std::unique_ptr<Encoder> selectEncoder(ID3D11Texture2D* sample, UINT vendor, VideoCodec codec, int fps, int bitrate,
                                      std::string& implementation, const std::vector<std::string>& failed,
                                      std::string* err) {
    ComPtr<ID3D11Device> source;
    sample->GetDevice(&source);
    D3D11_TEXTURE2D_DESC desc{};
    sample->GetDesc(&desc);
    ComPtr<IDXGIDevice> dxgi;
    if (!setHrError(source.As(&dxgi), "Identify capture device", err)) return nullptr;
    ComPtr<IDXGIAdapter> adapter;
    if (!setHrError(dxgi->GetAdapter(&adapter), "Identify capture adapter", err)) return nullptr;
    DXGI_ADAPTER_DESC info{};
    if (!setHrError(adapter->GetDesc(&info), "Read capture adapter", err)) return nullptr;
    CacheKey key{info.AdapterLuid.HighPart, info.AdapterLuid.LowPart, int(desc.Width), int(desc.Height), fps, codec};
    std::string cached;
    { std::lock_guard lock(cacheMutex); if (auto i = cache.find(key); i != cache.end()) cached = i->second; }
    auto open = [&](const Candidate& choice, std::string* openErr) -> std::unique_ptr<Encoder> {
        auto enc = std::make_unique<Encoder>();
        if (!enc->open(source.Get(), choice.name, desc.Width, desc.Height, fps, bitrate, choice.device.Get(), openErr))
            return nullptr;
        return enc;
    };
    std::vector<Measured> ranked;
    std::unique_ptr<Encoder> ready;
    auto tryCandidate = [&](Candidate c) {
        if (std::find(failed.begin(), failed.end(), c.label) != failed.end()) return;
        std::string candErr;
        auto encoder = open(c, &candErr);
        if (!encoder) {
            std::fprintf(stderr, "%s: %s\n", c.label.c_str(), candErr.c_str());
            return;
        }
        if (c.label == cached) { implementation = c.label; ready = std::move(encoder); return; }
        double p95 = 0.0;
        if (!measure(*encoder, sample, fps, p95, &candErr)) {
            std::fprintf(stderr, "%s: %s\n", c.label.c_str(), candErr.c_str());
            return;
        }
        ranked.push_back({std::move(c), p95});
    };
    for (auto& name : encoders(vendor, codec)) {
        tryCandidate({name, name, source});
        if (ready) return ready;
    }
    if (ranked.empty() || std::none_of(ranked.begin(), ranked.end(), [&](auto& m) { return m.p95 < 1000. / fps; })) {
        ComPtr<IDXGIFactory1> factory;
        if (!setHrError(adapter->GetParent(IID_PPV_ARGS(&factory)), "Enumerate fallback GPUs", err)) return nullptr;
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter1> other;
            if (factory->EnumAdapters1(i, &other) != S_OK) break;
            DXGI_ADAPTER_DESC1 d{};
            other->GetDesc1(&d);
            if ((d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ||
                (d.AdapterLuid.LowPart == info.AdapterLuid.LowPart && d.AdapterLuid.HighPart == info.AdapterLuid.HighPart))
                continue;
            ComPtr<ID3D11Device> device;
            if (FAILED(D3D11CreateDevice(other.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr)))
                continue;
            ComPtr<ID3D10Multithread> guard;
            if (SUCCEEDED(device.As(&guard))) guard->SetMultithreadProtected(TRUE);
            for (auto& name : encoders(d.VendorId, codec)) {
                tryCandidate({name, name + " (GPU " + std::to_string(i) + ")", device});
                if (ready) return ready;
            }
        }
    }
    std::sort(ranked.begin(), ranked.end(), [](auto& a, auto& b) { return a.p95 < b.p95; });
    for (auto& m : ranked) {
        if (auto encoder = open(m.candidate, nullptr)) {
            implementation = m.candidate.label;
            std::lock_guard lock(cacheMutex);
            cache[key] = implementation;
            return encoder;
        }
    }
    if (codec == VideoCodec::H265) {
        if (err) *err = "No hardware HEVC encoder available";
        return nullptr;
    }
    Candidate software{"h264_mf_software", "h264_mf_software", source};
    if (std::find(failed.begin(), failed.end(), software.label) != failed.end()) {
        if (err) *err = "All encoders failed on this output";
        return nullptr;
    }
    auto encoder = open(software, err);
    if (!encoder) return nullptr;
    implementation = software.label;
    return encoder;
}

bool supportsHardwareHEVC() {
    static const bool supported = [] {
        ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
        ComPtr<IDXGIFactory6> factory6;
        factory.As(&factory6);
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter1> adapter;
            HRESULT hr = factory6
                ? factory6->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_MINIMUM_POWER, IID_PPV_ARGS(&adapter))
                : factory->EnumAdapters1(i, &adapter);
            if (hr != S_OK) break;
            DXGI_ADAPTER_DESC1 d{};
            if (FAILED(adapter->GetDesc1(&d)) || (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
            ComPtr<ID3D11Device> device;
            if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr)))
                continue;
            ComPtr<ID3D10Multithread> guard;
            if (SUCCEEDED(device.As(&guard))) guard->SetMultithreadProtected(TRUE);
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = 1280; desc.Height = 720; desc.Format = DXGI_FORMAT_NV12;
            desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            ComPtr<ID3D11Texture2D> sample;
            if (FAILED(device->CreateTexture2D(&desc, nullptr, &sample))) continue;
            std::string impl;
            if (selectEncoder(sample.Get(), d.VendorId, VideoCodec::H265, 60, 4000000, impl, {}))
                return true;
        }
        return false;
    }();
    return supported;
}
} // namespace tv
