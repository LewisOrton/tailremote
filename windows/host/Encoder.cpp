#include "Encoder.h"
#include <codecapi.h>
#include <d3d10.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <strmif.h>
#include <wmcodecdsp.h>
#include <algorithm>
#include <cstdio>
#include <stdexcept>

namespace tv {
namespace {

void requireHr(HRESULT hr, const char* op) {
    if (SUCCEEDED(hr)) return;
    char buf[128];
    std::snprintf(buf, sizeof(buf), "%s (HRESULT 0x%08lX)", op, static_cast<unsigned long>(hr));
    throw std::runtime_error(buf);
}

std::string wideToUtf8(const wchar_t* w) {
    if (!w || !*w) return {};
    int len = static_cast<int>(wcslen(w));
    int n = WideCharToMultiByte(CP_UTF8, 0, w, len, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, len, out.data(), n, nullptr, nullptr);
    return out;
}

void setU32(ICodecAPI* api, const GUID& prop, UINT32 val) {
    if (!api) return;
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_UI4;
    v.ulVal = val;
    api->SetValue(&prop, &v);
}

void setBool(ICodecAPI* api, const GUID& prop, bool val) {
    if (!api) return;
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_BOOL;
    v.boolVal = val ? VARIANT_TRUE : VARIANT_FALSE;
    api->SetValue(&prop, &v);
}

LUID adapterLuid(ID3D11Device* device) {
    ComPtr<IDXGIDevice> dxgi;
    requireHr(device->QueryInterface(IID_PPV_ARGS(&dxgi)), "Query IDXGIDevice");
    ComPtr<IDXGIAdapter> adapter;
    requireHr(dxgi->GetAdapter(&adapter), "Get DXGI adapter");
    DXGI_ADAPTER_DESC desc{};
    requireHr(adapter->GetDesc(&desc), "Get adapter desc");
    return desc.AdapterLuid;
}

} // namespace

std::vector<std::string> encoders(UINT /*vendor*/, VideoCodec codec) {
    return {codec == VideoCodec::H265 ? "hevc_mf" : "h264_mf"};
}

Encoder::Encoder() = default;

Encoder::~Encoder() {
    if (mft_) {
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        ComPtr<IMFShutdown> shutdown;
        if (SUCCEEDED(mft_.As(&shutdown))) shutdown->Shutdown();
    }
    codecApi_.Reset();
    events_.Reset();
    mft_.Reset();
    dxgiManager_.Reset();
    pool_.clear();
    staging_.Reset();
    context_.Reset();
    captureContext_.Reset();
    encodeDevice_.Reset();
    if (mfStarted_) MFShutdown();
}

void Encoder::open(ID3D11Device* device, const std::string& backend, int w, int h, int fps, int bitrate, ID3D11Device* encodeDevice) {
    requireHr(MFStartup(MF_VERSION, MFSTARTUP_LITE), "MFStartup");
    mfStarted_ = true;

    software_ = (backend == "h264_mf_software");
    const bool hevc = backend.starts_with("hevc_");
    if (!encodeDevice) encodeDevice = device;
    encodeDevice_ = encodeDevice;
    encodeDevice_->GetImmediateContext(&context_);
    width_ = w;
    height_ = h;
    fps_ = std::max(1, fps);
    frameIndex_ = 0;
    pendingNeedInput_ = false;
    for (auto& e : ptsRing_) e.valid = false;
    ptsWrite_ = 0;

    if (software_ || device != encodeDevice) {
        device->GetImmediateContext(&captureContext_);
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = w;
        desc.Height = h;
        desc.Format = DXGI_FORMAT_NV12;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        check(device->CreateTexture2D(&desc, nullptr, &staging_), "Create fallback readback surface");
    }

    const GUID outSubtype = hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264;
    MFT_REGISTER_TYPE_INFO inInfo{MFMediaType_Video, MFVideoFormat_NV12};
    MFT_REGISTER_TYPE_INFO outInfo{MFMediaType_Video, outSubtype};

    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    if (software_) {
        requireHr(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                            MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                            nullptr, &outInfo, &activates, &count),
                  "Enumerate software video encoder");
    } else {
        ComPtr<IMFAttributes> enumAttrs;
        requireHr(MFCreateAttributes(&enumAttrs, 1), "Create MFT enum attributes");
        LUID luid = adapterLuid(encodeDevice);
        requireHr(enumAttrs->SetBlob(MFT_ENUM_ADAPTER_LUID, reinterpret_cast<const UINT8*>(&luid), sizeof(luid)), "Set adapter LUID");
        requireHr(MFTEnum2(MFT_CATEGORY_VIDEO_ENCODER,
                           MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
                           &inInfo, &outInfo, enumAttrs.Get(), &activates, &count),
                  "Enumerate hardware video encoder for adapter");
    }

    if (count == 0 || !activates) {
        if (activates) CoTaskMemFree(activates);
        throw std::runtime_error("No Media Foundation encoder available for " + backend);
    }

    HRESULT actHr = E_FAIL;
    for (UINT32 i = 0; i < count; ++i) {
        ComPtr<IMFTransform> candidate;
        actHr = activates[i]->ActivateObject(IID_PPV_ARGS(&candidate));
        if (SUCCEEDED(actHr) && candidate) {
            wchar_t* nameBuf = nullptr;
            UINT32 nameLen = 0;
            if (SUCCEEDED(activates[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &nameBuf, &nameLen)) && nameBuf) {
                friendlyName_ = wideToUtf8(nameBuf);
                CoTaskMemFree(nameBuf);
            }
            mft_ = std::move(candidate);
            break;
        }
    }
    for (UINT32 i = 0; i < count; ++i) activates[i]->Release();
    CoTaskMemFree(activates);
    if (!mft_) requireHr(actHr, "Activate video encoder MFT");

    ComPtr<IMFAttributes> mftAttrs;
    if (SUCCEEDED(mft_->GetAttributes(&mftAttrs)) && mftAttrs) {
        UINT32 isAsync = 0;
        if (SUCCEEDED(mftAttrs->GetUINT32(MF_TRANSFORM_ASYNC, &isAsync)) && isAsync) {
            requireHr(mftAttrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE), "Unlock async MFT");
            requireHr(mft_.As(&events_), "Query IMFMediaEventGenerator");
            async_ = true;
        }
    }

    if (!software_) {
        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(encodeDevice_->QueryInterface(IID_PPV_ARGS(&mt)))) mt->SetMultithreadProtected(TRUE);
        UINT resetToken = 0;
        requireHr(MFCreateDXGIDeviceManager(&resetToken, &dxgiManager_), "MFCreateDXGIDeviceManager");
        requireHr(dxgiManager_->ResetDevice(encodeDevice_.Get(), resetToken), "ResetDevice on DXGI manager");
        requireHr(mft_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(dxgiManager_.Get())),
                  "Attach D3D11 device manager to MFT");

        pool_.resize(4);
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_NV12;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        for (auto& tex : pool_) {
            requireHr(encodeDevice_->CreateTexture2D(&td, nullptr, &tex), "Create encoder NV12 texture");
        }
    }

    DWORD inCount = 0, outCount = 0;
    if (SUCCEEDED(mft_->GetStreamCount(&inCount, &outCount)) && inCount > 0 && outCount > 0) {
        std::vector<DWORD> inIds(inCount), outIds(outCount);
        if (SUCCEEDED(mft_->GetStreamIDs(inCount, inIds.data(), outCount, outIds.data()))) {
            inStreamId_ = inIds[0];
            outStreamId_ = outIds[0];
        }
    }

    mft_.As(&codecApi_);
    setU32(codecApi_.Get(), CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR);
    setU32(codecApi_.Get(), CODECAPI_AVEncCommonMeanBitRate, static_cast<UINT32>(bitrate));
    setU32(codecApi_.Get(), CODECAPI_AVEncCommonMaxBitRate, static_cast<UINT32>(bitrate));
    setU32(codecApi_.Get(), CODECAPI_AVEncCommonBufferSize, static_cast<UINT32>(std::max(1, bitrate / 10)));
    setBool(codecApi_.Get(), CODECAPI_AVLowLatencyMode, true);
    setU32(codecApi_.Get(), CODECAPI_AVEncMPVDefaultBPictureCount, 0);
    setU32(codecApi_.Get(), CODECAPI_AVEncMPVGOPSize, static_cast<UINT32>(hevc ? std::min(7200, fps_ * 240) : fps_ * 4));
    setU32(codecApi_.Get(), CODECAPI_AVEncCommonQualityVsSpeed, 50);

    ComPtr<IMFMediaType> outType;
    requireHr(MFCreateMediaType(&outType), "Create output media type");
    requireHr(outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video), "Set output major type");
    requireHr(outType->SetGUID(MF_MT_SUBTYPE, outSubtype), "Set output subtype");
    requireHr(outType->SetUINT32(MF_MT_AVG_BITRATE, static_cast<UINT32>(bitrate)), "Set output bitrate");
    requireHr(MFSetAttributeSize(outType.Get(), MF_MT_FRAME_SIZE, w, h), "Set output frame size");
    requireHr(MFSetAttributeRatio(outType.Get(), MF_MT_FRAME_RATE, fps_, 1), "Set output frame rate");
    requireHr(MFSetAttributeRatio(outType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1), "Set output PAR");
    requireHr(outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive), "Set output interlace");
    outType->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    outType->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    outType->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_sRGB);
    outType->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    outType->SetUINT32(MF_MT_MPEG2_PROFILE, hevc ? eAVEncH265VProfile_Main_420_8 : eAVEncH264VProfile_ConstrainedBase);

    HRESULT hr = mft_->SetOutputType(outStreamId_, outType.Get(), 0);
    if (FAILED(hr) && !hevc) {
        outType->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Base);
        hr = mft_->SetOutputType(outStreamId_, outType.Get(), 0);
    }
    if (FAILED(hr)) {
        outType->DeleteItem(MF_MT_MPEG2_PROFILE);
        hr = mft_->SetOutputType(outStreamId_, outType.Get(), 0);
    }
    if (FAILED(hr)) requireHr(hr, ("SetOutputType [" + friendlyName_ + "]").c_str());

    ComPtr<IMFMediaType> inType;
    requireHr(MFCreateMediaType(&inType), "Create input media type");
    requireHr(inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video), "Set input major type");
    requireHr(inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12), "Set input subtype");
    requireHr(MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, w, h), "Set input frame size");
    requireHr(MFSetAttributeRatio(inType.Get(), MF_MT_FRAME_RATE, fps_, 1), "Set input frame rate");
    requireHr(MFSetAttributeRatio(inType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1), "Set input PAR");
    requireHr(inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive), "Set input interlace");
    inType->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    inType->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    inType->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_sRGB);
    inType->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    requireHr(mft_->SetInputType(inStreamId_, inType.Get(), 0), "SetInputType");

    // Re-apply low-latency & bitrate after media types for drivers that validate post-SetOutputType.
    setBool(codecApi_.Get(), CODECAPI_AVLowLatencyMode, true);
    setU32(codecApi_.Get(), CODECAPI_AVEncCommonMeanBitRate, static_cast<UINT32>(bitrate));
    setU32(codecApi_.Get(), CODECAPI_AVEncCommonMaxBitRate, static_cast<UINT32>(bitrate));

    MFT_OUTPUT_STREAM_INFO streamInfo{};
    requireHr(mft_->GetOutputStreamInfo(outStreamId_, &streamInfo), "GetOutputStreamInfo");
    providesSamples_ = (streamInfo.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
    outBufferSize_ = std::max<DWORD>(streamInfo.cbSize, 1024 * 1024);

    requireHr(mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0), "Begin streaming");
    requireHr(mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0), "Start of stream");
}

void Encoder::setBitrate(int bitrate) {
    if (!codecApi_ || bitrate <= 0) return;
    setU32(codecApi_.Get(), CODECAPI_AVEncCommonMeanBitRate, static_cast<UINT32>(bitrate));
    setU32(codecApi_.Get(), CODECAPI_AVEncCommonMaxBitRate, static_cast<UINT32>(bitrate));
}

void Encoder::drainOutput(const Packet& callback) {
    MFT_OUTPUT_DATA_BUFFER outBuf{};
    outBuf.dwStreamID = outStreamId_;
    ComPtr<IMFSample> allocSample;
    if (!providesSamples_) {
        requireHr(MFCreateSample(&allocSample), "Create output sample");
        ComPtr<IMFMediaBuffer> buf;
        requireHr(MFCreateMemoryBuffer(outBufferSize_, &buf), "Create output buffer");
        requireHr(allocSample->AddBuffer(buf.Get()), "Add output buffer");
        outBuf.pSample = allocSample.Get();
    }

    DWORD status = 0;
    HRESULT hr = mft_->ProcessOutput(0, 1, &outBuf, &status);
    if (outBuf.pEvents) outBuf.pEvents->Release();
    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return;
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        ComPtr<IMFMediaType> newType;
        if (SUCCEEDED(mft_->GetOutputAvailableType(outStreamId_, 0, &newType))) {
            mft_->SetOutputType(outStreamId_, newType.Get(), 0);
            MFT_OUTPUT_STREAM_INFO info{};
            if (SUCCEEDED(mft_->GetOutputStreamInfo(outStreamId_, &info))) {
                providesSamples_ = (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
                outBufferSize_ = std::max<DWORD>(info.cbSize, 1024 * 1024);
            }
        }
        return;
    }
    requireHr(hr, "ProcessOutput");

    ComPtr<IMFSample> sample;
    if (providesSamples_) {
        sample.Attach(outBuf.pSample);
    } else {
        sample = allocSample;
    }
    if (!sample) return;

    ComPtr<IMFMediaBuffer> contig;
    requireHr(sample->ConvertToContiguousBuffer(&contig), "ConvertToContiguousBuffer");
    BYTE* ptr = nullptr;
    DWORD curLen = 0;
    requireHr(contig->Lock(&ptr, nullptr, &curLen), "Lock output buffer");

    LONGLONG sampleTime = 0;
    sample->GetSampleTime(&sampleTime);
    int64_t outPts = sampleTime * 9 / 1000;
    for (auto& e : ptsRing_) {
        if (e.valid && e.mfTime == sampleTime) {
            outPts = e.pts;
            e.valid = false;
            break;
        }
    }
    UINT32 cleanPoint = 0;
    sample->GetUINT32(MFSampleExtension_CleanPoint, &cleanPoint);

    try {
        callback(EncodedPacket{ptr, curLen, outPts, cleanPoint != 0});
    } catch (...) {
        contig->Unlock();
        throw;
    }
    contig->Unlock();
}

void Encoder::encode(ID3D11Texture2D* texture, int64_t pts, bool key, const Packet& callback) {
    ComPtr<IMFSample> sample;
    requireHr(MFCreateSample(&sample), "MFCreateSample");
    ComPtr<IMFMediaBuffer> buffer;

    if (software_) {
        captureContext_->CopyResource(staging_.Get(), texture);
        D3D11_MAPPED_SUBRESOURCE src{};
        check(captureContext_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &src), "Read fallback frame");
        const DWORD nv12Size = static_cast<DWORD>(width_ * height_ * 3 / 2);
        HRESULT hr = MFCreateMemoryBuffer(nv12Size, &buffer);
        if (FAILED(hr)) {
            captureContext_->Unmap(staging_.Get(), 0);
            requireHr(hr, "MFCreateMemoryBuffer");
        }
        BYTE* dst = nullptr;
        hr = buffer->Lock(&dst, nullptr, nullptr);
        if (FAILED(hr)) {
            captureContext_->Unmap(staging_.Get(), 0);
            requireHr(hr, "Lock software buffer");
        }
        auto* row = static_cast<const uint8_t*>(src.pData);
        for (int y = 0; y < height_ * 3 / 2; ++y) {
            memcpy(dst + y * width_, row, width_);
            row += src.RowPitch;
        }
        captureContext_->Unmap(staging_.Get(), 0);
        buffer->Unlock();
        buffer->SetCurrentLength(nv12Size);
    } else {
        auto* dstTex = pool_[poolIndex_++ % pool_.size()].Get();
        if (staging_) {
            captureContext_->CopyResource(staging_.Get(), texture);
            D3D11_MAPPED_SUBRESOURCE src{};
            check(captureContext_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &src), "Read cross-GPU frame");
            context_->UpdateSubresource(dstTex, 0, nullptr, src.pData, src.RowPitch, 0);
            captureContext_->Unmap(staging_.Get(), 0);
        } else {
            context_->CopySubresourceRegion(dstTex, 0, 0, 0, 0, texture, 0, nullptr);
        }
        requireHr(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), dstTex, 0, FALSE, &buffer), "MFCreateDXGISurfaceBuffer");
        ComPtr<IMF2DBuffer> buf2d;
        if (SUCCEEDED(buffer.As(&buf2d))) {
            DWORD len = 0;
            if (SUCCEEDED(buf2d->GetContiguousLength(&len))) buffer->SetCurrentLength(len);
        }
    }

    requireHr(sample->AddBuffer(buffer.Get()), "Add input buffer");
    const LONGLONG frameDur = 10000000LL / fps_;
    const LONGLONG mfTime = frameIndex_++ * frameDur;
    ptsRing_[ptsWrite_++ & 63u] = {mfTime, pts, true};
    requireHr(sample->SetSampleTime(mfTime), "SetSampleTime");
    requireHr(sample->SetSampleDuration(frameDur), "SetSampleDuration");

    if (async_) {
        while (!pendingNeedInput_) {
            ComPtr<IMFMediaEvent> evt;
            requireHr(events_->GetEvent(0, &evt), "GetEvent (wait input)");
            MediaEventType type = MEUnknown;
            requireHr(evt->GetType(&type), "GetEvent type");
            if (type == METransformNeedInput) {
                pendingNeedInput_ = true;
            } else if (type == METransformHaveOutput) {
                drainOutput(callback);
            } else if (type == MEError) {
                HRESULT errHr = E_FAIL;
                evt->GetStatus(&errHr);
                requireHr(errHr, "Async MFT error event");
            }
        }
        pendingNeedInput_ = false;
        if (key) setU32(codecApi_.Get(), CODECAPI_AVEncVideoForceKeyFrame, 1);
        requireHr(mft_->ProcessInput(inStreamId_, sample.Get(), 0), "ProcessInput (async)");

        // Wait until either output is ready or MFT asks for the next input (initial priming).
        for (;;) {
            ComPtr<IMFMediaEvent> evt;
            requireHr(events_->GetEvent(0, &evt), "GetEvent (wait output)");
            MediaEventType type = MEUnknown;
            requireHr(evt->GetType(&type), "GetEvent type");
            if (type == METransformHaveOutput) {
                drainOutput(callback);
                break;
            } else if (type == METransformNeedInput) {
                pendingNeedInput_ = true;
                break;
            } else if (type == MEError) {
                HRESULT errHr = E_FAIL;
                evt->GetStatus(&errHr);
                requireHr(errHr, "Async MFT error event");
            }
        }
    } else {
        if (key) setU32(codecApi_.Get(), CODECAPI_AVEncVideoForceKeyFrame, 1);
        requireHr(mft_->ProcessInput(inStreamId_, sample.Get(), 0), "ProcessInput (sync)");
        for (;;) {
            bool got = false;
            drainOutput([&](const EncodedPacket& p) {
                got = true;
                callback(p);
            });
            if (!got) break;
        }
    }
}

} // namespace tv
