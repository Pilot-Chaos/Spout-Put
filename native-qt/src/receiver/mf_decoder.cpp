#include "versus/receiver/video_decoder.h"

#include <d3d11.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <utility>

namespace versus::receiver {

namespace {

using Microsoft::WRL::ComPtr;

// One process-wide Media Foundation runtime.
//
// It must outlive every MFT and every decoder, not just the probe that happened to start it: a local
// runtime shut MF down as soon as MFTEnumEx returned, so the decoder activated its transform (and
// decoded) against a stopped platform. A function-local static is created on first use and destroyed
// at process exit, after the decoders that live in the worker's members and locals.
class MfRuntime {
  public:
    MfRuntime()
    {
        started_ = SUCCEEDED(MFStartup(MF_VERSION));
    }
    ~MfRuntime()
    {
        if (started_) {
            MFShutdown();
        }
    }
    MfRuntime(const MfRuntime &) = delete;
    MfRuntime &operator=(const MfRuntime &) = delete;
    bool started() const { return started_; }

  private:
    bool started_ = false;
};

MfRuntime &mfRuntime()
{
    static MfRuntime runtime;
    return runtime;
}

// HRESULTs are logged in hex: the symbolic names are not available at run time, and a support report
// with 0x80004005 in it is worth more than "failed".
std::string hexHr(HRESULT hr)
{
    char text[16]{};
    std::snprintf(text, sizeof(text), "%08lX", static_cast<unsigned long>(hr));
    return text;
}

GUID subtypeFor(VideoCodec codec){
    switch (codec) {
    case VideoCodec::H264: return MFVideoFormat_H264;
    case VideoCodec::H265: return MFVideoFormat_HEVC;
    case VideoCodec::AV1: return MFVideoFormat_AV1;
    }
    return MFVideoFormat_H264;
}

// The first decoder MFT for this codec that advertises MF_SA_D3D11_AWARE. A software MFT is skipped
// rather than used: the whole receive path is GPU-resident, so a CPU decoder would copy twice per
// frame. `reason` names the outcome for the fallback to report.
ComPtr<IMFActivate> findD3d11AwareDecoder(VideoCodec codec, std::string *reason)
{
    if (!mfRuntime().started()) {
        if (reason != nullptr) {
            *reason = "MFStartup failed";
        }
        return nullptr;
    }

    MFT_REGISTER_TYPE_INFO input{MFMediaType_Video, subtypeFor(codec)};
    // SYNCMFT only: a synchronous transform is driven by ProcessInput/ProcessOutput, and an
    // asynchronous one would need an event pump this backend does not have. HARDWARE is not a
    // filter by itself (it also returns software MFTs), so D3D11-awareness decides.
    const UINT32 flags = MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER;
    IMFActivate **activates = nullptr;
    UINT32 count = 0;
    const HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, flags, &input, nullptr, &activates,
                                 &count);
    if (FAILED(hr)) {
        if (reason != nullptr) {
            *reason = "MFTEnumEx failed for " + std::string(videoCodecName(codec));
        }
        return nullptr;
    }

    ComPtr<IMFActivate> chosen;
    for (UINT32 i = 0; i < count; ++i) {
        UINT32 aware = 0;
        activates[i]->GetUINT32(MF_SA_D3D11_AWARE, &aware);
        std::string why;
        if (mfMftIsAcceptable(aware != 0, &why)) {
            chosen = activates[i];
            break;
        }
    }
    for (UINT32 i = 0; i < count; ++i) {
        activates[i]->Release();
    }
    if (activates != nullptr) {
        CoTaskMemFree(static_cast<void *>(activates));
    }

    if (chosen) {
        if (reason != nullptr) {
            reason->clear();
        }
        return chosen;
    }
    if (reason != nullptr) {
        if (count == 0) {
            *reason = "no " + std::string(videoCodecName(codec)) + " decoder MFT is registered";
        } else {
            *reason = "no D3D11-aware " + std::string(videoCodecName(codec)) +
                      " decoder MFT (the registered ones are software-only)";
        }
    }
    return nullptr;
}

class MfDecoder final : public VideoDecoder {
  public:
    DecoderBackend backend() const override { return DecoderBackend::MediaFoundation; }
    std::string lastError() const override { return lastError_; }

    ~MfDecoder() override
    {
        if (transform_) {
            transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            transform_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
            transform_.Reset();
        }
        if (activate_) {
            activate_->ShutdownObject();
        }
        if (manager_) {
            manager_.Reset();
        }
    }

    bool init(ID3D11Device *device, VideoCodec codec, int width, int height) override
    {
        if (device == nullptr) {
            return false;
        }
        codec_ = codec;
        width_ = width;
        height_ = height;

        activate_ = findD3d11AwareDecoder(codec, &lastError_);
        if (!activate_) {
            return false;
        }
        if (FAILED(activate_->ActivateObject(IID_PPV_ARGS(&transform_))) || !transform_) {
            lastError_ = "ActivateObject failed for the decoder MFT";
            return false;
        }

        UINT32 token = 0;
        if (FAILED(MFCreateDXGIDeviceManager(&token, &manager_)) || !manager_) {
            lastError_ = "MFCreateDXGIDeviceManager failed";
            return false;
        }
        if (FAILED(manager_->ResetDevice(device, token))) {
            lastError_ = "IMF DXGI device manager could not take the device";
            return false;
        }
        // This is the message that makes the MFT decode into DXGI surfaces. Without it the MFT
        // decodes into system memory and the texture never appears.
        if (FAILED(transform_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                              reinterpret_cast<ULONG_PTR>(manager_.Get())))) {
            lastError_ = "the decoder MFT refused the D3D11 device manager";
            return false;
        }

        ComPtr<IMFMediaType> input;
        if (FAILED(MFCreateMediaType(&input))) {
            return false;
        }
        input->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        input->SetGUID(MF_MT_SUBTYPE, subtypeFor(codec));
        if (FAILED(transform_->SetInputType(0, input.Get(), 0))) {
            lastError_ = "the decoder MFT rejected the compressed input type";
            return false;
        }

        ComPtr<IMFMediaType> output;
        if (FAILED(MFCreateMediaType(&output))) {
            return false;
        }
        output->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        output->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        MFSetAttributeSize(output.Get(), MF_MT_FRAME_SIZE, UINT32(width), UINT32(height));
        output->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        if (FAILED(transform_->SetOutputType(0, output.Get(), 0))) {
            // The MFT chooses the surface format for its decoder profile; take what it offers.
            ComPtr<IMFMediaType> available;
            if (SUCCEEDED(transform_->GetOutputAvailableType(0, 0, &available)) && available) {
                if (FAILED(transform_->SetOutputType(0, available.Get(), 0))) {
                    lastError_ = "the decoder MFT rejected its own output type";
                    return false;
                }
            } else {
                lastError_ = "the decoder MFT offers no output type";
                return false;
            }
        }

        transform_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        return true;
    }

    bool decode(const std::uint8_t *data, std::size_t size, std::int64_t ptsUs) override
    {
        if (!transform_ || data == nullptr || size == 0) {
            return false;
        }
        ComPtr<IMFSample> sample;
        if (FAILED(MFCreateSample(&sample))) {
            return false;
        }
        ComPtr<IMFMediaBuffer> buffer;
        if (FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(size), &buffer))) {
            return false;
        }
        BYTE *target = nullptr;
        if (FAILED(buffer->Lock(&target, nullptr, nullptr))) {
            return false;
        }
        std::memcpy(target, data, size);
        buffer->Unlock();
        buffer->SetCurrentLength(static_cast<DWORD>(size));
        sample->AddBuffer(buffer.Get());
        sample->SetSampleTime(ptsUs * 10);  // 100 ns units
        const HRESULT hr = transform_->ProcessInput(0, sample.Get(), 0);
        // MF_E_NOTACCEPTING means the decoder still holds output; take() drains it.
        return SUCCEEDED(hr) || hr == MF_E_NOTACCEPTING;
    }

    std::optional<DecodedFrame> take() override
    {
        if (!transform_) {
            return std::nullopt;
        }
        MFT_OUTPUT_STREAM_INFO info{};
        if (FAILED(transform_->GetOutputStreamInfo(0, &info))) {
            return std::nullopt;
        }

        MFT_OUTPUT_DATA_BUFFER output{};
        output.dwStreamID = 0;
        ComPtr<IMFSample> sample;
        const bool providesSamples = (info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;
        if (!providesSamples) {
            if (FAILED(MFCreateSample(&sample))) {
                return std::nullopt;
            }
            ComPtr<IMFMediaBuffer> buffer;
            if (FAILED(MFCreateMemoryBuffer(info.cbSize, &buffer))) {
                return std::nullopt;
            }
            sample->AddBuffer(buffer.Get());
            output.pSample = sample.Get();
        }

        DWORD status = 0;
        const HRESULT hr = transform_->ProcessOutput(0, 1, &output, &status);
        if (output.pEvents) {
            output.pEvents->Release();
        }
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            ComPtr<IMFMediaType> available;
            if (SUCCEEDED(transform_->GetOutputAvailableType(0, 0, &available)) && available) {
                transform_->SetOutputType(0, available.Get(), 0);
            }
            return std::nullopt;
        }
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            // Not an error: the decoder wants another access unit. This is the one quiet path.
            return std::nullopt;
        }
        if (FAILED(hr)) {
            // A real failure must not look like "needs more input" forever.
            lastError_ = "ProcessOutput failed (hr=0x" + hexHr(hr) + ")";
            return std::nullopt;
        }

        ComPtr<IMFSample> produced = output.pSample;
        if (!produced) {
            lastError_ = "ProcessOutput succeeded without a sample";
            return std::nullopt;
        }
        ComPtr<IMFMediaBuffer> buffer;
        if (FAILED(produced->GetBufferByIndex(0, &buffer))) {
            lastError_ = "the decoded sample has no buffer";
            produced.Reset();
            return std::nullopt;
        }
        ComPtr<IMFDXGIBuffer> dxgi;
        if (FAILED(buffer.As(&dxgi))) {
            lastError_ = "the decoded sample is not a DXGI buffer (software decode?)";
            produced.Reset();
            return std::nullopt;
        }
        ComPtr<ID3D11Texture2D> texture;
        UINT slice = 0;
        if (FAILED(dxgi->GetResource(IID_PPV_ARGS(&texture))) || !texture) {
            lastError_ = "the DXGI buffer has no ID3D11Texture2D";
            produced.Reset();
            return std::nullopt;
        }
        dxgi->GetSubresourceIndex(&slice);

        D3D11_TEXTURE2D_DESC description{};
        texture->GetDesc(&description);

        DecodedFrame frame;
        LONGLONG timestamp = 0;
        produced->GetSampleTime(&timestamp);
        frame.ptsUs = timestamp / 10;
        // The caller borrows the texture; holding the sample keeps the DXGI surface alive.
        frame.texture = texture.Get();
        frame.arraySlice = static_cast<int>(slice);
        frame.width = static_cast<int>(description.Width);
        frame.height = static_cast<int>(description.Height);
        frame.format = description.Format;
        auto keepAlive = std::make_shared<ComPtr<IMFSample>>(std::move(produced));
        frame.owner = std::shared_ptr<void>(keepAlive, keepAlive.get());
        return frame;
    }

  private:
    ComPtr<IMFActivate> activate_;
    ComPtr<IMFTransform> transform_;
    ComPtr<IMFDXGIDeviceManager> manager_;
    VideoCodec codec_ = VideoCodec::H264;
    int width_ = 0;
    int height_ = 0;
    std::string lastError_;
};

}  // namespace

bool mfMftIsAcceptable(bool d3d11Aware, std::string *reason)
{
    if (d3d11Aware) {
        if (reason != nullptr) {
            reason->clear();
        }
        return true;
    }
    if (reason != nullptr) {
        *reason = "the decoder MFT is not D3D11-aware: software decode only";
    }
    return false;
}

bool mfDecoderAvailable(VideoCodec codec, std::string *reason)
{
    return findD3d11AwareDecoder(codec, reason) != nullptr;
}

std::unique_ptr<VideoDecoder> makeMfDecoder() { return std::make_unique<MfDecoder>(); }

}  // namespace versus::receiver
