#include "Encoder.h"
#include <roapi.h>
#include <winrt/base.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <thread>
#include <cstdio>

int main(int argc, char** argv) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    const bool allGpus = argc >= 2 && std::string_view(argv[1]) == "--all-gpus";
    if (allGpus) {
        tv::ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return 1;
        for (UINT i = 0;; ++i) {
            tv::ComPtr<IDXGIAdapter1> adapter;
            if (factory->EnumAdapters1(i, &adapter) != S_OK) break;
            DXGI_ADAPTER_DESC1 desc{};
            adapter->GetDesc1(&desc);
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
            tv::ComPtr<ID3D11Device> dev;
            if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                         D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                                         D3D11_SDK_VERSION, &dev, nullptr, nullptr))) continue;
            D3D11_TEXTURE2D_DESC td{};
            td.Width = 1920; td.Height = 1080; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_NV12; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
            tv::ComPtr<ID3D11Texture2D> tex;
            if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex))) continue;
            for (const char* backend : {"h264_mf", "hevc_mf"}) {
                try {
                    tv::Encoder enc;
                    enc.open(dev.Get(), backend, 1920, 1080, 60, 6000000);
                    int packets = 0, keys = 0;
                    size_t totalBytes = 0;
                    std::vector<double> elapsed;
                    using Clock = std::chrono::steady_clock;
                    std::array<Clock::time_point, 60> submitted;
                    for (int n = 0; n < 60; ++n) {
                        submitted[n] = Clock::now();
                        enc.encode(tex.Get(), n * 1500, n % 30 == 0, [&](const tv::EncodedPacket& p) {
                            packets++;
                            totalBytes += p.size;
                            if (p.pts >= 0 && p.pts <= n * 1500 && p.pts % 1500 == 0)
                                elapsed.push_back(std::chrono::duration<double, std::milli>(Clock::now() - submitted[p.pts / 1500]).count());
                            if (p.key) keys++;
                        });
                    }
                    std::sort(elapsed.begin(), elapsed.end());
                    double med = elapsed.empty() ? 0 : elapsed[elapsed.size() / 2];
                    double p95 = elapsed.empty() ? 0 : elapsed[(95 * elapsed.size() + 99) / 100 - 1];
                    std::printf("GPU%u [%ls] %s (%s) 1920x1080 packets=%d keys=%d bytes=%zu median_ms=%.2f p95_ms=%.2f\n",
                                i, desc.Description, backend, enc.friendlyName().c_str(), packets, keys, totalBytes, med, p95);
                } catch (const std::exception& e) {
                    std::fprintf(stderr, "GPU%u [%ls] %s: %s\n", i, desc.Description, backend, e.what());
                }
            }
        }
        return 0;
    }
    int successes = 0;
    int tested = 0;
    try {
        for (const auto& display : tv::displays()) {
            ++tested;
            bool any = false;
            for (auto codec : {tv::VideoCodec::H264, tv::VideoCodec::H265})
            for (const auto& name : tv::encoders(display.vendor, codec)) {
                try {
                    tv::Desktop desktop(display);
                    tv::Encoder encoder;
                    encoder.open(desktop.device(), name, desktop.width(), desktop.height(), 60, 6000000);
                    if (!desktop.capture(2500)) throw std::runtime_error("Desktop frame timed out");
                    int packets = 0, keys = 0;
                    using Clock = std::chrono::steady_clock;
                    std::array<Clock::time_point,60> submitted;
                    std::vector<double> elapsed;
                    auto start = Clock::now();
                    for (int n = 0; n < 60; ++n) {
                        std::this_thread::sleep_until(start + std::chrono::microseconds(n * 1000000 / 60));
                        if (n) desktop.capture(0);
                        submitted[n] = Clock::now();
                        encoder.encode(desktop.texture(), n * 1500, n % 30 == 0, [&](const tv::EncodedPacket& p) {
                            packets++;
                            if (p.pts >= 0 && p.pts <= n * 1500 && p.pts % 1500 == 0)
                                elapsed.push_back(std::chrono::duration<double,std::milli>(Clock::now()-submitted[p.pts/1500]).count());
                            if (p.key) keys++;
                        });
                    }
                    if (packets < 30 || keys < 2) throw std::runtime_error("No continuous stream with requested keyframes");
                    if (elapsed.empty()) throw std::runtime_error("No matching output timestamps");
                    std::sort(elapsed.begin(),elapsed.end());
                    std::printf("%s %s %dx%d packets=%d keys=%d median_ms=%.2f p95_ms=%.2f\n", display.id.c_str(), name.c_str(),
                                desktop.width(), desktop.height(), packets, keys, elapsed[elapsed.size()/2], elapsed[(95*elapsed.size()+99)/100-1]);
                    any = true;
                } catch (const winrt::hresult_error& e) {
                    std::fprintf(stderr, "%s %s: %s\n", display.id.c_str(), name.c_str(), winrt::to_string(e.message()).c_str());
                } catch (const std::exception& e) {
                    std::fprintf(stderr, "%s %s: %s\n", display.id.c_str(), name.c_str(), e.what());
                }
            }
            if (any) ++successes;
        }
    } catch (const std::exception& e) { std::fprintf(stderr, "%s\n", e.what()); }
    return tested && successes == tested ? 0 : 1;
}
