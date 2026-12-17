#include "versus/receiver/video_decoder.h"

// D3D11 first: hwcontext_d3d11va.h includes d3d11.h, and pulling that inside `extern "C"` breaks the
// C++ comparison operators the header defines.
#include <d3d11.h>
#include <windows.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/version.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/pixdesc.h>
#include <libavutil/version.h>
}

#include <algorithm>
#include <cstring>
#include <deque>
#include <optional>
#include <string>
#include <utility>
#include <vector>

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
    decltype(&avcodec_get_hw_frames_parameters) getHwFramesParameters = nullptr;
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
    decltype(&av_strerror) strError = nullptr;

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
        // The bundle may carry any FFmpeg major; follow the headers this decoder was built against
        // instead of pinning one DLL name, or a valid bundle would be refused as missing.
        const std::wstring codecDll =
            L"avcodec-" + std::to_wstring(LIBAVCODEC_VERSION_MAJOR) + L".dll";
        const std::wstring utilDll =
            L"avutil-" + std::to_wstring(LIBAVUTIL_VERSION_MAJOR) + L".dll";
        const std::wstring candidates[] = {base + L"ffmpeg\\bin\\", base};
        std::wstring bin;
        for (const std::wstring &candidate : candidates) {
            if (GetFileAttributesW((candidate + codecDll).c_str()) !=
                INVALID_FILE_ATTRIBUTES) {
                bin = candidate;
                break;
            }
        }
        if (bin.empty()) {
            loaded.error = "avcodec-" + std::to_string(LIBAVCODEC_VERSION_MAJOR) +
                           ".dll is not staged next to the executable";
            return loaded;
        }

        loaded.util = LoadLibraryExW((bin + utilDll).c_str(), nullptr,
                                     LOAD_WITH_ALTERED_SEARCH_PATH);
        loaded.codec = LoadLibraryExW((bin + codecDll).c_str(), nullptr,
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
        loaded.getHwFramesParameters = reinterpret_cast<decltype(loaded.getHwFramesParameters)>(
            GetProcAddress(loaded.codec, "avcodec_get_hw_frames_parameters"));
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
        loaded.strError =
            reinterpret_cast<decltype(loaded.strError)>(GetProcAddress(loaded.util, "av_strerror"));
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
// Attach a pool with D3D11_BIND_SHADER_RESOURCE via avcodec_get_hw_frames_parameters so the
// decoded slices can be unpacked in place without a staging copy (falling back cleanly to
// D3D11_BIND_DECODER-only on drivers like AMD that reject combined bind flags). Refuses software
// formats so CPU decode failures surface immediately instead of stalling until the timeout.
std::string formatAvError(const FfmpegApi &api, int code)
{
    if (api.strError != nullptr) {
        char buf[AV_ERROR_MAX_STRING_SIZE]{};
        if (api.strError(code, buf, sizeof(buf)) == 0 && buf[0] != '\0') {
            return std::to_string(code) + " (" + buf + ")";
        }
    }
    return std::to_string(code);
}

AVBufferRef *allocateD3d11Frames(FfmpegApi &api, AVBufferRef *deviceRef,
                                 enum AVPixelFormat swFormat, int width, int height)
{
    if (deviceRef == nullptr) {
        return nullptr;
    }
    const UINT bindAttempts[] = {
        D3D11_BIND_DECODER | D3D11_BIND_SHADER_RESOURCE,
        D3D11_BIND_DECODER,
    };
    for (UINT bindFlags : bindAttempts) {
        AVBufferRef *ref = api.hwFramesAlloc(deviceRef);
        if (ref == nullptr) {
            return nullptr;
        }
        auto *frames = reinterpret_cast<AVHWFramesContext *>(ref->data);
        frames->format = AV_PIX_FMT_D3D11;
        frames->sw_format = swFormat;
        frames->width = width;
        frames->height = height;
        auto *d3dFrames = reinterpret_cast<AVD3D11VAFramesContext *>(frames->hwctx);
        if (d3dFrames != nullptr) {
            if (bindFlags == D3D11_BIND_DECODER) {
                d3dFrames->BindFlags = D3D11_BIND_DECODER;
            } else {
                d3dFrames->BindFlags |= bindFlags;
            }
        }
        if (api.hwFramesInit(ref) == 0) {
            return ref;
        }
        api.bufferUnref(&ref);
    }
    return nullptr;
}

enum AVPixelFormat pickD3d11Format(AVCodecContext *context, const enum AVPixelFormat *formats)
{
    auto *hwFormatError =
        context != nullptr ? static_cast<std::string *>(context->opaque) : nullptr;
    if (hwFormatError != nullptr) {
        hwFormatError->clear();
    }
    for (const enum AVPixelFormat *format = formats; *format != AV_PIX_FMT_NONE; ++format) {
        if (*format == AV_PIX_FMT_D3D11) {
            FfmpegApi &api = ffmpegApi();
            if (context != nullptr && context->hw_device_ctx != nullptr &&
                api.getHwFramesParameters != nullptr) {
                AVBufferRef *installed = nullptr;
                for (int attempt = 0; attempt < 2; ++attempt) {
                    AVBufferRef *framesRef = nullptr;
                    if (api.getHwFramesParameters(context, context->hw_device_ctx, AV_PIX_FMT_D3D11,
                                                  &framesRef) != 0 ||
                        framesRef == nullptr) {
                        api.bufferUnref(&framesRef);
                        break;
                    }
                    auto *frames = reinterpret_cast<AVHWFramesContext *>(framesRef->data);
                    auto *d3dFrames =
                        frames != nullptr
                            ? reinterpret_cast<AVD3D11VAFramesContext *>(frames->hwctx)
                            : nullptr;
                    if (d3dFrames != nullptr) {
                        if (attempt == 0) {
                            d3dFrames->BindFlags |=
                                D3D11_BIND_DECODER | D3D11_BIND_SHADER_RESOURCE;
                        } else {
                            // Some AMD drivers reject combining BIND_DECODER + BIND_SHADER_RESOURCE;
                            // ReceiverWorker::stageDecodedSlice() copies non-SRV slices on the GPU.
                            d3dFrames->BindFlags = D3D11_BIND_DECODER;
                        }
                    }
                    if (api.hwFramesInit(framesRef) == 0) {
                        installed = framesRef;
                        break;
                    }
                    api.bufferUnref(&framesRef);
                }
                api.bufferUnref(&context->hw_frames_ctx);
                if (installed != nullptr) {
                    context->hw_frames_ctx = installed;
                }
            }
            return *format;
        }
    }
    if (hwFormatError != nullptr) {
        FfmpegApi &api = ffmpegApi();
        std::string offered;
        for (const enum AVPixelFormat *format = formats; *format != AV_PIX_FMT_NONE; ++format) {
            if (!offered.empty()) {
                offered += ", ";
            }
            const char *name = api.pixFmtName != nullptr ? api.pixFmtName(*format) : nullptr;
            offered += name != nullptr ? name : std::to_string(static_cast<int>(*format));
        }
        const int profile = context != nullptr ? context->profile : -1;
        *hwFormatError = "D3D11VA hardware decode was refused by the driver (profile=" +
                         std::to_string(profile) + ", offered=[" + offered + "])";
    }
    // Never silently accept CPU software decode: ReceiverWorker refuses software frames, so
    // returning AV_PIX_FMT_NONE makes sendPacket fail immediately with a named error instead of
    // spinning until the first-frame timeout.
    return AV_PIX_FMT_NONE;
}

// Strip Annex-B emulation prevention bytes (0x00 0x00 0x03 -> 0x00 0x00) per H.264/H.265 §7.3.1.
// Real HEVC SPS NALs contain long zero runs in profile_tier_level() that always carry 0x03 bytes;
// parsing the raw EBSP without de-emulation shifts every field after them by 8 bits per byte.
std::vector<std::uint8_t> nalToRbsp(const std::uint8_t *ebsp, std::size_t size)
{
    std::vector<std::uint8_t> rbsp;
    rbsp.reserve(size);
    int zeros = 0;
    for (std::size_t i = 0; i < size; ++i) {
        const std::uint8_t byte = ebsp[i];
        if (zeros == 2 && byte == 0x03) {
            zeros = 0;
            continue;
        }
        rbsp.push_back(byte);
        zeros = (byte == 0x00) ? std::min(zeros + 1, 2) : 0;
    }
    return rbsp;
}

// Minimal bounds-checked bit reader over a de-emulated RBSP, enough for the SPS bit-depth fields.
// FFmpeg does not populate AVCodecContext::bits_per_raw_sample or parser pix_fmt before the first
// frame exists, so the SPS is parsed directly before the first packet is sent (review 02#13).
class BitReader {
  public:
    BitReader(const std::uint8_t *data, std::size_t size) : data_(data), size_(size) {}

    std::uint32_t u(int bits)
    {
        std::uint32_t value = 0;
        for (int index = 0; index < bits; ++index) {
            value = (value << 1) | nextBit();
        }
        return value;
    }

    void skip(int bits)
    {
        for (int index = 0; index < bits; ++index) {
            (void)nextBit();
        }
    }

    // Unsigned Exp-Golomb ue(v), guarded against shift overflow on truncated/malformed streams.
    std::uint32_t ue()
    {
        int leadingZeros = 0;
        while (!overflow_ && leadingZeros < 31 && nextBit() == 0) {
            ++leadingZeros;
        }
        if (overflow_ || leadingZeros >= 31) {
            overflow_ = true;
            return 0;
        }
        if (leadingZeros == 0) {
            return 0;
        }
        return ((1U << leadingZeros) - 1U) + u(leadingZeros);
    }

    [[nodiscard]] bool overflowed() const { return overflow_; }

  private:
    std::uint32_t nextBit()
    {
        if (byte_ >= size_) {
            overflow_ = true;
            return 0;
        }
        const std::uint32_t bit = (data_[byte_] >> (7 - bit_)) & 1U;
        if (++bit_ == 8) {
            bit_ = 0;
            ++byte_;
        }
        return bit;
    }

    const std::uint8_t *data_ = nullptr;
    std::size_t size_ = 0;
    std::size_t byte_ = 0;
    int bit_ = 0;
    bool overflow_ = false;
};

// ITU-T H.265 §7.3.3 profile_tier_level(1, maxNumSubLayersMinus1).
void skipHevcProfileTierLevel(BitReader &reader, int maxSubLayersMinus1)
{
    // general_profile_space(2) + general_tier_flag(1) + general_profile_idc(5) +
    // general_profile_compatibility_flag[32](32) + general_constraint_indicator_flags(48) +
    // general_level_idc(8) = 96 bits.
    reader.skip(88 + 8);
    std::vector<bool> profilePresent(static_cast<std::size_t>(std::max(maxSubLayersMinus1, 0)),
                                     false);
    std::vector<bool> levelPresent(static_cast<std::size_t>(std::max(maxSubLayersMinus1, 0)),
                                   false);
    for (int i = 0; i < maxSubLayersMinus1; ++i) {
        profilePresent[static_cast<std::size_t>(i)] = reader.u(1) != 0;
        levelPresent[static_cast<std::size_t>(i)] = reader.u(1) != 0;
    }
    if (maxSubLayersMinus1 > 0) {
        for (int i = maxSubLayersMinus1; i < 8; ++i) {
            reader.skip(2);  // reserved_zero_2bits
        }
    }
    for (int i = 0; i < maxSubLayersMinus1; ++i) {
        if (profilePresent[static_cast<std::size_t>(i)]) {
            reader.skip(88);
        }
        if (levelPresent[static_cast<std::size_t>(i)]) {
            reader.skip(8);
        }
    }
}

// ITU-T H.265 §7.3.2.2.1 seq_parameter_set_rbsp() up to bit_depth_{luma,chroma}_minus8.
std::optional<int> hevcSpsBitDepth(const std::uint8_t *ebsp, std::size_t size)
{
    const std::vector<std::uint8_t> rbsp = nalToRbsp(ebsp, size);
    if (rbsp.size() < 14) {
        return std::nullopt;
    }
    BitReader reader(rbsp.data(), rbsp.size());
    reader.skip(4);  // sps_video_parameter_set_id
    const int maxSubLayersMinus1 = static_cast<int>(reader.u(3));
    reader.skip(1);  // sps_temporal_id_nesting_flag
    skipHevcProfileTierLevel(reader, maxSubLayersMinus1);
    (void)reader.ue();  // sps_seq_parameter_set_id
    const std::uint32_t chromaFormatIdc = reader.ue();
    if (chromaFormatIdc == 3) {
        reader.skip(1);  // separate_colour_plane_flag
    }
    (void)reader.ue();  // pic_width_in_luma_samples
    (void)reader.ue();  // pic_height_in_luma_samples
    if (reader.u(1) != 0) {  // conformance_window_flag
        (void)reader.ue();
        (void)reader.ue();
        (void)reader.ue();
        (void)reader.ue();
    }
    const std::uint32_t bitDepthLumaMinus8 = reader.ue();
    const std::uint32_t bitDepthChromaMinus8 = reader.ue();
    if (reader.overflowed() || bitDepthLumaMinus8 > 8 || bitDepthChromaMinus8 > 8) {
        return std::nullopt;
    }
    return 8 + static_cast<int>(std::max(bitDepthLumaMinus8, bitDepthChromaMinus8));
}

// ITU-T H.264 §7.3.2.1.1 seq_parameter_set_data() up to bit_depth_{luma,chroma}_minus8.
std::optional<int> h264SpsBitDepth(const std::uint8_t *ebsp, std::size_t size)
{
    const std::vector<std::uint8_t> rbsp = nalToRbsp(ebsp, size);
    if (rbsp.size() < 4) {
        return std::nullopt;
    }
    BitReader reader(rbsp.data(), rbsp.size());
    const std::uint32_t profileIdc = reader.u(8);
    reader.skip(8);     // constraint_set0..5 + reserved_zero_2bits
    reader.skip(8);     // level_idc
    (void)reader.ue();  // seq_parameter_set_id
    switch (profileIdc) {
    case 100:
    case 110:
    case 122:
    case 244:
    case 44:
    case 83:
    case 86:
    case 118:
    case 128:
    case 138:
    case 139:
    case 134:
    case 135:
        break;
    default:
        return reader.overflowed() ? std::nullopt : std::optional<int>(8);
    }
    const std::uint32_t chromaFormatIdc = reader.ue();
    if (chromaFormatIdc == 3) {
        reader.skip(1);  // separate_colour_plane_flag
    }
    const std::uint32_t bitDepthLumaMinus8 = reader.ue();
    const std::uint32_t bitDepthChromaMinus8 = reader.ue();
    if (reader.overflowed() || bitDepthLumaMinus8 > 8 || bitDepthChromaMinus8 > 8) {
        return std::nullopt;
    }
    return 8 + static_cast<int>(std::max(bitDepthLumaMinus8, bitDepthChromaMinus8));
}

std::optional<int> bitDepthFromNal(const std::uint8_t *nal, std::size_t nalSize, VideoCodec codec)
{
    if (codec == VideoCodec::H265) {
        if (nalSize <= 2) {
            return std::nullopt;
        }
        const std::uint8_t nalType = static_cast<std::uint8_t>((nal[0] >> 1) & 0x3F);
        if (nalType == 33) {  // SPS_NUT
            return hevcSpsBitDepth(nal + 2, nalSize - 2);
        }
    } else if (codec == VideoCodec::H264) {
        if (nalSize <= 1) {
            return std::nullopt;
        }
        const std::uint8_t nalType = static_cast<std::uint8_t>(nal[0] & 0x1F);
        if (nalType == 7) {  // SPS
            return h264SpsBitDepth(nal + 1, nalSize - 1);
        }
    }
    return std::nullopt;
}

// Scan an Annex-B access unit (as delivered by rtc::H264/H265RtpDepacketizer) for an SPS NAL and
// return its bit depth. Falls back to 4-byte length-prefixed NAL framing if no Annex-B start code
// is present.
std::optional<int> bitDepthFromAccessUnit(const std::uint8_t *data, std::size_t size,
                                          VideoCodec codec)
{
    if (data == nullptr || size < 5 || (codec != VideoCodec::H265 && codec != VideoCodec::H264)) {
        return std::nullopt;
    }
    const auto findStartCode = [&](std::size_t from, std::size_t &codeLen) -> std::size_t {
        for (std::size_t i = from; i + 2 < size; ++i) {
            if (data[i] == 0 && data[i + 1] == 0) {
                if (data[i + 2] == 1) {
                    codeLen = 3;
                    return i;
                }
                if (i + 3 < size && data[i + 2] == 0 && data[i + 3] == 1) {
                    codeLen = 4;
                    return i;
                }
            }
        }
        codeLen = 0;
        return size;
    };

    std::size_t codeLen = 0;
    std::size_t pos = findStartCode(0, codeLen);
    if (pos < size) {
        while (pos < size) {
            const std::size_t nalStart = pos + codeLen;
            std::size_t nextCodeLen = 0;
            const std::size_t nextStart = findStartCode(nalStart, nextCodeLen);
            if (nalStart < nextStart) {
                if (const auto depth = bitDepthFromNal(data + nalStart, nextStart - nalStart, codec);
                    depth.has_value()) {
                    return depth;
                }
            }
            pos = nextStart;
            codeLen = nextCodeLen;
        }
        return std::nullopt;
    }

    // Fallback: 4-byte big-endian length-prefixed NALUs (AVCC/HVCC).
    std::size_t offset = 0;
    while (offset + 4 <= size) {
        const std::size_t nalLen = (static_cast<std::size_t>(data[offset]) << 24) |
                                   (static_cast<std::size_t>(data[offset + 1]) << 16) |
                                   (static_cast<std::size_t>(data[offset + 2]) << 8) |
                                   static_cast<std::size_t>(data[offset + 3]);
        offset += 4;
        if (nalLen == 0 || nalLen > size - offset) {
            break;
        }
        if (const auto depth = bitDepthFromNal(data + offset, nalLen, codec); depth.has_value()) {
            return depth;
        }
        offset += nalLen;
    }
    return std::nullopt;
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

        codec_ = codec;
        poolFormat_ = PoolFormat::Nv12;
        depthProbed_ = false;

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
        context_->opaque = &hwFormatError_;
        // Allow hardware D3D11VA decoding for streams tagged as unconstrained H.264 Baseline
        // (profile_idc=66, constraint_set1_flag=0) — e.g. AMD's AMDh264Encoder MF MFT — which
        // conform to Constrained Baseline in practice. Software decoding remains strictly refused
        // in pickD3d11Format and receiveOne.
        context_->hwaccel_flags |= AV_HWACCEL_FLAG_ALLOW_PROFILE_MISMATCH;
        context_->hw_device_ctx = api_.bufferRef(deviceRef_);
        // An explicit frame pool: the HEVC hardware decoder will not derive one from the SPS on its
        // own (measured: d3d11va_decode_init fails without it, H.264 tolerates its absence). The
        // pool is one array texture, which is what D3D11VA decoding requires.
        poolWidth_ = width > 0 ? width : 1920;
        poolHeight_ = height > 0 ? height : 1080;
        framesRef_ = allocateD3d11Frames(api_, deviceRef_, AV_PIX_FMT_NV12, poolWidth_, poolHeight_);
        if (framesRef_ != nullptr) {
            context_->hw_frames_ctx = api_.bufferRef(framesRef_);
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
        // A successful init leaves no failure behind: lastError_ answers "what went wrong", and a
        // stale message from a previous attempt would be read as this one's (review 02#13).
        lastError_.clear();
        return true;
    }

    bool decode(const std::uint8_t *data, std::size_t size, std::int64_t ptsUs) override
    {
        if (context_ == nullptr || packet_ == nullptr || data == nullptr || size == 0) {
            return false;
        }
        // Probe the SPS NAL before the first packet reaches FFmpeg: avcodec_send_packet does not
        // populate bits_per_raw_sample or parser pix_fmt before the first frame, so deep-colour
        // streams must swap to a P010 pool here, before the first receiveFrame (review 02#13).
        if (!depthProbed_) {
            if (const auto depth = bitDepthFromAccessUnit(data, size, codec_); depth.has_value()) {
                depthProbed_ = true;
                adoptStreamDepth(*depth);
            }
        }
        // The unit is retained verbatim when the decoder refuses it: avcodec_send_packet's
        // AVERROR(EAGAIN) means "not now", not "go away", and treating both as success dropped the
        // access unit entirely (review 02#13). The queue is bounded: a decoder that keeps refusing
        // must cost frames, not memory, so the oldest retained unit makes room for the newest
        // (review t1 M4).
        if (pending_.size() >= kMaxRetainedInputs) {
            pending_.pop_front();
        }
        pending_.push_back(PendingInput{std::vector<std::uint8_t>(data, data + size), ptsUs});
        return pumpPending();
    }

    std::size_t retainedInputs() const override { return pending_.size(); }

    PoolFormat poolFormat() const override { return poolFormat_; }

    void refuseInputForTesting(int times) override { refusalsRemaining_ = times; }

  private:
    struct PendingInput {
        std::vector<std::uint8_t> bytes;
        std::int64_t ptsUs = 0;
    };

    // Offer retained units until the decoder refuses one. A refusal keeps the unit at the head of the
    // queue; take() calls this again once the decoder has freed capacity.
    bool pumpPending()
    {
        while (!pending_.empty()) {
            const PendingInput &front = pending_.front();
            if (api_.newPacket(packet_, static_cast<int>(front.bytes.size())) < 0) {
                lastError_ = "av_new_packet failed for a retained access unit";
                return false;
            }
            std::memcpy(packet_->data, front.bytes.data(), front.bytes.size());
            packet_->pts = front.ptsUs;
            int sent = 0;
            if (refusalsRemaining_ > 0) {
                --refusalsRemaining_;
                sent = AVERROR(EAGAIN);  // the test seam: the same refusal a full decoder gives
                api_.packetUnref(packet_);
            } else {
                hwFormatError_.clear();
                sent = api_.sendPacket(context_, packet_);
                api_.packetUnref(packet_);
            }
            if (sent == 0) {
                // Do not replace context_->hw_frames_ctx after sendPacket(): pickD3d11Format()
                // (get_format) already allocated the DPB-sized pool during sendPacket(), and
                // receiveOne() syncs poolFormat_ from the actual decoded surface format.
                pending_.pop_front();
                continue;
            }
            if (sent == AVERROR(EAGAIN)) {
                return true;  // retained, not dropped: the next take() retries it
            }
            // A unit the decoder refuses outright can never be accepted later. Keeping it at the head
            // of the queue blocked every unit behind it and made retainedInputs() report a permanent
            // backlog, so the worker could not tell a held unit from a dead one (rejected unit, t172
            // follow-up). Only AVERROR(EAGAIN) above means "not now".
            const std::string hint =
                !hwFormatError_.empty()
                    ? (": " + hwFormatError_)
                    : (sent == AVERROR_INVALIDDATA
                           ? ": malformed or incomplete bitstream (missing SPS/PPS or keyframe)"
                           : ", usually because this platform cannot create the hardware decoder");
            lastError_ = "avcodec_send_packet failed (" + formatAvError(api_, sent) +
                         "); the access unit was dropped" + hint;
            pending_.pop_front();
            return false;
        }
        lastError_.clear();
        return true;
    }

  public:
    std::optional<DecodedFrame> take() override
    {
        if (context_ == nullptr || frame_ == nullptr) {
            return std::nullopt;
        }
        // A retained unit is offered again as soon as the decoder frees capacity: receiving is what
        // tells us it has, and skipping this would strand the queue until the next decode() call.
        if (!pending_.empty()) {
            const int probe = api_.receiveFrame(context_, frame_);
            if (probe == AVERROR(EAGAIN)) {
                api_.frameUnref(frame_);
                if (pumpPending()) {
                    return receiveOne();
                }
                return std::nullopt;
            }
            if (probe >= 0) {
                return receiveOne(true);
            }
            if (probe != AVERROR_EOF) {
                lastError_ = "avcodec_receive_frame failed (" + std::to_string(probe) + ")";
            }
            return std::nullopt;
        }
        return receiveOne();
    }

  private:
    // Swap the frame pool when the stream turns out to be deeper than 8 bits. init() cannot know:
    // it receives only a VideoCodec, and the depth arrives with the SPS on the first access unit.
    // The decision itself is poolFormatForBitDepth(), so nothing here guesses from the codec.
    void adoptStreamDepth(int bits)
    {
        if (context_ == nullptr || bits <= 0) {
            return;
        }
        const PoolFormat target = poolFormatForBitDepth(bits);
        if (target == poolFormat_) {
            return;
        }
        const AVPixelFormat wantedSw = target == PoolFormat::P010 ? AV_PIX_FMT_P010 : AV_PIX_FMT_NV12;
        if (context_->hw_frames_ctx != nullptr) {
            const auto *existing =
                reinterpret_cast<const AVHWFramesContext *>(context_->hw_frames_ctx->data);
            if (existing != nullptr && existing->sw_format == wantedSw) {
                poolFormat_ = target;
                return;
            }
        }
        if (context_->hw_frames_ctx != nullptr) {
            api_.bufferUnref(&context_->hw_frames_ctx);
        }
        if (framesRef_ != nullptr) {
            api_.bufferUnref(&framesRef_);
        }
        framesRef_ = allocateD3d11Frames(
            api_, deviceRef_, target == PoolFormat::P010 ? AV_PIX_FMT_P010 : AV_PIX_FMT_NV12,
            poolWidth_ > 0 ? poolWidth_ : 1920, poolHeight_ > 0 ? poolHeight_ : 1080);
        if (framesRef_ == nullptr) {
            lastError_ = "the P010 frame pool could not be initialised";
            return;
        }
        context_->hw_frames_ctx = api_.bufferRef(framesRef_);
        poolFormat_ = target;
    }

    std::optional<DecodedFrame> receiveOne(bool frameAlreadyAvailable = false)
    {
        if (!frameAlreadyAvailable) {
            const int received = api_.receiveFrame(context_, frame_);
            if (received < 0) {
                if (received != AVERROR(EAGAIN) && received != AVERROR_EOF) {
                    lastError_ = "avcodec_receive_frame failed (" + std::to_string(received) + ")";
                }
                return std::nullopt;
            }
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
        // AVFrame::width/height are the *visible* picture: the decoder applies the SPS conformance
        // window, so these are smaller than the texture whenever the codec padded the picture (1080 coded
        // as 1088, 320x180 HEVC coded as 384x256). Never fall back to the texture size here: a caller that
        // needs a crop must be told the stream's own dimensions, not the allocation's.
        decoded.visibleWidth = frame_->width > 0 ? frame_->width : decoded.width;
        decoded.visibleHeight = frame_->height > 0 ? frame_->height : decoded.height;
        // The frame's origin inside the texture, when the decoder left the picture off-origin.
        decoded.cropLeft = frame_->crop_left > 0 ? frame_->crop_left : 0;
        decoded.cropTop = frame_->crop_top > 0 ? frame_->crop_top : 0;
        decoded.format = description.Format;
        poolFormat_ = description.Format == DXGI_FORMAT_P010 ? PoolFormat::P010 : PoolFormat::Nv12;
        decoded.ptsUs = frame_->pts == AV_NOPTS_VALUE ? 0 : frame_->pts;

        // Hold the AVFrame (and through it the texture reference) for as long as the caller needs it.
        AVFrame *held = api_.frameAlloc();
        if (held == nullptr) {
            api_.frameUnref(frame_);
            lastError_ = "av_frame_alloc failed while retaining decoded frame";
            return std::nullopt;
        }
        api_.frameMoveRef(held, frame_);
        // The deleter must not capture `this`: a frame may outlive the decoder that produced it,
        // and the decoder's api_ member dies with it. ffmpegApi() is a function-local static, so
        // its frameFree pointer stays valid for the whole process.
        const auto freeFrame = ffmpegApi().frameFree;
        decoded.owner = std::shared_ptr<void>(held, [freeFrame](void *raw) {
            auto *frame = static_cast<AVFrame *>(raw);
            freeFrame(&frame);
        });
        return decoded;
    }

  private:
    FfmpegApi api_;
    AVBufferRef *deviceRef_ = nullptr;
    AVBufferRef *framesRef_ = nullptr;
    // Access units the decoder refused, oldest first; offered again as capacity frees.
    std::deque<PendingInput> pending_;
    int refusalsRemaining_ = 0;
    // The pool the decoder is actually using, and the size it was allocated at.
    VideoCodec codec_ = VideoCodec::H264;
    PoolFormat poolFormat_ = PoolFormat::Nv12;
    bool depthProbed_ = false;
    int poolWidth_ = 0;
    int poolHeight_ = 0;
    AVCodecContext *context_ = nullptr;
    AVPacket *packet_ = nullptr;
    AVFrame *frame_ = nullptr;
    std::string hwFormatError_;
    std::string lastError_;
};

}  // namespace

PoolFormat poolFormatForBitDepth(int bitDepth)
{
    // Deep colour is anything over 8 bits per component: P010 is the 10-bit D3D11VA microformat the
    // decoder produces, and 12-bit HEVC is narrowed to it. Nothing here looks at the codec.
    return bitDepth > 8 ? PoolFormat::P010 : PoolFormat::Nv12;
}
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