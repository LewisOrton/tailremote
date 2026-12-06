#include "Encoder.h"
#include <algorithm>
#include <cmath>
#include <chrono>
#include <map>
#include <mutex>
#include <tuple>
#include <d3d10.h>

namespace tv {
namespace {
using Clock=std::chrono::steady_clock;
struct Candidate { std::string name, label; ComPtr<ID3D11Device> device; };
struct Measured { Candidate candidate; double p95; };
using CacheKey=std::tuple<LONG,DWORD,int,int,int,VideoCodec>;
std::mutex cacheMutex;
std::map<CacheKey,std::string> cache;

double measure(Encoder& enc,ID3D11Texture2D* sample,int fps) {
    std::map<int64_t,Clock::time_point> submits;
    std::vector<double> latency;
    bool key=false;
    for(int i=0;i<16;++i) {
        int64_t pts=i*90000/fps;
        submits.emplace(pts,Clock::now());
        enc.encode(sample,pts,i==0 || i==8,[&](const EncodedPacket& p){
            key |= p.key;
            if(auto it=submits.find(p.pts);it!=submits.end() && p.pts>0)
            {
                // The probe submits in bursts. A backend that waits for a later input
                // also incurs the intervening frame periods during interactive capture.
                double elapsed = std::chrono::duration<double,std::milli>(Clock::now()-it->second).count();
                latency.push_back(std::max(elapsed, (pts - p.pts) / 90.0));
            }
        });
    }
    if(!key || latency.size()<6) throw std::runtime_error("No usable low-delay stream");
    std::sort(latency.begin(),latency.end());
    return latency[size_t(std::ceil(.95*latency.size()))-1];
}
}
std::unique_ptr<Encoder> selectEncoder(ID3D11Texture2D* sample,UINT vendor,VideoCodec codec,int fps,int bitrate,
                                      std::string& implementation,const std::vector<std::string>& failed) {
    ComPtr<ID3D11Device> source; sample->GetDevice(&source);
    D3D11_TEXTURE2D_DESC desc{};sample->GetDesc(&desc);
    ComPtr<IDXGIDevice> dxgi;check(source.As(&dxgi),"Identify capture device");
    ComPtr<IDXGIAdapter> adapter;check(dxgi->GetAdapter(&adapter),"Identify capture adapter");
    DXGI_ADAPTER_DESC info{};check(adapter->GetDesc(&info),"Read capture adapter");
    CacheKey key{info.AdapterLuid.HighPart,info.AdapterLuid.LowPart,desc.Width,desc.Height,fps,codec};
    std::string cached;
    {std::lock_guard lock(cacheMutex); if(auto i=cache.find(key);i!=cache.end())cached=i->second;}
    auto open=[&](const Candidate& choice) {
        auto enc=std::make_unique<Encoder>();
        enc->open(source.Get(),choice.name,desc.Width,desc.Height,fps,bitrate,choice.device.Get());
        return enc;
    };
    std::vector<Measured> ranked;
    std::unique_ptr<Encoder> ready;
    auto tryCandidate=[&](Candidate c){
        if(std::find(failed.begin(),failed.end(),c.label)!=failed.end())return;
        try {
            auto encoder=open(c);
            if(c.label==cached) {implementation=c.label;ready=std::move(encoder);return;}
            auto p95=measure(*encoder,sample,fps);
            ranked.push_back({std::move(c),p95});
        } catch(const std::exception& e){std::fprintf(stderr,"%s: %s\n",c.label.c_str(),e.what());}
    };
    for(auto& name:encoders(vendor,codec)) {
        tryCandidate({name,name,source});
        if(ready) return ready;
    }
    if(ranked.empty() || std::none_of(ranked.begin(),ranked.end(),[&](auto& m){return m.p95<1000./fps;})) {
        ComPtr<IDXGIFactory1> factory;check(adapter->GetParent(IID_PPV_ARGS(&factory)),"Enumerate fallback GPUs");
        for(UINT i=0;;++i) {
            ComPtr<IDXGIAdapter1> other;
            if(factory->EnumAdapters1(i,&other)!=S_OK)break;
            DXGI_ADAPTER_DESC1 d{};other->GetDesc1(&d);
            if((d.Flags&DXGI_ADAPTER_FLAG_SOFTWARE) || (d.AdapterLuid.LowPart==info.AdapterLuid.LowPart && d.AdapterLuid.HighPart==info.AdapterLuid.HighPart))continue;
            ComPtr<ID3D11Device> device;
            if(FAILED(D3D11CreateDevice(other.Get(),D3D_DRIVER_TYPE_UNKNOWN,nullptr,D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                nullptr,0,D3D11_SDK_VERSION,&device,nullptr,nullptr)))continue;
            ComPtr<ID3D10Multithread> guard;
            if(SUCCEEDED(device.As(&guard)))guard->SetMultithreadProtected(TRUE);
            for(auto& name:encoders(d.VendorId,codec)) {
                tryCandidate({name,name+" (GPU "+std::to_string(i)+")",device});
                if(ready)return ready;
            }
        }
    }
    std::sort(ranked.begin(),ranked.end(),[](auto& a,auto& b){return a.p95<b.p95;});
    for(auto& m:ranked) {
        try {
            auto encoder=open(m.candidate);
            implementation=m.candidate.label;
            std::lock_guard lock(cacheMutex);cache[key]=implementation;
            return encoder;
        } catch(const std::exception&) { }
    }
    if(codec==VideoCodec::H265)
        throw std::runtime_error("No hardware HEVC encoder available");
    Candidate software{"h264_mf_software","h264_mf_software",source};
    if(std::find(failed.begin(),failed.end(),software.label)!=failed.end())
        throw std::runtime_error("All encoders failed on this output");
    auto encoder=open(software);
    implementation=software.label;
    return encoder;
}

bool supportsHardwareHEVC() {
    static const bool supported = [] {
        try {
            ComPtr<IDXGIFactory1> factory;
            if(FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
            for(UINT i=0;;++i) {
                ComPtr<IDXGIAdapter1> adapter;
                if(factory->EnumAdapters1(i,&adapter)!=S_OK) break;
                DXGI_ADAPTER_DESC1 d{};
                if(FAILED(adapter->GetDesc1(&d)) || (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
                ComPtr<ID3D11Device> device;
                if(FAILED(D3D11CreateDevice(adapter.Get(),D3D_DRIVER_TYPE_UNKNOWN,nullptr,D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                    nullptr,0,D3D11_SDK_VERSION,&device,nullptr,nullptr))) continue;
                ComPtr<ID3D10Multithread> guard;
                if(SUCCEEDED(device.As(&guard))) guard->SetMultithreadProtected(TRUE);
                D3D11_TEXTURE2D_DESC desc{};
                desc.Width=1280; desc.Height=720; desc.Format=DXGI_FORMAT_NV12;
                desc.MipLevels=desc.ArraySize=desc.SampleDesc.Count=1;
                desc.Usage=D3D11_USAGE_DEFAULT;
                ComPtr<ID3D11Texture2D> sample;
                if(FAILED(device->CreateTexture2D(&desc,nullptr,&sample))) continue;
                std::string impl;
                selectEncoder(sample.Get(),d.VendorId,VideoCodec::H265,60,4000000,impl,{});
                return true;
            }
        } catch(const std::exception&) {}
        return false;
    }();
    return supported;
}
}
