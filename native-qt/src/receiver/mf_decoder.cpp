#include "versus/receiver/video_decoder.h"

#include <d3d11.h>
#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <strmif.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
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
// The four output subtypes that actually turn up, named for a failure message. Anything else prints its
// GUID pieces so an unexpected MFT is still diagnosable.
std::string formatName(const GUID &subtype)
{
    if (subtype == MFVideoFormat_NV12) {
        return "NV12";
    }
    if (subtype == MFVideoFormat_P010) {
        return "P010";
    }
    if (subtype == MFVideoFormat_IYUV) {
        return "IYUV";
    }
    if (subtype == MFVideoFormat_YV12) {
        return "YV12";
    }
    if (subtype == MFVideoFormat_YUY2) {
        return "YUY2";
    }
    char buffer[64]{};
    std::snprintf(buffer, sizeof(buffer), "%08lX-%04hX-%04hX", static_cast<unsigned long>(subtype.Data1),
                  subtype.Data2, subtype.Data3);
    return buffer;
}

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

// The first decoder MFT for this codec that advertises MF_SA_D3D11_AWARE on its IMFActivate.
// Built-in sync MFTs omit MF_SA_D3D11_AWARE prior to activation and decode into textures without
// D3D11_BIND_SHADER_RESOURCE (forcing GPU staging copies), so keeping enumeration activation-free
// preserves the zero-copy FFmpeg D3D11VA path while still honoring vendor MFTs that advertise it.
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
            lastError_ = "no D3D11 device to decode on";
            return false;
        }
        codec_ = codec;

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

        // Request low-latency decode so built-in MFTs (such as Microsoft's H.264 Decoder MFT)
        // deliver live WebRTC frames immediately instead of holding an initial reorder buffer.
        {
            ComPtr<IMFAttributes> attributes;
            if (SUCCEEDED(transform_->GetAttributes(&attributes)) && attributes) {
                attributes->SetUINT32(MF_LOW_LATENCY, TRUE);
            }
            ComPtr<ICodecAPI> codecApi;
            if (SUCCEEDED(transform_.As(&codecApi)) && codecApi) {
                VARIANT lowLatency{};
                VariantInit(&lowLatency);
                lowLatency.vt = VT_BOOL;
                lowLatency.boolVal = VARIANT_TRUE;
                (void)codecApi->SetValue(&CODECAPI_AVLowLatencyMode, &lowLatency);
                VariantClear(&lowLatency);
            }
        }

        ComPtr<IMFMediaType> input;
        if (FAILED(MFCreateMediaType(&input))) {
            lastError_ = "MFCreateMediaType failed for the compressed input type";
            return false;
        }
        input->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        input->SetGUID(MF_MT_SUBTYPE, subtypeFor(codec));
        if (FAILED(transform_->SetInputType(0, input.Get(), 0))) {
            lastError_ = "the decoder MFT rejected the compressed input type";
            return false;
        }

        // An unknown stream size (0,0 from an unannounced publisher) has no valid MF_MT_FRAME_SIZE:
        // setting 0x0 makes SetOutputType reject the type. With a hint, try that exact NV12 type
        // first; otherwise (or when the hint is refused) selectBestOutputType() picks from the
        // types the MFT actually offers.
        bool outputConfigured = false;
        if (width > 0 && height > 0) {
            ComPtr<IMFMediaType> output;
            if (FAILED(MFCreateMediaType(&output))) {
                lastError_ = "MFCreateMediaType failed for the output type";
                return false;
            }
            output->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            output->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
            MFSetAttributeSize(output.Get(), MF_MT_FRAME_SIZE, UINT32(width), UINT32(height));
            output->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            outputConfigured = SUCCEEDED(transform_->SetOutputType(0, output.Get(), 0));
        }
        if (!outputConfigured && !selectBestOutputType()) {
            // selectBestOutputType() already named what it saw in lastError_.
            return false;
        }

        transform_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        pending_.clear();
        lastError_.clear();
        return true;
    }

    std::size_t retainedInputs() const override { return pending_.size(); }

    void refuseInputForTesting(int times) override { refusalsRemaining_ = times; }

    bool decode(const std::uint8_t *data, std::size_t size, std::int64_t ptsUs) override
    {
        if (!transform_ || data == nullptr || size == 0) {
            return false;
        }
        ComPtr<IMFSample> sample;
        HRESULT hr = MFCreateSample(&sample);
        if (FAILED(hr)) {
            lastError_ = "MFCreateSample failed (hr=0x" + hexHr(hr) + ")";
            return false;
        }
        ComPtr<IMFMediaBuffer> buffer;
        hr = MFCreateMemoryBuffer(static_cast<DWORD>(size), &buffer);
        if (FAILED(hr)) {
            lastError_ = "MFCreateMemoryBuffer failed (hr=0x" + hexHr(hr) + ")";
            return false;
        }
        BYTE *target = nullptr;
        hr = buffer->Lock(&target, nullptr, nullptr);
        if (FAILED(hr)) {
            lastError_ = "IMFMediaBuffer::Lock failed (hr=0x" + hexHr(hr) + ")";
            return false;
        }
        std::memcpy(target, data, size);
        buffer->Unlock();
        buffer->SetCurrentLength(static_cast<DWORD>(size));
        sample->AddBuffer(buffer.Get());
        sample->SetSampleTime(ptsUs * 10);  // 100 ns units
        // Bound the retained queue: an MFT that never accepts again must cost frames, not memory
        // (review t1 M4). The oldest retained unit makes room for the newest.
        if (pending_.size() >= kMaxRetainedInputs) {
            pending_.pop_front();
        }
        pending_.push_back(std::move(sample));
        if (!drainPending()) {
            return false;
        }
        lastError_.clear();
        return true;
    }

    std::optional<DecodedFrame> take() override
    {
        if (!transform_) {
            return std::nullopt;
        }
        for (int pass = 0; pass < 2; ++pass) {
            MFT_OUTPUT_STREAM_INFO info{};
            if (FAILED(transform_->GetOutputStreamInfo(0, &info))) {
                return std::nullopt;
            }

            MFT_OUTPUT_DATA_BUFFER output{};
            output.dwStreamID = 0;
            ComPtr<IMFSample> sample;
            bool providesSamples = (info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;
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
            HRESULT hr = transform_->ProcessOutput(0, 1, &output, &status);
            if (output.pEvents) {
                output.pEvents->Release();
                output.pEvents = nullptr;
            }
            output.dwStatus = 0;
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                if (providesSamples && output.pSample != nullptr) {
                    output.pSample->Release();
                    output.pSample = nullptr;
                }
                // The MFT renegotiated mid-stream (a resolution change, or the first output after an
                // input type change). Re-select a usable output type, re-query buffer sizing, and
                // drain once so the waiting frame is not silently dropped.
                if (!selectBestOutputType()) {
                    return std::nullopt;  // lastError_ names what the MFT offered
                }
                info = {};
                if (FAILED(transform_->GetOutputStreamInfo(0, &info))) {
                    return std::nullopt;
                }
                output = {};
                output.dwStreamID = 0;
                sample.Reset();
                providesSamples = (info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;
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
                status = 0;
                const HRESULT retry = transform_->ProcessOutput(0, 1, &output, &status);
                if (output.pEvents) {
                    output.pEvents->Release();
                    output.pEvents = nullptr;
                }
                output.dwStatus = 0;
                if (retry == MF_E_TRANSFORM_STREAM_CHANGE) {
                    return std::nullopt;
                }
                if (retry != MF_E_TRANSFORM_NEED_MORE_INPUT && FAILED(retry)) {
                    lastError_ =
                        "ProcessOutput after a stream change failed (hr=0x" + hexHr(retry) + ")";
                    return std::nullopt;
                }
                hr = retry;
            }
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                if (!pending_.empty()) {
                    const std::size_t before = pending_.size();
                    if (!drainPending()) {
                        return std::nullopt;
                    }
                    if (pending_.size() < before) {
                        continue;
                    }
                }
                // Not an error: the decoder wants another access unit. This is the one quiet path.
                return std::nullopt;
            }
            if (FAILED(hr)) {
                // A real failure must not look like "needs more input" forever.
                lastError_ = "ProcessOutput failed (hr=0x" + hexHr(hr) + ")";
                return std::nullopt;
            }

            ComPtr<IMFSample> produced;
            if (providesSamples) {
                produced.Attach(output.pSample);
                output.pSample = nullptr;
            } else {
                produced = sample;
            }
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
            readVisibleSize(frame.width, frame.height, frame);
            frame.format = description.Format;
            auto keepAlive = std::make_shared<ComPtr<IMFSample>>(std::move(produced));
            frame.owner = std::shared_ptr<void>(keepAlive, keepAlive.get());
            lastError_.clear();
            // Taking a frame frees capacity in the MFT: offer any retained input now.
            (void)drainPending();
            return frame;
        }
        return std::nullopt;
    }

  private:
    // Picks the first output type whose subtype this decoder can hand to the compositor, preferring NV12
    // and then P010. Index 0 is NOT trusted: many decoder MFTs list IYUV, YV12 or YUY2 first, which
    // would decode fine and then fail in the unpacker. Every failure sets lastError_ naming what was
    // offered, because "MF returned false" is not a diagnosis.
  public:
    // The test seam: no enumeration, no device manager, just the transform and the output-type
    // choice that every real init() also runs.
    void initWithTransform(IMFTransform *transform, VideoCodec codec)
    {
        transform_ = transform;
        codec_ = codec;
        selectBestOutputType();
    }

    bool selectBestOutputType()
    {
        if (!transform_) {
            lastError_ = "no decoder MFT to select an output type on";
            return false;
        }
        const GUID preferred[] = {MFVideoFormat_NV12, MFVideoFormat_P010};
        std::vector<GUID> offered;
        for (DWORD index = 0;; ++index) {
            ComPtr<IMFMediaType> available;
            const HRESULT hr = transform_->GetOutputAvailableType(0, index, &available);
            if (hr == MF_E_NO_MORE_TYPES || FAILED(hr) || !available) {
                break;
            }
            GUID subtype = GUID_NULL;
            available->GetGUID(MF_MT_SUBTYPE, &subtype);
            offered.push_back(subtype);
            for (const GUID &candidate : preferred) {
                if (subtype != candidate) {
                    continue;
                }
                if (SUCCEEDED(transform_->SetOutputType(0, available.Get(), 0))) {
                    return true;
                }
            }
        }
        std::string named;
        for (const GUID &subtype : offered) {
            if (!named.empty()) {
                named += ", ";
            }
            named += formatName(subtype);
        }
        lastError_ = offered.empty()
                         ? "the decoder MFT offers no output type"
                         : "no NV12 or P010 output type offered (saw: " + named + ")";
        return false;
    }

    // Reads the visible picture size off the selected output type. MF_MT_MINIMUM_DISPLAY_APERTURE is the
    // conformance crop when the MFT carries one; MF_MT_FRAME_SIZE is the coded size. Reporting the coded
    // size as the picture is what made 1080x1920 render as 1088 rows of content.
    void readVisibleSize(int codedWidth, int codedHeight, DecodedFrame &frame) const
    {
        frame.visibleWidth = codedWidth;
        frame.visibleHeight = codedHeight;
        if (!transform_) {
            return;
        }
        ComPtr<IMFMediaType> active;
        if (FAILED(transform_->GetOutputCurrentType(0, &active)) || !active) {
            return;
        }
        UINT32 frameWidth = 0;
        UINT32 frameHeight = 0;
        if (SUCCEEDED(MFGetAttributeSize(active.Get(), MF_MT_FRAME_SIZE, &frameWidth, &frameHeight)) &&
            frameWidth > 0 && frameHeight > 0) {
            frame.visibleWidth = static_cast<int>(frameWidth);
            frame.visibleHeight = static_cast<int>(frameHeight);
        }
        MFVideoArea area{};
        if (SUCCEEDED(active->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE,
                                      reinterpret_cast<UINT8 *>(&area), sizeof(area), nullptr)) &&
            area.Area.cx > 0 && area.Area.cy > 0) {
            frame.cropLeft = std::max(0, static_cast<int>(area.OffsetX.value));
            frame.cropTop = std::max(0, static_cast<int>(area.OffsetY.value));
            frame.visibleWidth = static_cast<int>(area.Area.cx);
            frame.visibleHeight = static_cast<int>(area.Area.cy);
        }
    }

    bool drainPending()
    {
        while (!pending_.empty()) {
            if (refusalsRemaining_ > 0) {
                --refusalsRemaining_;
                return true;  // test seam: mirror MF_E_NOTACCEPTING
            }
            const HRESULT hr = transform_->ProcessInput(0, pending_.front().Get(), 0);
            if (SUCCEEDED(hr)) {
                pending_.pop_front();
                continue;
            }
            if (hr == MF_E_NOTACCEPTING) {
                return true;  // retained, not dropped: take() retries once capacity frees
            }
            lastError_ = "ProcessInput failed (hr=0x" + hexHr(hr) + ")";
            pending_.pop_front();
            return false;
        }
        return true;
    }

    ComPtr<IMFActivate> activate_;
    ComPtr<IMFTransform> transform_;
    ComPtr<IMFDXGIDeviceManager> manager_;
    std::deque<ComPtr<IMFSample>> pending_;
    int refusalsRemaining_ = 0;
    VideoCodec codec_ = VideoCodec::H264;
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

std::unique_ptr<VideoDecoder> makeMfDecoderWithTransform(IMFTransform *transform,
                                                        VideoCodec codec)
{
    auto decoder = std::make_unique<MfDecoder>();
    decoder->initWithTransform(transform, codec);
    return decoder;
}

}  // namespace versus::receiver
