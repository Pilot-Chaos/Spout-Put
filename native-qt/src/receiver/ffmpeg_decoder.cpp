#include "versus/receiver/video_decoder.h"

// D3D11 first: hwcontext_d3d11va.h includes d3d11.h, and pulling that inside `extern "C"` breaks the
// C++ comparison operators the header defines.
#include <d3d11.h>
#include <windows.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/pixdesc.h>
}

#include <cstring>
#include <string>
#include <utility>

// FFmpeg is loaded, never linked. The bundle lives in <bin>/ffmpeg/bin and must not reach PATH; an
// import-library link also fails at process start when that directory is absent, which is what the
// Task 4 measurement showed. Loading here turns a missing DLL into a named refusal instead.

namespace versus::receiver {

namespace {

struct FfmpegApi {
    HMODULE util = nullptr;
    HMODULE codec = nullptr;

    decltype(&avcodec_find_decoder_by_name) findDecoderByName = nullptr;
    decltype(&avcodec_get_hw_config) getHwConfig = nullptr;
    decltype(&avcodec_alloc_context3) allocContext = nullptr;
    decltype(&avcodec_open2) open = nullptr;
    decltype(&avcodec_send_packet) sendPacket = nullptr;
    decltype(&avcodec_receive_frame) receiveFrame = nullptr;
    decltype(&avcodec_free_context) freeContext = nullptr;
    decltype(&av_packet_alloc) packetAlloc = nullptr;
    decltype(&av_packet_free) packetFree = nullptr;
    decltype(&av_packet_unref) packetUnref = nullptr;
    decltype(&av_new_packet) newPacket = nullptr;
    decltype(&av_frame_alloc) frameAlloc = nullptr;
    decltype(&av_frame_free) frameFree = nullptr;
    decltype(&av_frame_unref) frameUnref = nullptr;
    decltype(&av_frame_move_ref) frameMoveRef = nullptr;
    decltype(&av_hwdevice_ctx_alloc) hwDeviceAlloc = nullptr;
    decltype(&av_hwdevice_ctx_init) hwDeviceInit = nullptr;
    decltype(&av_hwframe_ctx_alloc) hwFramesAlloc = nullptr;
    decltype(&av_hwframe_ctx_init) hwFramesInit = nullptr;
    decltype(&av_buffer_ref) bufferRef = nullptr;
    decltype(&av_buffer_unref) bufferUnref = nullptr;
    decltype(&av_get_pix_fmt_name) pixFmtName = nullptr;

    bool ready = false;
    std::string error;
};

std::wstring moduleDirectory()
{
    wchar_t module[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, module, MAX_PATH) == 0) {
        return {};
    }
    std::wstring path(module);
    const std::size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash + 1);
}

FfmpegApi &ffmpegApi()
{
    static FfmpegApi api = [] {
        FfmpegApi loaded;
        const std::wstring base = moduleDirectory();
        // The staged bundle, then the executable's own directory (a worker could stage them either
        // way), and nothing else: no PATH search, no system-wide FFmpeg.
        const std::wstring candidates[] = {base + L"ffmpeg\\bin\\", base};
        std::wstring bin;
        for (const std::wstring &candidate : candidates) {
            if (GetFileAttributesW((candidate + L"avcodec-62.dll").c_str()) !=
                INVALID_FILE_ATTRIBUTES) {
                bin = candidate;
                break;
            }
        }
        if (bin.empty()) {
            loaded.error = "avcodec-62.dll is not staged next to the executable";
            return loaded;
        }

        loaded.util = LoadLibraryExW((bin + L"avutil-60.dll").c_str(), nullptr,
                                     LOAD_WITH_ALTERED_SEARCH_PATH);
        loaded.codec = LoadLibraryExW((bin + L"avcodec-62.dll").c_str(), nullptr,
                                      LOAD_WITH_ALTERED_SEARCH_PATH);
        if (loaded.util == nullptr || loaded.codec == nullptr) {
            loaded.error = "the staged FFmpeg DLLs could not be loaded";
            return loaded;
        }

        bool bound = true;
        const auto bind = [&bound](HMODULE module, const char *name, auto &target) {
            target = reinterpret_cast<std::decay_t<decltype(target)>>(
                GetProcAddress(module, name));
            if (target == nullptr) {
                bound = false;
            }
        };
        bind(loaded.codec, "avcodec_find_decoder_by_name", loaded.findDecoderByName);
        bind(loaded.codec, "avcodec_get_hw_config", loaded.getHwConfig);
        bind(loaded.codec, "avcodec_alloc_context3", loaded.allocContext);
        bind(loaded.codec, "avcodec_open2", loaded.open);
        bind(loaded.codec, "avcodec_send_packet", loaded.sendPacket);
        bind(loaded.codec, "avcodec_receive_frame", loaded.receiveFrame);
        bind(loaded.codec, "avcodec_free_context", loaded.freeContext);
        bind(loaded.codec, "av_packet_alloc", loaded.packetAlloc);
        bind(loaded.codec, "av_packet_free", loaded.packetFree);
        bind(loaded.codec, "av_packet_unref", loaded.packetUnref);
        bind(loaded.codec, "av_new_packet", loaded.newPacket);
        bind(loaded.util, "av_frame_alloc", loaded.frameAlloc);
        bind(loaded.util, "av_frame_free", loaded.frameFree);
        bind(loaded.util, "av_frame_unref", loaded.frameUnref);
        bind(loaded.util, "av_frame_move_ref", loaded.frameMoveRef);
        bind(loaded.util, "av_hwdevice_ctx_alloc", loaded.hwDeviceAlloc);
        bind(loaded.util, "av_hwdevice_ctx_init", loaded.hwDeviceInit);
        bind(loaded.util, "av_hwframe_ctx_alloc", loaded.hwFramesAlloc);
        bind(loaded.util, "av_hwframe_ctx_init", loaded.hwFramesInit);
        bind(loaded.util, "av_buffer_ref", loaded.bufferRef);
        bind(loaded.util, "av_buffer_unref", loaded.bufferUnref);
        bind(loaded.util, "av_get_pix_fmt_name", loaded.pixFmtName);
        if (!bound) {
            loaded.error = "the staged FFmpeg DLLs are missing an entry point";
            return loaded;
        }
        loaded.ready = true;
        return loaded;
    }();
    return api;
}

const char *decoderNameFor(VideoCodec codec)
{
    switch (codec) {
    case VideoCodec::H264: return "h264";
    // Not libdav1d: avcodec_find_decoder() returns the software dav1d decoder for AV1, and only the
    // native "av1" decoder advertises D3D11VA. This is the trap the Task 6 plan calls out.
    case VideoCodec::H265: return "hevc";
    case VideoCodec::AV1: return "av1";
    }
    return "h264";
}

// Runs before the first decode: FFmpeg asks which pixel format to use for hardware frames.
enum AVPixelFormat pickD3d11Format(AVCodecContext *context, const enum AVPixelFormat *formats)
{
    for (const enum AVPixelFormat *format = formats; *format != AV_PIX_FMT_NONE; ++format) {
        if (*format == AV_PIX_FMT_D3D11) {
            return *format;
        }
    }
    (void)context;
    return formats[0];
}

class FfmpegDecoder final : public VideoDecoder {
  public:
    DecoderBackend backend() const override { return DecoderBackend::Ffmpeg; }
    std::string lastError() const override { return lastError_; }

    ~FfmpegDecoder() override
    {
        if (context_ != nullptr) {
            api_.freeContext(&context_);
        }
        if (framesRef_ != nullptr) {
            api_.bufferUnref(&framesRef_);
        }
        if (deviceRef_ != nullptr) {
            api_.bufferUnref(&deviceRef_);
        }
        if (packet_ != nullptr) {
            api_.packetFree(&packet_);
        }
        if (frame_ != nullptr) {
            api_.frameFree(&frame_);
        }
    }

    bool init(ID3D11Device *device, VideoCodec codec, int width, int height) override
    {
        api_ = ffmpegApi();
        if (!api_.ready) {
            lastError_ = api_.error;
            return false;
        }
        if (device == nullptr) {
            lastError_ = "no D3D11 device to decode on";
            return false;
        }
        (void)width;
        (void)height;

        const AVCodec *decoder = api_.findDecoderByName(decoderNameFor(codec));
        if (decoder == nullptr) {
            lastError_ = std::string("the staged FFmpeg has no ") + decoderNameFor(codec) +
                         " decoder";
            return false;
        }
        bool d3d11 = false;
        for (int index = 0;; ++index) {
            const AVCodecHWConfig *config = api_.getHwConfig(decoder, index);
            if (config == nullptr) {
                break;
            }
            if ((config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) &&
                config->device_type == AV_HWDEVICE_TYPE_D3D11VA &&
                config->pix_fmt == AV_PIX_FMT_D3D11) {
                d3d11 = true;
                break;
            }
        }
        if (!d3d11) {
            lastError_ = std::string(decoder->name) + " does not advertise D3D11VA";
            return false;
        }

        deviceRef_ = api_.hwDeviceAlloc(AV_HWDEVICE_TYPE_D3D11VA);
        if (deviceRef_ == nullptr) {
            lastError_ = "av_hwdevice_ctx_alloc failed for D3D11VA";
            return false;
        }
        {
            // hwDeviceRef->data is the AVHWDeviceContext; its hwctx member is the D3D11 struct.
            auto *hwDevice = reinterpret_cast<AVHWDeviceContext *>(deviceRef_->data);
            auto *hwctx = reinterpret_cast<AVD3D11VADeviceContext *>(hwDevice->hwctx);
            device->AddRef();  // ownership moves to the hardware device context
            hwctx->device = device;
            if (api_.hwDeviceInit(deviceRef_) < 0) {
                lastError_ = "av_hwdevice_ctx_init failed for the provided device";
                return false;
            }
        }

        context_ = api_.allocContext(decoder);
        if (context_ == nullptr) {
            lastError_ = "avcodec_alloc_context3 failed";
            return false;
        }
        context_->get_format = pickD3d11Format;
        context_->hw_device_ctx = api_.bufferRef(deviceRef_);
        // An explicit frame pool: the HEVC hardware decoder will not derive one from the SPS on its
        // own (measured: d3d11va_decode_init fails without it, H.264 tolerates its absence). The
        // pool is one array texture, which is what D3D11VA decoding requires.
        framesRef_ = api_.hwFramesAlloc(deviceRef_);
        if (framesRef_ != nullptr) {
            auto *frames = reinterpret_cast<AVHWFramesContext *>(framesRef_->data);
            frames->format = AV_PIX_FMT_D3D11;
            frames->sw_format = AV_PIX_FMT_NV12;
            frames->width = width > 0 ? width : 1920;
            frames->height = height > 0 ? height : 1080;
            auto *d3dFrames = reinterpret_cast<AVD3D11VAFramesContext *>(frames->hwctx);
            if (d3dFrames != nullptr) {
                d3dFrames->BindFlags |= D3D11_BIND_DECODER;
            }
            if (api_.hwFramesInit(framesRef_) == 0) {
                context_->hw_frames_ctx = api_.bufferRef(framesRef_);
            } else {
                api_.bufferUnref(&framesRef_);
            }
        }
        context_->pkt_timebase = AVRational{1, 1000000};  // packet timestamps are microseconds
        if (api_.open(context_, decoder, nullptr) < 0) {
            lastError_ = std::string("avcodec_open2 failed for ") + decoder->name;
            return false;
        }

        packet_ = api_.packetAlloc();
        frame_ = api_.frameAlloc();
        if (packet_ == nullptr || frame_ == nullptr) {
            lastError_ = "FFmpeg packet or frame allocation failed";
            return false;
        }
        return true;
    }

    bool decode(const std::uint8_t *data, std::size_t size, std::int64_t ptsUs) override
    {
        if (context_ == nullptr || packet_ == nullptr || data == nullptr || size == 0) {
            return false;
        }
        if (api_.newPacket(packet_, static_cast<int>(size)) < 0) {
            return false;
        }
        std::memcpy(packet_->data, data, size);
        packet_->pts = ptsUs;
        const int sent = api_.sendPacket(context_, packet_);
        api_.packetUnref(packet_);
        // EAGAIN means the decoder still holds output; take() drains it.
        if (sent < 0 && sent != AVERROR(EAGAIN)) {
            lastError_ = "avcodec_send_packet failed (" + std::to_string(sent) +
                         "), usually because this platform cannot create the hardware decoder";
            return false;
        }
        return true;
    }

    std::optional<DecodedFrame> take() override
    {
        if (context_ == nullptr || frame_ == nullptr) {
            return std::nullopt;
        }
        const int received = api_.receiveFrame(context_, frame_);
        if (received < 0) {
            if (received != AVERROR(EAGAIN) && received != AVERROR_EOF) {
                lastError_ = "avcodec_receive_frame failed (" + std::to_string(received) + ")";
            }
            return std::nullopt;
        }
        if (frame_->format != AV_PIX_FMT_D3D11) {
            // Software output would mean a CPU decode; refuse rather than copy the frame back.
            lastError_ = "the decoder produced a software frame, not a D3D11 texture";
            api_.frameUnref(frame_);
            return std::nullopt;
        }

        auto *texture = reinterpret_cast<ID3D11Texture2D *>(frame_->data[0]);
        const auto slice = static_cast<int>(reinterpret_cast<std::intptr_t>(frame_->data[1]));
        D3D11_TEXTURE2D_DESC description{};
        texture->GetDesc(&description);

        DecodedFrame decoded;
        decoded.texture = texture;
        decoded.arraySlice = slice;
        decoded.width = static_cast<int>(description.Width);
        decoded.height = static_cast<int>(description.Height);
        decoded.format = description.Format;
        decoded.ptsUs = frame_->pts == AV_NOPTS_VALUE ? 0 : frame_->pts;

        // Hold the AVFrame (and through it the texture reference) for as long as the caller needs it.
        AVFrame *held = api_.frameAlloc();
        if (held != nullptr) {
            api_.frameMoveRef(held, frame_);
            // The deleter must not capture `this`: a frame may outlive the decoder that produced it,
            // and the decoder's api_ member dies with it. ffmpegApi() is a function-local static, so
            // its frameFree pointer stays valid for the whole process.
            const auto freeFrame = ffmpegApi().frameFree;
            decoded.owner = std::shared_ptr<void>(held, [freeFrame](void *raw) {
                auto *frame = static_cast<AVFrame *>(raw);
                freeFrame(&frame);
            });
        } else {
            api_.frameUnref(frame_);
        }
        return decoded;
    }

  private:
    FfmpegApi api_;
    AVBufferRef *deviceRef_ = nullptr;
    AVBufferRef *framesRef_ = nullptr;
    AVCodecContext *context_ = nullptr;
    AVPacket *packet_ = nullptr;
    AVFrame *frame_ = nullptr;
    std::string lastError_;
};

}  // namespace

bool ffmpegDecoderAvailable(VideoCodec codec, std::string *reason)
{
    FfmpegApi &api = ffmpegApi();
    if (!api.ready) {
        if (reason != nullptr) {
            *reason = api.error;
        }
        return false;
    }
    const AVCodec *decoder = api.findDecoderByName(decoderNameFor(codec));
    if (decoder == nullptr) {
        if (reason != nullptr) {
            *reason = std::string("the staged FFmpeg has no ") + decoderNameFor(codec) + " decoder";
        }
        return false;
    }
    for (int index = 0;; ++index) {
        const AVCodecHWConfig *config = api.getHwConfig(decoder, index);
        if (config == nullptr) {
            break;
        }
        if ((config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) &&
            config->device_type == AV_HWDEVICE_TYPE_D3D11VA && config->pix_fmt == AV_PIX_FMT_D3D11) {
            if (reason != nullptr) {
                reason->clear();
            }
            return true;
        }
    }
    if (reason != nullptr) {
        *reason = std::string(decoder->name) + " does not advertise D3D11VA";
    }
    return false;
}

std::unique_ptr<VideoDecoder> makeFfmpegDecoder()
{
    return std::make_unique<FfmpegDecoder>();
}

}  // namespace versus::receiver
