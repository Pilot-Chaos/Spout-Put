#include "versus/video/video_encoder.h"
#include "versus/video/encoder_output_config.h"
#include "versus/video/encoder_selection.h"
#include "versus/video/external_ffmpeg_args.h"
#include "versus/video/h264_color_metadata.h"
#include "versus/video/aspect_fit.h"
#include "versus/video/async_mft.h"
#include "versus/video/bounded_event_wait.h"
#include "versus/video/frame_waiter.h"
#include "versus/video/nv12_kernel.h"
#include "versus/video/pipeline_diag.h"
#include "versus/video/window_capture.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <deque>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#ifdef VERSUS_HAS_FFMPEG
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}
#else
// Windows Media Foundation H264 encoder fallback
#ifdef _WIN32
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mftransform.h>
#include <codecapi.h>
#include <mferror.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <strmif.h>  // For ICodecAPI
#include <wrl/client.h>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "mf.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#endif
#endif

namespace versus::video {

namespace detail {

namespace {

struct NormalizedFfmpegOption {
    bool valid = false;
    bool fileValue = false;
    bool inlineValue = false;
    bool inlineValueHasContent = false;
    std::string name;
    std::string canonicalToken;
    std::string inlineValueText;
};

NormalizedFfmpegOption normalizeFfmpegOption(const std::string &token) {
    NormalizedFfmpegOption result;
    size_t nameBegin = 0;
    while (nameBegin < token.size() && token[nameBegin] == '-') {
        ++nameBegin;
    }
    if (nameBegin == 0 || nameBegin >= token.size()) {
        return result;
    }
    if (token[nameBegin] == '/') {
        result.fileValue = true;
        ++nameBegin;
    }
    if (nameBegin >= token.size()) {
        return result;
    }

    const size_t equals = token.find('=', nameBegin);
    const size_t specifier = token.find(':', nameBegin);
    size_t nameEnd = token.size();
    if (equals != std::string::npos) {
        nameEnd = std::min(nameEnd, equals);
        result.inlineValue = true;
        result.inlineValueHasContent = equals + 1 < token.size();
        if (result.inlineValueHasContent) {
            result.inlineValueText = token.substr(equals + 1);
        }
    }
    if (specifier != std::string::npos) {
        nameEnd = std::min(nameEnd, specifier);
    }
    if (nameEnd == nameBegin) {
        return result;
    }

    result.name = token.substr(nameBegin, nameEnd - nameBegin);
    std::transform(
        result.name.begin(),
        result.name.end(),
        result.name.begin(),
        [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });

    // Canonicalize accepted options to FFmpeg's supported single-dash form.
    // The bundled CLI does not consistently accept `-option=value`; split its
    // value into a distinct argv element below while retaining a stream
    // specifier such as `:v:0` on the option itself.
    result.canonicalToken = "-" + result.name;
    if (specifier != std::string::npos &&
        (equals == std::string::npos || specifier < equals)) {
        const size_t specifierEnd =
            equals == std::string::npos ? token.size() : equals;
        result.canonicalToken +=
            token.substr(specifier, specifierEnd - specifier);
    }
    result.valid = true;
    return result;
}

bool isSafeProtectedVp9TuningOption(const std::string &name) {
    // Protected alpha mode intentionally uses an allow-list. Unknown FFmpeg
    // options are not safe by default: new releases regularly add aliases that
    // can filter, retime, remap, duplicate, drop, or recode frames.
    static constexpr std::array<const char *, 7> safeOptions = {{
        "threads",
        "deadline",
        "cpu-used",
        "row-mt",
        "tile-columns",
        "tile-rows",
        "frame-parallel",
    }};
    return std::find_if(
               safeOptions.begin(),
               safeOptions.end(),
               [&name](const char *candidate) { return name == candidate; }) !=
        safeOptions.end();
}

bool tokenCanBeAnOption(const std::string &token) {
    if (token.size() >= 2 && token[0] == '-' &&
        (std::isdigit(static_cast<unsigned char>(token[1])) != 0 ||
         token[1] == '.')) {
        return false;
    }
    return normalizeFfmpegOption(token).valid;
}

bool annexBContainsH264RandomAccessNal(const std::vector<uint8_t> &accessUnit) {
    for (size_t index = 0; index + 3 < accessUnit.size(); ++index) {
        size_t prefixLength = 0;
        if (accessUnit[index] == 0 && accessUnit[index + 1] == 0 &&
            accessUnit[index + 2] == 1) {
            prefixLength = 3;
        } else if (index + 4 < accessUnit.size() &&
                   accessUnit[index] == 0 && accessUnit[index + 1] == 0 &&
                   accessUnit[index + 2] == 0 && accessUnit[index + 3] == 1) {
            prefixLength = 4;
        }
        if (prefixLength == 0 || index + prefixLength >= accessUnit.size()) {
            continue;
        }
        const uint8_t nalType = accessUnit[index + prefixLength] & 0x1F;
        if (nalType == 5) {
            return true;
        }
        index += prefixLength;
    }
    return false;
}

struct H264AccessUnitScan {
    bool valid = false;
    bool keyframe = false;
};

H264AccessUnitScan scanAvccH264AccessUnit(
    const std::vector<uint8_t> &accessUnit) {
    size_t offset = 0;
    bool foundNal = false;
    bool keyframe = false;
    while (offset + 4 <= accessUnit.size()) {
        const uint32_t nalSize =
            (static_cast<uint32_t>(accessUnit[offset]) << 24) |
            (static_cast<uint32_t>(accessUnit[offset + 1]) << 16) |
            (static_cast<uint32_t>(accessUnit[offset + 2]) << 8) |
            static_cast<uint32_t>(accessUnit[offset + 3]);
        offset += 4;
        if (nalSize == 0 || nalSize > accessUnit.size() - offset) {
            return {};
        }
        foundNal = true;
        const uint8_t nalType = accessUnit[offset] & 0x1F;
        if (nalType == 5) {
            keyframe = true;
        }
        offset += nalSize;
    }
    if (!foundNal || offset != accessUnit.size()) {
        return {};
    }
    return {true, keyframe};
}

bool av1FrameContainsSequenceHeader(const std::vector<uint8_t> &packet) {
    size_t pos = 0;
    while (pos < packet.size()) {
        const uint8_t header = packet[pos];
        if ((header & 0x80) != 0) {
            return false;
        }
        const uint8_t obuType = (header >> 3) & 0x0F;
        const bool hasExtension = (header & 0x04) != 0;
        const bool hasSizeField = (header & 0x02) != 0;
        if (obuType == 1) {
            return true;
        }
        pos += 1 + (hasExtension ? 1 : 0);
        if (!hasSizeField) {
            return false;
        }
        uint64_t obuSize = 0;
        int shift = 0;
        bool sizeParsed = false;
        while (pos < packet.size() && shift < 56) {
            const uint8_t byte = packet[pos++];
            obuSize |= static_cast<uint64_t>(byte & 0x7F) << shift;
            if ((byte & 0x80) == 0) {
                sizeParsed = true;
                break;
            }
            shift += 7;
        }
        if (!sizeParsed || obuSize > packet.size() - pos) {
            return false;
        }
        pos += static_cast<size_t>(obuSize);
    }
    return false;
}

class Vp9BitReader {
  public:
    explicit Vp9BitReader(const std::vector<uint8_t> &packet) : packet_(packet) {}

    bool readBits(int count, uint32_t &value) {
        value = 0;
        for (int bit = 0; bit < count; ++bit) {
            if (bitOffset_ >= packet_.size() * 8) {
                return false;
            }
            const uint8_t byte = packet_[bitOffset_ / 8];
            value = (value << 1) |
                static_cast<uint32_t>((byte >> (7 - (bitOffset_ % 8))) & 1U);
            ++bitOffset_;
        }
        return true;
    }

  private:
    const std::vector<uint8_t> &packet_;
    size_t bitOffset_ = 0;
};

}  // namespace

bool h264AccessUnitIsKeyframe(const std::vector<uint8_t> &accessUnit,
                              H264BitstreamFormat format) {
    if (accessUnit.empty()) {
        return false;
    }
    if (format == H264BitstreamFormat::AnnexB) {
        return annexBContainsH264RandomAccessNal(accessUnit);
    }
    if (format == H264BitstreamFormat::Avcc) {
        const auto scan = scanAvccH264AccessUnit(accessUnit);
        return scan.valid && scan.keyframe;
    }
    const auto avcc = scanAvccH264AccessUnit(accessUnit);
    return avcc.valid
        ? avcc.keyframe
        : annexBContainsH264RandomAccessNal(accessUnit);
}

// HEVC and AV1 keyframe detection for the in-process MF path. MF's
// MFSampleExtension_CleanPoint is the fast signal, but an MFT that omits it would
// otherwise report every packet as a non-keyframe and starve a peer waiting for
// one, so the elementary stream is read as the fallback.
static bool annexBContainsHevcRandomAccessNal(const std::vector<uint8_t> &accessUnit) {
    for (size_t i = 0; i + 3 < accessUnit.size(); ++i) {
        if (accessUnit[i] != 0 || accessUnit[i + 1] != 0) {
            continue;
        }
        size_t nalStart = 0;
        if (accessUnit[i + 2] == 1) {
            nalStart = i + 3;
        } else if (i + 4 < accessUnit.size() && accessUnit[i + 2] == 0 &&
                   accessUnit[i + 3] == 1) {
            nalStart = i + 4;
        } else {
            continue;
        }
        if (nalStart + 1 >= accessUnit.size()) {
            continue;
        }
        const uint8_t nalType = static_cast<uint8_t>((accessUnit[nalStart] >> 1) & 0x3F);
        // IRAP pictures: BLA_W_LP..CRA_NUT (16..21) plus the reserved IRAP range.
        if (nalType >= 16 && nalType <= 23) {
            return true;
        }
        i = nalStart - 1;
    }
    return false;
}

static bool av1AccessUnitIsKeyframe(const std::vector<uint8_t> &accessUnit) {
    size_t pos = 0;
    while (pos < accessUnit.size()) {
        const uint8_t header = accessUnit[pos++];
        const uint8_t obuType = static_cast<uint8_t>((header >> 3) & 0x0F);
        const bool extension = (header & 0x04) != 0;
        const bool hasSize = (header & 0x02) != 0;
        if (extension) {
            if (pos >= accessUnit.size()) {
                return false;
            }
            ++pos;
        }
        uint64_t obuSize = accessUnit.size() - pos;
        if (hasSize) {
            obuSize = 0;
            int shift = 0;
            bool parsed = false;
            while (pos < accessUnit.size() && shift < 56) {
                const uint8_t byte = accessUnit[pos++];
                obuSize |= static_cast<uint64_t>(byte & 0x7F) << shift;
                if ((byte & 0x80) == 0) {
                    parsed = true;
                    break;
                }
                shift += 7;
            }
            if (!parsed || obuSize > accessUnit.size() - pos) {
                return false;
            }
        }
        // OBU_FRAME_HEADER (3) and OBU_FRAME (6) start with the frame header: the
        // first frame header in the unit decides, and its frame_type is KEY_FRAME
        // for 0 when show_existing_frame is clear.
        if ((obuType == 3 || obuType == 6) && obuSize > 0) {
            const uint8_t bits = accessUnit[pos];
            const bool showExisting = (bits & 0x80) != 0;
            return !showExisting && ((bits >> 5) & 0x03) == 0;
        }
        pos += static_cast<size_t>(obuSize);
    }
    return false;
}

bool accessUnitIsKeyframe(VideoCodec codec, const std::vector<uint8_t> &accessUnit) {
    switch (codec) {
        case VideoCodec::H264:
            return h264AccessUnitIsKeyframe(accessUnit, H264BitstreamFormat::AnnexB);
        case VideoCodec::H265:
            return annexBContainsHevcRandomAccessNal(accessUnit);
        case VideoCodec::AV1:
            return av1AccessUnitIsKeyframe(accessUnit);
        default:
            return false;
    }
}

bool prepareFreshMediaFoundationEncoderAfterWarmup(
    const MediaFoundationWarmupLifecycle &lifecycle) {
    if (!lifecycle.releaseWarmedTransform ||
        !lifecycle.shutdownActivation ||
        !lifecycle.activateFreshTransform ||
        !lifecycle.configureFreshTransform ||
        !lifecycle.clearLiveIdentityState) {
        return false;
    }
    lifecycle.releaseWarmedTransform();
    if (!lifecycle.shutdownActivation()) {
        return false;
    }
    if (!lifecycle.activateFreshTransform()) {
        return false;
    }
    if (!lifecycle.configureFreshTransform()) {
        return false;
    }
    lifecycle.clearLiveIdentityState();
    return true;
}

FfmpegOptionPolicyResult appendProtectedVp9Options(
    std::vector<std::string> baseArgs,
    const std::vector<std::string> &customArgs) {
    FfmpegOptionPolicyResult result;
    result.args = std::move(baseArgs);
    for (size_t index = 0; index < customArgs.size(); ++index) {
        const std::string &token = customArgs[index];
        const NormalizedFfmpegOption option = normalizeFfmpegOption(token);
        const bool safeOption = option.valid && !option.fileValue &&
            isSafeProtectedVp9TuningOption(option.name);
        if (safeOption) {
            if (option.inlineValue) {
                if (option.inlineValueHasContent) {
                    result.args.push_back(option.canonicalToken);
                    result.args.push_back(option.inlineValueText);
                } else {
                    result.rejectedOptions.push_back(
                        token + " (missing required value)");
                }
                continue;
            }
            if (index + 1 < customArgs.size() &&
                !tokenCanBeAnOption(customArgs[index + 1])) {
                result.args.push_back(option.canonicalToken);
                result.args.push_back(customArgs[++index]);
                continue;
            }

            result.rejectedOptions.push_back(
                token + " (missing required value)");
            continue;
        }

        std::string rejected = token;
        if (option.valid && !option.inlineValue &&
            index + 1 < customArgs.size() &&
            !tokenCanBeAnOption(customArgs[index + 1])) {
            rejected += ' ';
            rejected += customArgs[++index];
        }
        result.rejectedOptions.push_back(std::move(rejected));
    }

    // These are intentionally last: FFmpeg resolves repeated scalar options by
    // taking the last value for the output stream.
    const std::array<const char *, 12> mandatory = {
        "-c:v", "libvpx-vp9",
        "-fps_mode", "passthrough",
        "-lag-in-frames", "0",
        "-auto-alt-ref", "0",
        "-g", "1",
        "-keyint_min", "1",
    };
    result.args.insert(result.args.end(), mandatory.begin(), mandatory.end());
    return result;
}

BoundedSourceTimestampQueue::BoundedSourceTimestampQueue(std::size_t capacity)
    : capacity_(std::max<std::size_t>(1, capacity)) {}

bool BoundedSourceTimestampQueue::tryPush(int64_t sourceTimestamp) {
    if (timestamps_.size() >= capacity_) {
        return false;
    }
    timestamps_.push_back(sourceTimestamp);
    return true;
}

bool BoundedSourceTimestampQueue::tryPop(int64_t &sourceTimestamp) {
    if (timestamps_.empty()) {
        return false;
    }
    sourceTimestamp = timestamps_.front();
    timestamps_.pop_front();
    return true;
}

void BoundedSourceTimestampQueue::clear() {
    timestamps_.clear();
}

std::size_t BoundedSourceTimestampQueue::size() const {
    return timestamps_.size();
}

std::size_t BoundedSourceTimestampQueue::capacity() const {
    return capacity_;
}

bool vp9FrameIsKeyframe(const std::vector<uint8_t> &packet) {
    Vp9BitReader bits(packet);
    uint32_t value = 0;
    if (!bits.readBits(2, value) || value != 2) {
        return false;
    }
    uint32_t profileLow = 0;
    uint32_t profileHigh = 0;
    if (!bits.readBits(1, profileLow) || !bits.readBits(1, profileHigh)) {
        return false;
    }
    const uint32_t profile = profileLow | (profileHigh << 1);
    if (profile == 3 && !bits.readBits(1, value)) {
        return false;
    }
    uint32_t showExistingFrame = 0;
    if (!bits.readBits(1, showExistingFrame) || showExistingFrame != 0) {
        return false;
    }
    uint32_t frameType = 1;
    if (!bits.readBits(1, frameType) || frameType != 0) {
        return false;
    }
    // show_frame and error_resilient_mode precede the keyframe sync code.
    if (!bits.readBits(1, value) || !bits.readBits(1, value)) {
        return false;
    }
    uint32_t sync0 = 0;
    uint32_t sync1 = 0;
    uint32_t sync2 = 0;
    return bits.readBits(8, sync0) &&
        bits.readBits(8, sync1) &&
        bits.readBits(8, sync2) &&
        sync0 == 0x49 && sync1 == 0x83 && sync2 == 0x42;
}

bool ivfFrameIsKeyframe(VideoCodec codec, const std::vector<uint8_t> &packet) {
    if (codec == VideoCodec::VP9) {
        return vp9FrameIsKeyframe(packet);
    }
    if (codec == VideoCodec::AV1) {
        return av1FrameContainsSequenceHeader(packet);
    }
    return false;
}

bool protectedVp9RuntimeContractHealthy(
    bool initialized,
    bool requireEveryFrameKeyframe,
    VideoCodec activeCodec,
    const std::string &activeEncoderName,
    bool mostRecentProtectedPacketHealthy) {
    std::string normalizedEncoder = activeEncoderName;
    std::transform(
        normalizedEncoder.begin(),
        normalizedEncoder.end(),
        normalizedEncoder.begin(),
        [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return initialized && requireEveryFrameKeyframe &&
        activeCodec == VideoCodec::VP9 &&
        normalizedEncoder.find("libvpx-vp9") != std::string::npos &&
        mostRecentProtectedPacketHealthy;
}

bool shouldRetryH264NvencWithFfmpeg(const EncoderConfig &config,
                                    const std::string &activeEncoderName,
                                    bool hardwareEncoderActive) {
    if (config.codec != VideoCodec::H264 ||
        !config.explicitEncoderSelection ||
        config.preferredHardware != HardwareEncoder::NVENC ||
        config.forceFfmpegNvenc) {
        return false;
    }

    std::string normalizedEncoder = activeEncoderName;
    std::transform(
        normalizedEncoder.begin(),
        normalizedEncoder.end(),
        normalizedEncoder.begin(),
        [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    const bool confirmedNvidia =
        normalizedEncoder.find("nvidia") != std::string::npos ||
        normalizedEncoder.find("nvenc") != std::string::npos;
    return !hardwareEncoderActive || !confirmedNvidia;
}

}  // namespace detail

namespace {

const char *videoCodecName(VideoCodec codec) {
    switch (codec) {
        case VideoCodec::H264:
            return "H.264";
        case VideoCodec::H265:
            return "H.265";
        case VideoCodec::VP8:
            return "VP8";
        case VideoCodec::VP9:
            return "VP9";
        case VideoCodec::AV1:
            return "AV1";
        default:
            return "Unknown";
    }
}

std::string toLowerCopy(std::string value);

const char *requestedEncoderModeName(const EncoderConfig &config) {
    if (!config.explicitEncoderSelection) {
        return "Auto";
    }
    switch (config.preferredHardware) {
        case HardwareEncoder::NVENC:
            return config.forceFfmpegNvenc ? "NVIDIA (FFmpeg NVENC)" : "NVIDIA";
        case HardwareEncoder::QuickSync:
            return "Intel";
        case HardwareEncoder::AMF:
            return "AMD";
        case HardwareEncoder::None:
        default:
            return "Software";
    }
}

bool encoderMatchesExplicitSelection(const EncoderConfig &config,
                                     const std::string &encoderName,
                                     bool hardware) {
    if (!config.explicitEncoderSelection) {
        return true;
    }
    if (config.preferredHardware == HardwareEncoder::None) {
        return !hardware;
    }
    if (!hardware) {
        return false;
    }
    const std::string lower = toLowerCopy(encoderName);
    switch (config.preferredHardware) {
        case HardwareEncoder::NVENC:
            return lower.find("nvidia") != std::string::npos ||
                   lower.find("nvenc") != std::string::npos ||
                   lower.find("geforce") != std::string::npos;
        case HardwareEncoder::QuickSync:
            return lower.find("intel") != std::string::npos ||
                   lower.find("quick sync") != std::string::npos ||
                   lower.find("qsv") != std::string::npos;
        case HardwareEncoder::AMF:
            return lower.find("amd") != std::string::npos ||
                   lower.find("radeon") != std::string::npos ||
                   lower.find("amf") != std::string::npos;
        case HardwareEncoder::None:
        default:
            return false;
    }
}

std::string encoderCategoryName(const std::string &encoderName, bool hardware) {
    if (encoderName.empty()) {
        return "Unavailable";
    }
    if (!hardware) {
        return "Software";
    }
    const std::string lower = toLowerCopy(encoderName);
    if (lower.find("nvidia") != std::string::npos ||
        lower.find("nvenc") != std::string::npos ||
        lower.find("geforce") != std::string::npos) {
        return "NVIDIA";
    }
    if (lower.find("intel") != std::string::npos ||
        lower.find("quick sync") != std::string::npos ||
        lower.find("qsv") != std::string::npos) {
        return "Intel";
    }
    if (lower.find("amd") != std::string::npos ||
        lower.find("radeon") != std::string::npos ||
        lower.find("amf") != std::string::npos) {
        return "AMD";
    }
    return "Hardware";
}

std::string trimCopyForPath(const std::string &value) {
    size_t begin = 0;
    while (begin < value.size() && std::isspace(static_cast<unsigned char>(value[begin])) != 0) {
        ++begin;
    }
    size_t end = value.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
        --end;
    }
    return value.substr(begin, end - begin);
}

std::string toLowerCopy(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

bool textContainsInsensitive(const std::string &text, const std::string &needle) {
    return toLowerCopy(text).find(toLowerCopy(needle)) != std::string::npos;
}

int recommendedRealtimeVp9Threads(int width, int height) {
    const unsigned int cores = std::max(1u, std::thread::hardware_concurrency());
    int threads = cores <= 2 ? 1 : std::clamp(static_cast<int>(cores / 2), 2, 8);
    const int64_t pixels = static_cast<int64_t>(std::max(1, width)) * static_cast<int64_t>(std::max(1, height));
    if (pixels <= 1280LL * 720LL) {
        threads = std::min(threads, 4);
    }
    return std::max(1, threads);
}

std::filesystem::path normalizeFfmpegCandidate(std::filesystem::path candidate) {
    if (candidate.empty()) {
        return {};
    }
    std::error_code ec;
    if (std::filesystem::is_directory(candidate, ec)) {
        candidate /= "ffmpeg.exe";
    }
    if (!candidate.has_extension() &&
        (candidate.filename().string() == "ffmpeg" ||
         candidate.filename().string() == "ffmpeg.exe")) {
#ifdef _WIN32
        candidate += ".exe";
#endif
    }
    if (!candidate.is_absolute()) {
        candidate = std::filesystem::absolute(candidate, ec);
    }
    return candidate;
}

bool existingRegularFile(const std::filesystem::path &path) {
    std::error_code ec;
    return !path.empty() &&
           std::filesystem::exists(path, ec) &&
           std::filesystem::is_regular_file(path, ec);
}

std::filesystem::path firstExistingFfmpegPath(const std::vector<std::filesystem::path> &candidates) {
    std::vector<std::string> seen;
    for (const auto &rawCandidate : candidates) {
        const std::filesystem::path candidate = normalizeFfmpegCandidate(rawCandidate);
        if (candidate.empty()) {
            continue;
        }
        std::string key = candidate.lexically_normal().string();
        std::transform(key.begin(), key.end(), key.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
        if (std::find(seen.begin(), seen.end(), key) != seen.end()) {
            continue;
        }
        seen.push_back(key);
        if (existingRegularFile(candidate)) {
            return candidate;
        }
    }
    return {};
}

std::filesystem::path executableDirectory() {
#ifdef _WIN32
    wchar_t modulePathWide[MAX_PATH] = {};
    const DWORD modulePathLen = GetModuleFileNameW(nullptr, modulePathWide, MAX_PATH);
    if (modulePathLen > 0 && modulePathLen < MAX_PATH) {
        return std::filesystem::path(modulePathWide).parent_path();
    }
#endif
    std::error_code ec;
    return std::filesystem::current_path(ec);
}

bool envFlagEnabled(const char *name) {
    const char *value = std::getenv(name);
    if (!value || !*value) {
        return false;
    }
    const std::string lower = toLowerCopy(trimCopyForPath(value));
    return lower == "1" || lower == "true" || lower == "yes" || lower == "on";
}

std::filesystem::path resolveFfmpegPathImpl(const std::string &configuredPath) {
    const std::string configured = trimCopyForPath(configuredPath);
    if (!configured.empty()) {
        return firstExistingFfmpegPath({configured});
    }

    const std::filesystem::path moduleDir = executableDirectory();
    std::filesystem::path bundled = firstExistingFfmpegPath({
        moduleDir / "ffmpeg" / "bin" / "ffmpeg.exe",
        moduleDir / "ffmpeg.exe"
    });
    if (!bundled.empty()) {
        return bundled;
    }

    const char *envPath = std::getenv("VERSUS_FFMPEG_PATH");
    if (envPath && *envPath) {
        std::filesystem::path envCandidate = firstExistingFfmpegPath({envPath});
        if (!envCandidate.empty()) {
            return envCandidate;
        }
    }

    if (!envFlagEnabled("VERSUS_ALLOW_SYSTEM_FFMPEG")) {
        return {};
    }

    envPath = std::getenv("FFMPEG_PATH");
    if (envPath && *envPath) {
        std::filesystem::path envCandidate = firstExistingFfmpegPath({envPath});
        if (!envCandidate.empty()) {
            return envCandidate;
        }
    }
    envPath = std::getenv("FFMPEG_EXE");
    if (envPath && *envPath) {
        std::filesystem::path envCandidate = firstExistingFfmpegPath({envPath});
        if (!envCandidate.empty()) {
            return envCandidate;
        }
    }
#ifdef _WIN32
    wchar_t searchResult[MAX_PATH] = {};
    const DWORD searchLen = SearchPathW(nullptr, L"ffmpeg.exe", nullptr, MAX_PATH, searchResult, nullptr);
    if (searchLen > 0 && searchLen < MAX_PATH) {
        return firstExistingFfmpegPath({std::filesystem::path(searchResult)});
    }
#endif
    return {};
}

bool isBundledFfmpegPath(const std::filesystem::path &path) {
    if (path.empty()) {
        return false;
    }
    const std::filesystem::path moduleDir = executableDirectory();
    const std::string normalized = toLowerCopy(path.lexically_normal().string());
    return normalized == toLowerCopy((moduleDir / "ffmpeg" / "bin" / "ffmpeg.exe").lexically_normal().string()) ||
           normalized == toLowerCopy((moduleDir / "ffmpeg.exe").lexically_normal().string());
}

#ifdef _WIN32
std::wstring utf8ToWideForCommand(const std::string &value) {
    if (value.empty()) {
        return {};
    }
    const int len = MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, nullptr, 0);
    if (len <= 0) {
        return std::wstring(value.begin(), value.end());
    }
    std::wstring wide(static_cast<size_t>(len - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, wide.data(), len);
    return wide;
}

std::wstring quoteCommandArgForShell(const std::wstring &arg) {
    if (arg.empty()) {
        return L"\"\"";
    }
    bool needsQuotes = false;
    for (wchar_t ch : arg) {
        if (std::iswspace(ch) || ch == L'"') {
            needsQuotes = true;
            break;
        }
    }
    if (!needsQuotes) {
        return arg;
    }
    std::wstring quoted = L"\"";
    int backslashes = 0;
    for (wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
            continue;
        }
        if (ch == L'"') {
            quoted.append(static_cast<size_t>(backslashes * 2 + 1), L'\\');
            quoted.push_back(L'"');
            backslashes = 0;
            continue;
        }
        if (backslashes > 0) {
            quoted.append(static_cast<size_t>(backslashes), L'\\');
            backslashes = 0;
        }
        quoted.push_back(ch);
    }
    if (backslashes > 0) {
        quoted.append(static_cast<size_t>(backslashes * 2), L'\\');
    }
    quoted.push_back(L'"');
    return quoted;
}

struct CommandCaptureResult {
    std::string output;
    bool started = false;
    bool timedOut = false;
    int exitCode = -1;
};

constexpr DWORD kFfmpegProbeTimeoutMs = 3000;
constexpr size_t kFfmpegProbeMaximumOutputBytes = 2 * 1024 * 1024;

void drainCommandPipe(HANDLE readPipe, std::string &output) {
    std::array<char, 4096> buffer{};
    while (true) {
        DWORD available = 0;
        if (!PeekNamedPipe(readPipe, nullptr, 0, nullptr, &available, nullptr) || available == 0) {
            return;
        }
        DWORD bytesRead = 0;
        const DWORD bytesToRead = std::min<DWORD>(available, static_cast<DWORD>(buffer.size()));
        if (!ReadFile(readPipe, buffer.data(), bytesToRead, &bytesRead, nullptr) || bytesRead == 0) {
            return;
        }
        if (output.size() < kFfmpegProbeMaximumOutputBytes) {
            const size_t remaining = kFfmpegProbeMaximumOutputBytes - output.size();
            output.append(buffer.data(), std::min<size_t>(bytesRead, remaining));
        }
    }
}

CommandCaptureResult runCommandCapture(const std::filesystem::path &exe,
                                       const std::vector<std::string> &args) {
    CommandCaptureResult result;
    std::wstring command = quoteCommandArgForShell(exe.wstring());
    for (const auto &arg : args) {
        command.push_back(L' ');
        command += quoteCommandArgForShell(utf8ToWideForCommand(arg));
    }

    SECURITY_ATTRIBUTES pipeAttributes{};
    pipeAttributes.nLength = sizeof(pipeAttributes);
    pipeAttributes.bInheritHandle = TRUE;
    HANDLE readPipe = nullptr;
    HANDLE writePipe = nullptr;
    if (!CreatePipe(&readPipe, &writePipe, &pipeAttributes, 0)) {
        return result;
    }
    if (!SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0)) {
        CloseHandle(readPipe);
        CloseHandle(writePipe);
        return result;
    }
    HANDLE nullInput = CreateFileW(
        L"NUL",
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        &pipeAttributes,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (nullInput == INVALID_HANDLE_VALUE) {
        CloseHandle(readPipe);
        CloseHandle(writePipe);
        return result;
    }

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = nullInput;
    startup.hStdOutput = writePipe;
    startup.hStdError = writePipe;
    PROCESS_INFORMATION process{};
    const BOOL created = CreateProcessW(
        exe.c_str(),
        command.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &startup,
        &process);
    CloseHandle(writePipe);
    CloseHandle(nullInput);
    if (!created) {
        CloseHandle(readPipe);
        return result;
    }

    result.started = true;
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(kFfmpegProbeTimeoutMs);
    while (true) {
        drainCommandPipe(readPipe, result.output);
        const DWORD waitResult = WaitForSingleObject(process.hProcess, 25);
        if (waitResult == WAIT_OBJECT_0 || waitResult == WAIT_FAILED) {
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            result.timedOut = true;
            TerminateProcess(process.hProcess, 1);
            WaitForSingleObject(process.hProcess, 1000);
            break;
        }
    }
    drainCommandPipe(readPipe, result.output);
    DWORD exitCode = 0;
    if (GetExitCodeProcess(process.hProcess, &exitCode)) {
        result.exitCode = static_cast<int>(exitCode);
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    CloseHandle(readPipe);
    return result;
}
#else
struct CommandCaptureResult {
    std::string output;
    bool started = false;
    bool timedOut = false;
    int exitCode = -1;
};

CommandCaptureResult runCommandCapture(const std::filesystem::path &, const std::vector<std::string> &) {
    return {};
}
#endif

std::mutex completedProbeMutex;
std::deque<std::pair<std::string, FfmpegProbeInfo>> completedProbes;

FfmpegProbeInfo rememberCompletedProbe(const std::string &configuredPath, FfmpegProbeInfo info) {
    const std::string key = trimCopyForPath(configuredPath);
    std::lock_guard<std::mutex> lock(completedProbeMutex);
    completedProbes.erase(std::remove_if(completedProbes.begin(), completedProbes.end(),
        [&key](const auto &entry) { return entry.first == key; }), completedProbes.end());
    completedProbes.emplace_front(key, info);
    if (completedProbes.size() > 8) {
        completedProbes.pop_back();
    }
    return info;
}

FfmpegProbeInfo probeFfmpegImpl(const std::string &configuredPath) {
    FfmpegProbeInfo info;
    const std::filesystem::path resolved = resolveFfmpegPathImpl(configuredPath);
    info.userOverride = !trimCopyForPath(configuredPath).empty();
    if (resolved.empty()) {
        info.error = info.userOverride
            ? "Configured FFmpeg path was not found"
            : "FFmpeg was not found";
        return rememberCompletedProbe(configuredPath, info);
    }

    info.resolved = true;
    info.path = resolved.string();
    info.bundled = isBundledFfmpegPath(resolved);

    struct ProbeCacheEntry {
        bool valid = false;
        std::string key;
        std::filesystem::file_time_type modified{};
        std::chrono::steady_clock::time_point probedAt{};
        FfmpegProbeInfo info;
    };
    static std::mutex probeCacheMutex;
    static ProbeCacheEntry probeCache;
    std::error_code modifiedError;
    const auto modified = std::filesystem::last_write_time(resolved, modifiedError);
    const std::string cacheKey =
        (info.userOverride ? "user:" : "auto:") + toLowerCopy(resolved.lexically_normal().string());
    const auto probeNow = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> cacheLock(probeCacheMutex);
    if (probeCache.valid &&
        probeCache.key == cacheKey &&
        !modifiedError &&
        probeCache.modified == modified &&
        (probeNow - probeCache.probedAt) < std::chrono::seconds(60)) {
        return rememberCompletedProbe(configuredPath, probeCache.info);
    }
    const auto cacheAndReturn = [&](FfmpegProbeInfo completed) {
        probeCache.valid = !modifiedError;
        probeCache.key = cacheKey;
        probeCache.modified = modified;
        probeCache.probedAt = probeNow;
        probeCache.info = completed;
        return rememberCompletedProbe(configuredPath, completed);
    };

    const CommandCaptureResult versionProbe = runCommandCapture(resolved, {"-hide_banner", "-version"});
    if (!versionProbe.started) {
        info.error = "FFmpeg probe failed";
        return cacheAndReturn(info);
    }
    if (versionProbe.timedOut) {
        info.error = "FFmpeg version probe timed out";
        return cacheAndReturn(info);
    }
    if (versionProbe.exitCode != 0 || versionProbe.output.empty()) {
        info.error = "FFmpeg version probe failed";
        return cacheAndReturn(info);
    }
    const CommandCaptureResult encoderProbe = runCommandCapture(resolved, {"-hide_banner", "-encoders"});
    if (!encoderProbe.started) {
        info.error = "FFmpeg encoder probe failed";
        return cacheAndReturn(info);
    }
    if (encoderProbe.timedOut) {
        info.error = "FFmpeg encoder probe timed out";
        return cacheAndReturn(info);
    }
    if (encoderProbe.exitCode != 0 || encoderProbe.output.empty()) {
        info.error = "FFmpeg encoder probe failed";
        return cacheAndReturn(info);
    }

    std::istringstream versionStream(versionProbe.output);
    std::string line;
    if (std::getline(versionStream, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
            line.pop_back();
        }
        info.version = line;
    }
    versionStream.clear();
    versionStream.str(versionProbe.output);
    while (std::getline(versionStream, line)) {
        if (line.rfind("configuration:", 0) == 0) {
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
                line.pop_back();
            }
            info.configuration = line;
            break;
        }
    }

    info.hasLibvpxVp9 = textContainsInsensitive(encoderProbe.output, "libvpx-vp9");
    info.gplEnabled = textContainsInsensitive(info.configuration, "--enable-gpl");
    info.nonfreeEnabled = textContainsInsensitive(info.configuration, "--enable-nonfree");
    return cacheAndReturn(info);
}

void fillBgraOpaqueColor(uint8_t *dst,
                         int dstW,
                         int dstH,
                         int dstStride,
                         uint8_t blue,
                         uint8_t green,
                         uint8_t red) {
    if (!dst || dstW <= 0 || dstH <= 0 || dstStride < (dstW * 4)) {
        return;
    }

    const size_t rowSize = static_cast<size_t>(dstW) * 4;
    for (int y = 0; y < dstH; ++y) {
        uint8_t *row = dst + static_cast<size_t>(y) * dstStride;
        for (int x = 0; x < dstW; ++x) {
            row[x * 4 + 0] = blue;
            row[x * 4 + 1] = green;
            row[x * 4 + 2] = red;
            row[x * 4 + 3] = 255;
        }
    }
}

void fillBgraOpaqueBlack(uint8_t *dst, int dstW, int dstH, int dstStride) {
    fillBgraOpaqueColor(dst, dstW, dstH, dstStride, 0, 0, 0);
}

void getAspectPaddingColor(const EncoderConfig &config, uint8_t &blue, uint8_t &green, uint8_t &red) {
    if (config.alphaBackgroundMode == AlphaBackgroundMode::None) {
        blue = 0;
        green = 0;
        red = 0;
        return;
    }
    blue = config.alphaBackgroundBlue;
    green = config.alphaBackgroundGreen;
    red = config.alphaBackgroundRed;
}

void blitBgraAspectFit(const uint8_t *src, int srcW, int srcH, int srcStride,
                       uint8_t *dst, int dstW, int dstH, int dstStride,
                       const EncoderConfig &config) {
    uint8_t padB = 0;
    uint8_t padG = 0;
    uint8_t padR = 0;
    getAspectPaddingColor(config, padB, padG, padR);

    if (!dst || dstW <= 0 || dstH <= 0 || dstStride < (dstW * 4)) {
        return;
    }

    if (!src || srcW <= 0 || srcH <= 0 || srcStride < (srcW * 4)) {
        fillBgraOpaqueColor(dst, dstW, dstH, dstStride, padB, padG, padR);
        return;
    }

    const AspectFitRect fit = computeAspectFitRect(srcW, srcH, dstW, dstH);
    if (fit.width <= 0 || fit.height <= 0) {
        fillBgraOpaqueColor(dst, dstW, dstH, dstStride, padB, padG, padR);
        return;
    }

    if (fit.x == 0 && fit.y == 0 &&
        fit.width == dstW && fit.height == dstH &&
        srcW == dstW && srcH == dstH) {
        const size_t rowBytes = static_cast<size_t>(dstW) * 4;
        for (int y = 0; y < dstH; ++y) {
            const uint8_t *srcRow = src + static_cast<size_t>(y) * srcStride;
            uint8_t *dstRow = dst + static_cast<size_t>(y) * dstStride;
            std::memcpy(dstRow, srcRow, rowBytes);
        }
        return;
    }

    fillBgraOpaqueColor(dst, dstW, dstH, dstStride, padB, padG, padR);

    // Downscaling gameplay/text with nearest-neighbor produces visible aliasing.
    // Fit the full source into the target so aspect-ratio changes do not crop gameplay.
    thread_local std::vector<int> x0Map;
    thread_local std::vector<int> x1Map;
    thread_local std::vector<int> y0Map;
    thread_local std::vector<int> y1Map;
    thread_local std::vector<uint16_t> xWeightMap;
    thread_local std::vector<uint16_t> yWeightMap;

    x0Map.resize(static_cast<size_t>(fit.width));
    x1Map.resize(static_cast<size_t>(fit.width));
    xWeightMap.resize(static_cast<size_t>(fit.width));
    y0Map.resize(static_cast<size_t>(fit.height));
    y1Map.resize(static_cast<size_t>(fit.height));
    yWeightMap.resize(static_cast<size_t>(fit.height));

    const auto buildAxisMap = [](int sourceExtent,
                                 int targetExtent,
                                 std::vector<int> &lowMap,
                                 std::vector<int> &highMap,
                                 std::vector<uint16_t> &weightMap) {
        const double scale = static_cast<double>(sourceExtent) / std::max(1, targetExtent);
        const int maxCoord = sourceExtent - 1;

        for (int i = 0; i < targetExtent; ++i) {
            double srcPos = ((static_cast<double>(i) + 0.5) * scale) - 0.5;
            int low = static_cast<int>(std::floor(srcPos));
            double frac = srcPos - low;

            if (low < 0) {
                low = 0;
                frac = 0.0;
            } else if (low >= maxCoord) {
                low = maxCoord;
                frac = 0.0;
            }

            const int high = std::min(low + 1, maxCoord);
            const int weight = std::clamp(static_cast<int>(std::lround(frac * 256.0)), 0, 256);
            lowMap[static_cast<size_t>(i)] = low;
            highMap[static_cast<size_t>(i)] = high;
            weightMap[static_cast<size_t>(i)] = static_cast<uint16_t>(weight);
        }
    };

    buildAxisMap(srcW, fit.width, x0Map, x1Map, xWeightMap);
    buildAxisMap(srcH, fit.height, y0Map, y1Map, yWeightMap);

    for (int y = 0; y < fit.height; ++y) {
        const int srcY0 = y0Map[static_cast<size_t>(y)];
        const int srcY1 = y1Map[static_cast<size_t>(y)];
        const int wy = yWeightMap[static_cast<size_t>(y)];
        const int invWy = 256 - wy;
        const uint8_t *srcRow0 = src + static_cast<size_t>(srcY0) * srcStride;
        const uint8_t *srcRow1 = src + static_cast<size_t>(srcY1) * srcStride;
        uint8_t *dstRow = dst + static_cast<size_t>(fit.y + y) * dstStride + static_cast<size_t>(fit.x) * 4;

        for (int x = 0; x < fit.width; ++x) {
            const int srcX0 = x0Map[static_cast<size_t>(x)];
            const int srcX1 = x1Map[static_cast<size_t>(x)];
            const int wx = xWeightMap[static_cast<size_t>(x)];
            const int invWx = 256 - wx;
            const uint8_t *p00 = srcRow0 + static_cast<size_t>(srcX0) * 4;
            const uint8_t *p01 = srcRow0 + static_cast<size_t>(srcX1) * 4;
            const uint8_t *p10 = srcRow1 + static_cast<size_t>(srcX0) * 4;
            const uint8_t *p11 = srcRow1 + static_cast<size_t>(srcX1) * 4;
            uint8_t *dstPixel = dstRow + static_cast<size_t>(x) * 4;

            for (int c = 0; c < 4; ++c) {
                const int top = p00[c] * invWx + p01[c] * wx;
                const int bottom = p10[c] * invWx + p11[c] * wx;
                dstPixel[c] = static_cast<uint8_t>((top * invWy + bottom * wy + 32768) >> 16);
            }
        }
    }
}

}  // namespace

// F102: the accessor, not a second scale. `blitBgraAspectFit` keeps its internal
// linkage and this forwards to it, so there is exactly one implementation of the
// arithmetic and the fallback path cannot drift from the fused pass's reference.
void scaleBgraAspectFit(const uint8_t *src, int srcW, int srcH, int srcStride,
                        uint8_t *dst, int dstW, int dstH, int dstStride,
                        const EncoderConfig &config) {
    blitBgraAspectFit(src, srcW, srcH, srcStride, dst, dstW, dstH, dstStride, config);
}

namespace detail {

int externalFfmpegBufferSizeKbps(int maxRateKbps) {
    // Twice the ceiling, the historical depth: see the header for why the
    // narrower 1.5x/1x-of-the-requested-bitrate rule was backed out.
    return maxRateKbps * 2;
}

int externalFfmpegMaxRateKbps(int requestedBitrateKbps) {
    // Truncating integer arithmetic on purpose, and the same expression the
    // EncoderConfig callers compute for maxBitrate. 8000 is the crossover:
    // below it `+4000` wins, above it `(bitrate * 3) / 2` does.
    return std::max(requestedBitrateKbps + 4000, (requestedBitrateKbps * 3) / 2);
}

std::vector<std::string> buildExternalFfmpegArgs(const ExternalFfmpegArgsRequest &request) {
    const int bufferSize = externalFfmpegBufferSizeKbps(request.maxBitrateKbps);
    const std::string &encoderName = request.encoderName;

    const char *inputPixelFormat =
        request.inputIsGray ? "gray" : (request.inputIsNv12 ? "nv12" : "bgra");
    const std::vector<std::string> &extraArgs = request.customOptions;
    const bool customVideoPipeline = std::any_of(extraArgs.begin(), extraArgs.end(), [](const std::string &arg) {
        const auto option = normalizeFfmpegOption(arg);
        return option.valid && (option.name == "vf" || option.name == "filter" ||
            option.name == "filter_complex" || option.name == "filter_complex_script" ||
            option.name == "filter_script" || option.name == "init_hw_device" ||
            option.name == "filter_hw_device" || option.name == "pix_fmt" ||
            option.name == "c" || option.name == "codec" || option.name == "vcodec");
    });
    const bool qsvHardwareUpload = encoderName == "h264_qsv" && !customVideoPipeline;

    std::vector<std::string> args = {
        "-hide_banner",
        "-loglevel", "error",
        "-nostats",
        // Keep the frame consumed by rawvideo stream analysis. nobuffer
        // discards it, delaying startup until a second input arrives and
        // shifting the FIFO input-PTS/output-packet association by a frame.
        "-f", "rawvideo",
        "-pix_fmt", inputPixelFormat,
        "-video_size", std::to_string(request.width) + "x" + std::to_string(request.height),
        "-framerate", std::to_string(request.frameRate),
        "-i", "-",
        "-an",
        "-c:v", encoderName,
        "-b:v", std::to_string(request.bitrateKbps) + "k",
        "-maxrate", std::to_string(request.maxBitrateKbps) + "k",
        "-bufsize", std::to_string(bufferSize) + "k",
    };
    if (qsvHardwareUpload) {
        // Pool raw decoder input before hardware upload. Direct raw-frame
        // upload still grows driver memory on affected Intel drivers; a
        // software copy alone does not replace hardware surface allocation.
        // A dynamic upload pool uses individual textures: fixed render-target
        // texture arrays fail creation on these same devices (E_INVALIDARG).
        args.insert(args.begin(), {"-init_hw_device", "d3d11va=gcIntel:,vendor_id=0x8086",
                                  "-init_hw_device", "qsv=gcQsv@gcIntel",
                                  "-filter_hw_device", "gcQsv"});
        args.insert(args.end(), {"-vf",
            "copy,setparams=range=limited:color_primaries=bt709:color_trc=iec61966-2-1:colorspace=smpte170m,hwupload"});
        spdlog::info("[FFmpegEncoder] QSV H.264 uses dynamic D3D11 hardware upload");
    }
    // VP9 uses -g 1 (all-keyframes) for sync-safe streaming; other codecs use GOP-based keyframes.
    if (request.codec != VideoCodec::VP9) {
        args.push_back("-g");
        args.push_back(std::to_string(request.gop));
        args.push_back("-force_key_frames");
        // The first post-preparation input must start a new prediction
        // chain. Preparation frames are never sent to a receiver.
        args.push_back(request.handoverPrimingFrames > 0
            ? "expr:eq(n,8)+gte(t,n_forced*2.5)"
            : "expr:gte(t,n_forced*2.5)");
    }
    if (encoderName.find("_nvenc") != std::string::npos) {
        args.push_back("-preset");
        // The legacy llhq alias is not exposed by newer AV1 NVENC builds.
        // p4 plus the low-latency tune is the supported cross-codec equivalent.
        args.push_back("p4");
        args.push_back("-tune");
        args.push_back("ll");
        args.push_back("-zerolatency");
        args.push_back("1");
        // `-delay` defaults to INT_MAX on every NVENC encoder, which lets the
        // driver decide how many frames to hold. Measured 2026-10-11 at
        // 3840x1080/60 with these arguments: without it the packet for a frame
        // arrives two frame intervals after the frame was written, on
        // h264_nvenc and av1_nvenc alike; with `-delay 0`, immediately. H.264
        // alone used to get it, so the AV1 and HEVC paths carried two frames of
        // sender-side latency before the network.
        if (request.lowLatency && request.bFrames == 0) {
            args.insert(args.end(), {"-delay", "0"});
        }
        args.push_back("-rc");
        args.push_back("cbr");
        args.push_back("-strict_gop");
        args.push_back("1");
        args.push_back("-rc-lookahead");
        args.push_back("0");
        args.push_back("-bf");
        args.push_back(std::to_string(request.bFrames));
        // Adaptive quantisation is off by default in NVENC. It redistributes
        // bits toward flat regions, costs no frame delay (it is not a lookahead
        // feature), and -aq-strength already sits at its default of 8.
        args.push_back("-spatial-aq");
        args.push_back("1");
        if (request.codec == VideoCodec::H264 || request.codec == VideoCodec::H265) {
            args.push_back("-forced-idr");
            args.push_back("1");
            args.push_back("-aud");
            args.push_back("1");
        }
    } else if (encoderName.find("_qsv") != std::string::npos) {
        // Raw elementary output is correlated with input PTS in FIFO order.
        // QSV permits B frames by default; reordering breaks that mapping.
        args.insert(args.end(), {"-bf", "0", "-async_depth", "1"});
        if (request.codec == VideoCodec::H264 || request.codec == VideoCodec::H265) {
            args.insert(args.end(), {"-forced_idr", "1"});
        }
    } else if (encoderName.find("_amf") != std::string::npos) {
        const auto amfArgs = amfEncoderArgs(request.codec);
        args.insert(args.end(), amfArgs.begin(), amfArgs.end());
    } else if (encoderName == "libaom-av1") {
        args.push_back("-cpu-used");
        args.push_back("6");
        args.push_back("-row-mt");
        args.push_back("1");
        args.push_back("-lag-in-frames");
        args.push_back("0");
    } else if (encoderName == "libvpx-vp9") {
        // Real-time low-latency VP9 settings.
        // Use all-keyframes so viewers can recover without relying on RTCP PLI handling.
        // Match minrate to bitrate and maxrate to select libvpx CBR.
        const int vp9Threads = recommendedRealtimeVp9Threads(request.width, request.height);
        spdlog::info("[FFmpegEncoder] libvpx-vp9 realtime threads={} row-mt=1 tile-columns=2 tile-rows=1 frame-parallel=1",
                     vp9Threads);
        args.push_back("-deadline");
        args.push_back("realtime");
        args.push_back("-cpu-used");
        args.push_back("8");
        args.push_back("-threads");
        args.push_back(std::to_string(vp9Threads));
        args.push_back("-lag-in-frames");
        args.push_back("0");
        args.push_back("-row-mt");
        args.push_back("1");
        args.push_back("-tile-columns");
        args.push_back("2");
        args.push_back("-tile-rows");
        args.push_back("1");
        args.push_back("-frame-parallel");
        args.push_back("1");
        if (!request.requireEveryFrameKeyframe) {
            // Ordinary VP9 keeps the historical all-keyframe default, but
            // advanced users may override it below. Protected alpha mode
            // appends its non-overrideable contract after custom options.
            args.push_back("-g");
            args.push_back("1");
            args.push_back("-keyint_min");
            args.push_back("1");
        }
        args.push_back("-minrate");
        args.push_back(std::to_string(request.bitrateKbps) + "k");
        // Every default VP9 frame is intra. libvpx's keyframe boost must
        // not repeatedly exceed the average per-frame CBR budget. This
        // limits the frame target, not the exact encoded packet size.
        args.push_back("-max-intra-rate");
        args.push_back("100");
    }

    if (request.codec == VideoCodec::AV1) {
        if (request.enableAlpha && !request.hardwareEncoder) {
            args.push_back("-pix_fmt");
            args.push_back("yuva420p");
        } else {
            if (request.enableAlpha && request.hardwareEncoder) {
                spdlog::warn("[FFmpegEncoder] Alpha workflow requested but AV1 hardware encoders do not preserve alpha");
            }
            // The rawvideo input side is already nv12, and every AV1 hardware
            // encoder here accepts nv12 directly, so asking for yuv420p only
            // inserts an nv12->yuv420p swscale conversion on every frame.
            args.push_back("-pix_fmt");
            args.push_back(request.hardwareEncoder ? "nv12" : "yuv420p");
        }
    } else if (request.codec == VideoCodec::VP9) {
        args.push_back("-pix_fmt");
        args.push_back("yuv420p");
        if (request.enableAlpha) {
            // Alpha encoder: full color range so Y=0 maps to transparent and Y=255 to opaque.
            // FFmpeg expects the CLI token "pc" here rather than "full".
            args.push_back("-color_range");
            args.push_back("pc");
        }
    } else {
        // The rawvideo input side is nv12. Every H.264/HEVC hardware encoder
        // named here takes it directly, but the software encoders the bundle
        // carries (libopenh264, libkvazaar) support yuv420p only, and naming
        // nv12 for them makes FFmpeg auto-select the format with a warning on
        // every launch. Same rule as the AV1 branch above.
        args.push_back("-pix_fmt");
        args.push_back(qsvHardwareUpload ? "qsv" : (request.hardwareEncoder ? "nv12" : "yuv420p"));
    }

    if (request.inputIsNv12) {
        // convertBGRAtoNV12 produces limited-range BT.601 from SDR sRGB.
        // Untagged HD streams may be decoded as BT.709, shifting colors.
        args.insert(args.end(), {"-colorspace", "smpte170m",
                                 "-color_primaries", "bt709",
                                 "-color_trc", "iec61966-2-1",
                                 "-color_range", "tv"});
    }

    if (request.codec == VideoCodec::VP9 && request.requireEveryFrameKeyframe) {
        auto protectedOptions = appendProtectedVp9Options(
            std::move(args),
            extraArgs);
        args = std::move(protectedOptions.args);
        for (const auto &rejected : protectedOptions.rejectedOptions) {
            spdlog::warn(
                "[FFmpegEncoder] Ignoring VP9 option '{}' because dual-track alpha requires libvpx-vp9, zero lag, and every frame to be a keyframe",
                rejected);
        }
    } else {
        args.insert(args.end(), extraArgs.begin(), extraArgs.end());
    }
    if (request.codec == VideoCodec::H264) {
        args.push_back("-bsf:v");
        args.push_back("h264_metadata=aud=insert,dump_extra=freq=keyframe");
        args.push_back("-f");
        args.push_back("h264");
    } else if (request.codec == VideoCodec::H265) {
        args.push_back("-bsf:v");
        args.push_back("hevc_metadata=aud=insert");
        args.push_back("-f");
        args.push_back("hevc");
    } else if (request.codec == VideoCodec::AV1 || request.codec == VideoCodec::VP9) {
        args.push_back("-f");
        args.push_back("ivf");
    }
    args.push_back("-");
    return args;
}

}  // namespace detail

// The warm-up probe's frame shape. Must match the LIVE frame format because it
// goes through the same prepareInputBuffer: a BGRA probe accepted by an ARGB32-
// negotiated encoder masked a 0-bitrate run. Lives here (CapturedFrame is only
// forward-declared in the header) so the format choice can be gated.
//
// externalInputIsGray is the encoder's own VP9 alpha-track state, passed in
// rather than re-derived; Gray takes precedence because that encoder is fed Gray
// whatever the packing state. ProbeFrameShape::format is an int because the enum
// lives in window_capture.h.
VideoEncoder::ProbeFrameShape warmupProbeFrame(int width,
                                               int height,
                                               const EncoderConfig &config,
                                               bool externalInputIsGray) {
    const int safeWidth = std::max(1, width);
    const int safeHeight = std::max(1, height);
    VideoEncoder::ProbeFrameShape shape;
    if (externalInputIsGray) {
        shape.format = static_cast<int>(CapturedFrame::Format::Gray);
        shape.stride = safeWidth;
        shape.bytes = static_cast<std::size_t>(safeWidth) * static_cast<std::size_t>(safeHeight);
        return shape;
    }
    if (config.prefersNv12Frames) {
        // A zero-filled frame is a valid NV12 frame (luma 0, chroma 0): the probe
        // proves the encoder emits a packet, not anything about the picture, so no
        // conversion is needed to build one. `nv12FrameBytes` is W x H x 1.5 and is
        // the same figure the live path's size invariant uses, so the two cannot
        // disagree about what a packed frame of this geometry weighs.
        shape.format = static_cast<int>(CapturedFrame::Format::NV12);
        shape.stride = safeWidth;
        shape.bytes = versus::video::nv12FrameBytes(safeWidth, safeHeight);
        return shape;
    }
    shape.format = static_cast<int>(CapturedFrame::Format::BGRA);
    shape.stride = safeWidth * 4;
    shape.bytes = static_cast<std::size_t>(shape.stride) * static_cast<std::size_t>(safeHeight);
    return shape;
}

#ifdef VERSUS_HAS_FFMPEG

class VideoEncoder::Impl {
  public:
    bool initialize(const EncoderConfig &config) {
        config_ = config;
        pendingSourceTimestamps_.clear();
        lastEncodeFailureKind_.store(EncodeFailureKind::None, std::memory_order_relaxed);
        return tryInitEncoder(config_.preferredHardware);
    }

    // This backend encodes in process: it has no pipe and no enqueue queue, so
    // there is nothing for the ingest counters to measure. The seam exists
    // because VideoEncoder::setPipelineDiag forwards to whichever Impl is built.
    void setIngestDiag(versus::diag::PipelineDiag *) {}

    void shutdown() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (codecCtx_) {
            avcodec_free_context(&codecCtx_);
        }
        if (hwDeviceCtx_) {
            av_buffer_unref(&hwDeviceCtx_);
        }
        if (hwFrameCtx_) {
            av_buffer_unref(&hwFrameCtx_);
        }
        if (swsCtx_) {
            sws_freeContext(swsCtx_);
            swsCtx_ = nullptr;
        }
        if (frame_) {
            av_frame_free(&frame_);
        }
        if (hwFrame_) {
            av_frame_free(&hwFrame_);
        }
        if (packet_) {
            av_packet_free(&packet_);
        }
        initialized_ = false;
        pendingSourceTimestamps_.clear();
        setActiveEncoderName("");
        activeCodec_.store(VideoCodec::H264, std::memory_order_relaxed);
        lastEncodeFailureKind_.store(EncodeFailureKind::None, std::memory_order_relaxed);
    }

    bool encode(const CapturedFrame &input,
                EncodedPacket &output,
                int64_t sourceTimestamp) {
        std::lock_guard<std::mutex> lock(mutex_);
        lastEncodeFailureKind_.store(EncodeFailureKind::None, std::memory_order_relaxed);
        if (!initialized_) {
            lastEncodeFailureKind_.store(EncodeFailureKind::InvalidInput, std::memory_order_relaxed);
            return false;
        }
        if (!prepareFrame(input)) {
            lastEncodeFailureKind_.store(EncodeFailureKind::InvalidInput, std::memory_order_relaxed);
            return false;
        }
        const int64_t submittedEncoderPts = frame_->pts;
        int ret = avcodec_send_frame(codecCtx_, useHardware_ ? hwFrame_ : frame_);
        if (ret < 0 && ret != AVERROR(EAGAIN)) {
            lastEncodeFailureKind_.store(EncodeFailureKind::IoFailure, std::memory_order_relaxed);
            return false;
        }
        if (ret >= 0) {
            pendingSourceTimestamps_.emplace_back(submittedEncoderPts, sourceTimestamp);
            while (pendingSourceTimestamps_.size() > 128) {
                pendingSourceTimestamps_.pop_front();
            }
        }
        ret = avcodec_receive_packet(codecCtx_, packet_);
        if (ret < 0) {
            lastEncodeFailureKind_.store(ret == AVERROR(EAGAIN) ? EncodeFailureKind::Timeout
                                                               : EncodeFailureKind::IoFailure,
                                         std::memory_order_relaxed);
            return false;
        }
        output.data.assign(packet_->data, packet_->data + packet_->size);
        output.sourceTimestamp = std::numeric_limits<int64_t>::min();
        const auto sourceTimestamp = std::find_if(
            pendingSourceTimestamps_.begin(),
            pendingSourceTimestamps_.end(),
            [this](const auto &entry) { return entry.first == packet_->pts; });
        if (sourceTimestamp != pendingSourceTimestamps_.end()) {
            output.sourceTimestamp = sourceTimestamp->second;
            pendingSourceTimestamps_.erase(sourceTimestamp);
        }
        output.pts = packet_->pts;
        output.dts = packet_->dts;
        output.isKeyframe = config_.codec == VideoCodec::H264
            ? detail::h264AccessUnitIsKeyframe(output.data)
            : (packet_->flags & AV_PKT_FLAG_KEY) != 0;
        output.codec = config_.codec;
        av_packet_unref(packet_);
        return true;
    }

    void setBitrate(int kbps) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (codecCtx_) {
            codecCtx_->bit_rate = kbps * 1000;
        }
        config_.bitrate = kbps;
    }

    void requestKeyframe() { forceKeyframe_ = true; }
    std::string activeEncoderName() const {
        std::lock_guard<std::mutex> lock(activeEncoderNameMutex_);
        return activeEncoderName_;
    }
    VideoCodec activeCodec() const { return activeCodec_.load(std::memory_order_relaxed); }
    std::string activeCodecName() const { return videoCodecName(activeCodec()); }
    std::string activeInputFormatName() const {
        return useHardware_.load(std::memory_order_relaxed) ? "NV12" : "YUV420P";
    }
    bool isHardwareEncoder() const { return useHardware_.load(std::memory_order_relaxed); }
    EncodeFailureKind lastEncodeFailureKind() const {
        return lastEncodeFailureKind_.load(std::memory_order_relaxed);
    }

  private:
    void setActiveEncoderName(std::string name) {
        std::lock_guard<std::mutex> lock(activeEncoderNameMutex_);
        activeEncoderName_ = std::move(name);
    }

    bool tryInitEncoder(HardwareEncoder hardware) {
        const char *encoderName = "h264_nvenc";
        AVHWDeviceType hwType = AV_HWDEVICE_TYPE_CUDA;

        if (config_.codec == VideoCodec::H265) {
            encoderName = "hevc_nvenc";
        }

        if (hardware == HardwareEncoder::QuickSync) {
            encoderName = (config_.codec == VideoCodec::H265) ? "hevc_qsv" : "h264_qsv";
            hwType = AV_HWDEVICE_TYPE_QSV;
        } else if (hardware == HardwareEncoder::AMF) {
            encoderName = (config_.codec == VideoCodec::H265) ? "hevc_amf" : "h264_amf";
            hwType = AV_HWDEVICE_TYPE_D3D11VA;
        }
        setActiveEncoderName(encoderName);

        const AVCodec *codec = avcodec_find_encoder_by_name(encoderName);
        if (!codec) {
            return false;
        }

        codecCtx_ = avcodec_alloc_context3(codec);
        if (!codecCtx_) {
            return false;
        }

        codecCtx_->width = config_.width;
        codecCtx_->height = config_.height;
        codecCtx_->time_base = {1, config_.frameRate};
        codecCtx_->framerate = {config_.frameRate, 1};
        codecCtx_->bit_rate = config_.bitrate * 1000;
        codecCtx_->gop_size = config_.gopSize;
        codecCtx_->max_b_frames = config_.bFrames;

        useHardware_ = (hardware != HardwareEncoder::None);
        if (useHardware_) {
            if (av_hwdevice_ctx_create(&hwDeviceCtx_, hwType, nullptr, nullptr, 0) < 0) {
                return false;
            }
            codecCtx_->hw_device_ctx = av_buffer_ref(hwDeviceCtx_);
            codecCtx_->pix_fmt = (hwType == AV_HWDEVICE_TYPE_QSV) ? AV_PIX_FMT_QSV : AV_PIX_FMT_NV12;

            hwFrameCtx_ = av_hwframe_ctx_alloc(hwDeviceCtx_);
            if (!hwFrameCtx_) {
                return false;
            }
            auto *framesCtx = reinterpret_cast<AVHWFramesContext *>(hwFrameCtx_->data);
            framesCtx->format = codecCtx_->pix_fmt;
            framesCtx->sw_format = AV_PIX_FMT_NV12;
            framesCtx->width = config_.width;
            framesCtx->height = config_.height;
            framesCtx->initial_pool_size = 4;
            if (av_hwframe_ctx_init(hwFrameCtx_) < 0) {
                return false;
            }
            codecCtx_->hw_frames_ctx = av_buffer_ref(hwFrameCtx_);
        } else {
            codecCtx_->pix_fmt = AV_PIX_FMT_YUV420P;
        }

        if (avcodec_open2(codecCtx_, codec, nullptr) < 0) {
            return false;
        }

        frame_ = av_frame_alloc();
        frame_->format = useHardware_ ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P;
        frame_->width = config_.width;
        frame_->height = config_.height;
        av_frame_get_buffer(frame_, 0);

        if (useHardware_) {
            hwFrame_ = av_frame_alloc();
            av_hwframe_get_buffer(codecCtx_->hw_frames_ctx, hwFrame_, 0);
        }

        packet_ = av_packet_alloc();
        initialized_ = true;
        activeCodec_.store(config_.codec, std::memory_order_relaxed);
        return true;
    }

    bool prepareFrame(const CapturedFrame &input) {
        if (input.format != CapturedFrame::Format::BGRA ||
            input.data.empty() ||
            input.width <= 0 ||
            input.height <= 0 ||
            input.stride < (input.width * 4)) {
            return false;
        }

        const int swsSrcW = std::max(1, config_.width);
        const int swsSrcH = std::max(1, config_.height);
        const size_t paddedSize = static_cast<size_t>(swsSrcW) * static_cast<size_t>(swsSrcH) * 4;
        if (aspectFitInputBuffer_.size() != paddedSize) {
            aspectFitInputBuffer_.resize(paddedSize);
        }
        blitBgraAspectFit(input.data.data(), input.width, input.height, input.stride,
                          aspectFitInputBuffer_.data(), swsSrcW, swsSrcH, swsSrcW * 4, config_);

        if (!swsCtx_ || lastWidth_ != swsSrcW || lastHeight_ != swsSrcH) {
            if (swsCtx_) {
                sws_freeContext(swsCtx_);
            }
            AVPixelFormat dstFmt = useHardware_ ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P;
            swsCtx_ = sws_getContext(
                swsSrcW, swsSrcH, AV_PIX_FMT_BGRA,
                config_.width, config_.height, dstFmt,
                SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (!swsCtx_) {
                return false;
            }
            lastWidth_ = swsSrcW;
            lastHeight_ = swsSrcH;
        }

        const uint8_t *srcSlice[1] = {aspectFitInputBuffer_.data()};
        int srcStride[1] = {swsSrcW * 4};
        sws_scale(swsCtx_, srcSlice, srcStride, 0, swsSrcH, frame_->data, frame_->linesize);
        frame_->pts = frameCount_++;
        if (forceKeyframe_) {
            frame_->pict_type = AV_PICTURE_TYPE_I;
            forceKeyframe_ = false;
        } else {
            frame_->pict_type = AV_PICTURE_TYPE_NONE;
        }

        if (useHardware_) {
            if (av_hwframe_transfer_data(hwFrame_, frame_, 0) < 0) {
                return false;
            }
            hwFrame_->pts = frame_->pts;
        }
        return true;
    }

    EncoderConfig config_{};
    std::mutex mutex_;
    AVCodecContext *codecCtx_ = nullptr;
    AVBufferRef *hwDeviceCtx_ = nullptr;
    AVBufferRef *hwFrameCtx_ = nullptr;
    SwsContext *swsCtx_ = nullptr;
    AVFrame *frame_ = nullptr;
    AVFrame *hwFrame_ = nullptr;
    AVPacket *packet_ = nullptr;
    bool initialized_ = false;
    std::atomic<bool> useHardware_{false};
    bool forceKeyframe_ = false;
    int64_t frameCount_ = 0;
    int lastWidth_ = 0;
    int lastHeight_ = 0;
    std::vector<uint8_t> aspectFitInputBuffer_;
    std::deque<std::pair<int64_t, int64_t>> pendingSourceTimestamps_;
    mutable std::mutex activeEncoderNameMutex_;
    std::string activeEncoderName_;
    std::atomic<VideoCodec> activeCodec_{VideoCodec::H264};
    std::atomic<EncodeFailureKind> lastEncodeFailureKind_{EncodeFailureKind::None};
};

#else

// Windows Media Foundation H264 encoder fallback
#ifdef _WIN32
using Microsoft::WRL::ComPtr;

// Test-only seam for the hand-off's ownership rule (see
// VideoEncoder::testOnlySimulateHandoffMiss): a file-static rather than an Impl
// member, so the hook can be defined outside the Impl's scope and no shipped call
// site can reach it.
namespace {
std::atomic<bool> g_testOnlyHandoffMiss{false};
std::atomic<bool> g_testOnlyHandoffPrefetchedPacket{false};
std::atomic<bool> g_testOnlyForceInProcessMfFailure{false};
std::atomic<bool> g_testOnlyForceExternalVendorFailure{false};
std::atomic<bool> g_testOnlyForceD3d11Unaware{false};

// Why a packed hand-off is impossible, in the same order accept checks, so the
// reason names the FIRST failing condition rather than a later one. Empty means
// possible. Pure so the mapping can be unit-tested without an encoder.
std::string packedZeroCopyUnavailableReasonFor(bool externalChild,
                                               bool inProcessReady,
                                               bool hardware,
                                               bool aware,
                                               bool adoptedDevice,
                                               bool deviceManager,
                                               bool attachFailed,
                                               bool nv12Input) {
    if (externalChild) {
        return "the FFmpeg child cannot take a DXGI surface";
    }
    if (!inProcessReady) {
        return "the in-process transform is not initialised";
    }
    if (!hardware) {
        return "encoder is not a hardware Media Foundation transform";
    }
    if (!aware) {
        return "encoder did not advertise D3D11 awareness (MF_SA_D3D11_AWARE)";
    }
    if (!adoptedDevice) {
        return "no DXGI device was adopted";
    }
    if (attachFailed || !deviceManager) {
        return "DXGI device manager could not be attached";
    }
    if (!nv12Input) {
        return "input type is not NV12";
    }
    return {};
}

detail::AdapterVendors detectAdapterVendors() {
    detail::AdapterVendors vendors;
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf())))) {
        return vendors;
    }
    for (UINT index = 0;; ++index) {
        ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(factory->EnumAdapters1(index, adapter.GetAddressOf()))) {
            break;
        }
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(adapter->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            continue;
        }
        if (desc.VendorId == 0x1002) {
            vendors.amd = true;
        } else if (desc.VendorId == 0x10DE) {
            vendors.nvidia = true;
        } else if (desc.VendorId == 0x8086) {
            vendors.intel = true;
        }
    }
    return vendors;
}
}  // namespace

class VideoEncoder::Impl {
  public:
    std::string activeEncoderName() const {
        std::lock_guard<std::mutex> lock(activeEncoderNameMutex_);
        return activeEncoderName_;
    }
    VideoCodec activeCodec() const { return activeCodec_.load(std::memory_order_relaxed); }
    std::string activeCodecName() const { return videoCodecName(activeCodec()); }
    std::string activeInputFormatName() const {
        if (usingExternalFfmpeg_) {
            if (externalInputIsGray_) {
                return "gray";
            }
            return externalInputIsNv12_ ? "NV12" : "BGRA";
        }
        return subtypeName(inputSubtype_);
    }
    bool isHardwareEncoder() const { return usingHardware_.load(std::memory_order_relaxed); }
    EncodeFailureKind lastEncodeFailureKind() const {
        return lastEncodeFailureKind_.load(std::memory_order_relaxed);
    }
    // The app's ingest sink, forwarded by VideoEncoder::setPipelineDiag. The
    // ingest counters live on that instance rather than here so they render on
    // the same line, and in the same 5s window, as the phase breakdown.
    void setIngestDiag(versus::diag::PipelineDiag *diag) { ingestDiag_ = diag; }

    bool primeHandover(const CapturedFrame &frame) {
        if (handoverPrimingFrames_ != 8 || !usingExternalFfmpeg_ ||
            externalFramesSubmitted_ != 0 || config_.codec != VideoCodec::H264) return false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        handoverFirstLivePacket_ = true;
        for (int i = 0; i < handoverPrimingFrames_; ++i) {
            for (;;) {
                if (std::chrono::steady_clock::now() >= deadline ||
                    WaitForSingleObject(externalProcess_, 0) == WAIT_OBJECT_0 ||
                    !prepareExternalInputFrame(frame)) return false;
                const auto result = enqueueExternalInputFrame(std::move(externalInputBuffer_),
                    std::numeric_limits<int64_t>::min());
                if (result == ExternalEnqueueResult::Queued) {
                    ++externalFramesSubmitted_;
                    break;
                }
                if (result != ExternalEnqueueResult::Backpressure) return false;
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
        // Annex-B framing retains the last access unit until the next AUD.
        // All eight identities are marked discard, including that final unit.
        while (std::chrono::steady_clock::now() < deadline) {
            {
                std::lock_guard<std::mutex> lock(externalIoMutex_);
                EncodedPacket discarded;
                (void)popExternalPacket(discarded);
                if (externalWriterFailed_ || externalReaderFailed_) return false;
                if (externalFramesWritten_ == 8 && externalPacketCount_ > 0 && handoverPrefixKeyframeSeen_) {
                    spdlog::info("[FFmpegEncoder] Prepared handover prefix consumed; all 8 preparation frames excluded from live output");
                    return true;
                }
            }
            if (WaitForSingleObject(externalProcess_, 0) == WAIT_OBJECT_0) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return false;
    }

    // Which codecs need the external FFmpeg child. H.264 keeps its measured
    // route: the in-process MFT unless FFmpeg is forced or an explicit QSV/AMF
    // vendor is requested. AV1/HEVC prefer the in-process MFT once the derivation
    // asks for it, with the same explicit-vendor exception. Everything else
    // (VP8/VP9) has no in-process encoder at all.
    bool initialize(const EncoderConfig &config, bool prepareHandover = false) {
        config_ = config;
        handoverPrimingFrames_ = prepareHandover ? 8 : 0;
        handoverPrefixKeyframeSeen_ = false;
        handoverFirstLivePacket_ = false;
        spdlog::info("[VideoEncoder] Initializing MF encoder {}x{} @{}kbps", config.width, config.height, config.bitrate);
        frameCount_ = 0;
        lastInputTimestamp_ = 0;
        mfPendingSourceTimestamps_.clear();
        lastEncodeFailureKind_.store(EncodeFailureKind::None, std::memory_order_relaxed);
        activeCodec_.store(VideoCodec::H264, std::memory_order_relaxed);

        // Use the vendor FFmpeg pipeline when required by policy (forced FFmpeg,
        // explicit Intel QSV, codecs without MF MFTs, or !preferInProcessMf).
        const bool requireExternalFfmpeg = detail::requiresExternalFfmpeg(config_);
        if (requireExternalFfmpeg && initializeExternalFfmpegNvenc()) {
            initialized_ = true;
            usingHardware_ = externalUsingHardware_;
            setActiveEncoderName(externalEncoderName_);
            activeCodec_.store(config_.codec, std::memory_order_relaxed);
            // Handover initialization validates a discarded real-frame prefix
            // before returning publicly. Other starts retain the probe/clean
            // process isolation contract.
            if (!prepareHandover && !runWarmupProbeAndPrepareLivePipeline()) {
                spdlog::warn("[VideoEncoder] FFmpeg warm-up probe failed");
                shutdownExternalFfmpegNvenc();
                initialized_ = false;
                usingHardware_ = false;
                setActiveEncoderName("");
                activeCodec_.store(VideoCodec::H264, std::memory_order_relaxed);
            } else {
                frameCount_ = 0;
            }
        }
        if (initialized_) {
            spdlog::info("[VideoEncoder] Using {} encoder: {} codec={}",
                         usingHardware_ ? "hardware" : "software",
                         activeEncoderName(),
                         videoCodecName(activeCodec()));
            return true;
        }
        if (requireExternalFfmpeg) {
            spdlog::error("[VideoEncoder] External FFmpeg pipeline is required for codec={} but initialization failed",
                          videoCodecName(config_.codec));
            return false;
        }

        if (!ensureComInitialized()) {
            return false;
        }

        // Media Foundation is process-scoped: one start, never a shutdown. Starting it per encoder
        // and stopping it in shutdownMf() tore the loader out from under the next object built later.
        static const HRESULT mfStart = MFStartup(MF_VERSION);
        HRESULT hr = mfStart;  // the rest of this function reuses hr for its own calls
        if (FAILED(mfStart)) {
            spdlog::error("[VideoEncoder] MFStartup failed hr=0x{:08x}", (unsigned)mfStart);
            releaseCom();
            return false;
        }
        mfStarted_ = true;

        // Applying a successfully started child is the same whether it was the
        // vendor encoder or the Auto loop's software candidate.
        const auto applyExternalChildSuccess = [&]() {
            initialized_ = true;
            usingHardware_ = externalUsingHardware_;
            setActiveEncoderName(externalEncoderName_);
            activeCodec_.store(config_.codec, std::memory_order_relaxed);
            if (!prepareHandover && !runWarmupProbeAndPrepareLivePipeline()) {
                spdlog::warn("[VideoEncoder] FFmpeg warm-up probe failed");
                shutdownExternalFfmpegNvenc();
                initialized_ = false;
                usingHardware_ = false;
                setActiveEncoderName("");
                activeCodec_.store(VideoCodec::H264, std::memory_order_relaxed);
                return false;
            }
            frameCount_ = 0;
            return true;
        };

        // Auto's fallback for a codec whose in-process MFT cannot be created: the
        // FFmpeg child is what shipped before this route existed. The child's
        // vendor-vs-software ordering is NOT chosen here - VideoEncoder::initialize
        // owns the Auto candidate loop (NVENC -> QSV -> AMF -> software) and calls
        // this Impl once per candidate, so invoking software from inside the first
        // candidate would skip the hardware children. Strict selections never
        // cross a category - that rule is unchanged.
        const auto fallbackToExternalChild = [&]() {
            if (!detail::allowsExternalChildFallback(config_)) {
                return false;
            }
            spdlog::warn("[VideoEncoder] No in-process {} MFT; using the FFmpeg child",
                         videoCodecName(config_.codec));
            resetCurrentTransform();
            shutdownCurrentActivation();
            if (config_.codec == VideoCodec::H264) {
                const HardwareEncoder previousHardware = config_.preferredHardware;
                config_.preferredHardware = HardwareEncoder::None;
                if (initializeExternalFfmpegNvenc() && applyExternalChildSuccess()) {
                    // Retain Software in the backend config through fresh-process
                    // reset, bitrate changes, and restarts. Public request stays Auto.
                    shutdownMf();
                    releaseCom();
                    return true;
                }
                shutdownExternalFfmpegNvenc();
                config_.preferredHardware = previousHardware;
                return false;
            }
            if (initializeExternalFfmpegNvenc() && applyExternalChildSuccess()) {
                shutdownMf();
                releaseCom();
                return true;
            }
            return false;
        };

        bool autoHardwareChildAttempted = false;
        const auto tryAutoHardwareChild = [&]() {
            if (autoHardwareChildAttempted) return false;
            autoHardwareChildAttempted = true;
            return initializeAutoHardwareChildFallback(prepareHandover);
        };

        // Test-only: exercise the fallback chain on a host where the MFT exists.
        if (!requireExternalFfmpeg &&
            g_testOnlyForceInProcessMfFailure.load(std::memory_order_relaxed)) {
            spdlog::warn("[VideoEncoder] Test-only: in-process MF failure forced; exercising the fallback");
            if (tryAutoHardwareChild()) {
                return true;
            }
            if (fallbackToExternalChild()) {
                return true;
            }
            shutdownMf();
            releaseCom();
            return false;
        }

        const auto candidates = orderedEncoderCandidates();
        if (candidates.empty()) {
            if (tryAutoHardwareChild()) return true;
            if (fallbackToExternalChild()) return true;
            spdlog::error("[VideoEncoder] No {} encoder found", videoCodecName(config_.codec));
            shutdownMf();
            releaseCom();
            return false;
        }

        HRESULT lastHr = E_FAIL;
        for (const auto &candidate : candidates) {
            // Hardware drivers can provide NVENC/QSV/AMF without registering a
            // hardware MFT (or hardware MFTs can fail activation/warm-up).
            // Preserve working hardware MFTs, but try FFmpeg hardware child
            // fallbacks before spending CPU in software.
            if (!candidate.hardware && tryAutoHardwareChild()) return true;
            resetCurrentTransform();
            shutdownCurrentActivation();
            spdlog::info("[VideoEncoder] Trying {} encoder: {}",
                         candidate.hardware ? "hardware" : "software", candidate.name);

            hr = candidate.activate->ActivateObject(IID_PPV_ARGS(transform_.ReleaseAndGetAddressOf()));
            if (FAILED(hr)) {
                lastHr = hr;
                spdlog::warn("[VideoEncoder] Failed to activate {} encoder '{}' hr=0x{:08x}",
                             candidate.hardware ? "hardware" : "software",
                             candidate.name,
                             static_cast<unsigned>(hr));
                continue;
            }
            activeActivation_ = candidate.activate;

            setActiveEncoderName(candidate.name);
            usingHardware_ = candidate.hardware;
            if (configureTransform()) {
                initialized_ = true;
                if (!runWarmupProbe()) {
                    spdlog::warn("[VideoEncoder] Encoder '{}' failed warm-up probe; trying next candidate", candidate.name);
                    initialized_ = false;
                    resetCurrentTransform();
                    continue;
                }

                // A hardware MFT may need several input samples before its
                // warm-up packet appears. A flush is not a sufficient reset
                // boundary for every vendor implementation: delayed probe
                // output can still arrive after the first live input. Dispose
                // the warmed transform and activate/configure a fresh instance
                // so the live source-identity queue starts with an empty codec.
                spdlog::info(
                    "[VideoEncoder] Replacing warmed Media Foundation encoder '{}' before live input",
                    candidate.name);
                const bool freshPipelineReady =
                    detail::prepareFreshMediaFoundationEncoderAfterWarmup({
                        [this]() {
                            initialized_ = false;
                            resetCurrentTransform();
                        },
                        [&]() {
                            if (!shutdownCurrentActivation()) {
                                lastHr = E_FAIL;
                                spdlog::warn(
                                    "[VideoEncoder] Refusing warmed encoder '{}' because Activate shutdown failed",
                                    candidate.name);
                                return false;
                            }
                            return true;
                        },
                        [&]() {
                            hr = candidate.activate->ActivateObject(
                                IID_PPV_ARGS(transform_.ReleaseAndGetAddressOf()));
                            if (FAILED(hr)) {
                                lastHr = hr;
                                spdlog::warn(
                                    "[VideoEncoder] Failed to reactivate clean encoder '{}' hr=0x{:08x}",
                                    candidate.name,
                                    static_cast<unsigned>(hr));
                                return false;
                            }
                            activeActivation_ = candidate.activate;
                            return true;
                        },
                        [&]() {
                            setActiveEncoderName(candidate.name);
                            usingHardware_ = candidate.hardware;
                            if (!configureTransform()) {
                                spdlog::warn(
                                    "[VideoEncoder] Clean encoder '{}' did not accept the configured media types",
                                    candidate.name);
                                lastHr = E_FAIL;
                                return false;
                            }
                            return true;
                        },
                        [this]() {
                            mfPendingSourceTimestamps_.clear();
                            pendingHaveOutputEvents_ = 0;
                            frameCount_ = 0;
                            lastInputTimestamp_ = 0;
                        },
                    });
                if (!freshPipelineReady) {
                    initialized_ = false;
                    resetCurrentTransform();
                    shutdownCurrentActivation();
                    continue;
                }
                initialized_ = true;

                if (!config_.forceFfmpegNvenc &&
                    config_.explicitEncoderSelection &&
                    config_.preferredHardware == HardwareEncoder::NVENC &&
                    !matchesPreferredHardware(activeEncoderName(), HardwareEncoder::NVENC)) {
                    spdlog::warn(
                        "[VideoEncoder] Requested NVENC but active encoder is '{}'; continuing with Media Foundation path",
                        activeEncoderName());
                }

                frameCount_ = 0;
                // The MF path is no longer H.264-only: the codec decides the
                // output type, so the reported codec must follow it.
                activeCodec_.store(config_.codec, std::memory_order_relaxed);
                spdlog::info("[VideoEncoder] Using {} encoder: {}",
                             usingHardware_ ? "hardware" : "software", activeEncoderName());
                return true;
            }

            spdlog::warn("[VideoEncoder] Encoder '{}' did not accept the configured media types; trying next candidate",
                         candidate.name);
            lastHr = E_FAIL;
        }

        if (tryAutoHardwareChild()) return true;
        if (fallbackToExternalChild()) return true;
        spdlog::error("[VideoEncoder] Failed to initialize any encoder candidate (last hr=0x{:08x})",
                      static_cast<unsigned>(lastHr));
        resetCurrentTransform();
        shutdownCurrentActivation();
        setActiveEncoderName("");
        usingHardware_ = false;
        activeCodec_.store(VideoCodec::H264, std::memory_order_relaxed);
        shutdownMf();
        releaseCom();
        return false;
    }

    bool initializeAutoHardwareChildFallback(bool prepareHandover) {
        // H.265/AV1 Auto FFmpeg child fallback is owned by VideoEncoder::initialize's candidate loop.
        // Keep HardwareEncoder::None excluded: explicit/internal software fallbacks must never probe hardware.
        if (prepareHandover || config_.explicitEncoderSelection ||
            config_.preferredHardware == HardwareEncoder::None ||
            config_.codec != VideoCodec::H264) return false;

        // Enumerate every physical adapter so vendor children are only probed on
        // GPUs present in the system (priority: NVENC -> QuickSync -> AMF).
        const auto vendorOrder = detail::autoH264HardwareChildOrder(detectAdapterVendors());
        if (vendorOrder.empty()) return false;

        resetCurrentTransform();
        shutdownCurrentActivation();
        const HardwareEncoder previousHardware = config_.preferredHardware;
        const auto autoVendorLabel = [](HardwareEncoder hw) {
            switch (hw) {
                case HardwareEncoder::NVENC:
                    return "NVENC";
                case HardwareEncoder::QuickSync:
                    return "QuickSync";
                case HardwareEncoder::AMF:
                    return "AMF";
                default:
                    return "None";
            }
        };

        for (const HardwareEncoder vendor : vendorOrder) {
            config_.preferredHardware = vendor;
            spdlog::info("[VideoEncoder] Auto: no usable H.264 hardware MFT; trying FFmpeg {} before software",
                         autoVendorLabel(vendor));
            if (initializeExternalFfmpegNvenc()) {
                initialized_ = true;
                usingHardware_ = externalUsingHardware_;
                setActiveEncoderName(externalEncoderName_);
                activeCodec_.store(config_.codec, std::memory_order_relaxed);
                // Retain the selected hardware vendor in the backend configuration
                // through fresh-process reset, bitrate changes, and restarts.
                // The public request stays Auto.
                if (runWarmupProbeAndPrepareLivePipeline()) {
                    frameCount_ = 0;
                    shutdownMf();
                    releaseCom();
                    spdlog::info("[VideoEncoder] Auto selected hardware encoder: {}", activeEncoderName());
                    return true;
                }
            }
            shutdownExternalFfmpegNvenc();
            initialized_ = false;
            usingHardware_ = false;
            setActiveEncoderName("");
            activeCodec_.store(VideoCodec::H264, std::memory_order_relaxed);
        }

        config_.preferredHardware = previousHardware;
        spdlog::warn("[VideoEncoder] Auto: FFmpeg hardware child fallbacks unavailable or unhealthy; continuing with software");
        return false;
    }

    void shutdown() {
        shutdownExternalFfmpegNvenc();
        resetCurrentTransform();
        shutdownCurrentActivation();
        // A torn-down transform consumes nothing: the pending confirmation goes with
        // it, and a re-initialised one starts with nothing in flight. The host-level
        // refusal latch is cleared for the same reason it exists - it may have been a
        // transient, an allocation that failed once - and a runtime reconfigure that
        // re-initialises this encoder must be allowed to decide again. If the cause is
        // real it re-latches on the first hand-off and logs once more.
        packedHandoffAwaitingConfirmation_ = false;
        packedTextureRefused_ = false;
        d3d11Aware_ = false;
        shutdownMf();
        releaseCom();
        initialized_ = false;
        usingHardware_ = false;
        setActiveEncoderName("");
        activeCodec_.store(VideoCodec::H264, std::memory_order_relaxed);
        frameCount_ = 0;
        lastInputTimestamp_ = 0;
        mfPendingSourceTimestamps_.clear();
        inputSubtype_ = MFVideoFormat_NV12;
    }


    // The sample clock for both input paths. `frameTimestamp` is the captured
    // frame's own stamp in 100 ns units, or zero when there is none, and returns
    // the Media Foundation sample time with a strictly increasing guarantee;
    // `sampleDuration` receives the interval the sample describes.
    LONGLONG nextSampleTime(int64_t frameTimestamp, LONGLONG &sampleDuration) {
        const LONGLONG frameStep = std::max<LONGLONG>(1, 10000000LL / std::max(1, config_.frameRate));
        LONGLONG timestamp = (frameTimestamp > 0) ? static_cast<LONGLONG>(frameTimestamp)
                                                  : (frameCount_ * frameStep);
        if (lastInputTimestamp_ > 0 && timestamp <= lastInputTimestamp_) {
            timestamp = lastInputTimestamp_ + frameStep;
        }
        sampleDuration = frameStep;
        if (lastInputTimestamp_ > 0) {
            const LONGLONG delta = timestamp - lastInputTimestamp_;
            if (delta > 0 && delta < 10000000LL) {
                sampleDuration = delta;
            }
        }
        lastInputTimestamp_ = timestamp;
        return timestamp;
    }

    // One prepared input sample handed to the transform, and the packet that
    // belongs to it pulled back. Extracted from encode() unchanged so the
    // in-process packed-texture hand-off runs the SAME submit, drain, prefetch and
    // failure accounting: it differs only in whether the sample's buffer is a
    // Media Foundation memory buffer or a DXGI surface over the packer's NV12
    // texture.
    //
    // `inputSample` is borrowed for the duration of the call. `timestamp` is the
    // sample time already set on it, and `sourceTimestamp` the capture identity to
    // attach to whichever packet answers this frame (see takeSubmittedSource).
    // `packetIsForThisSubmission`, when given, is set TRUE only where the packet
    // returned is the one this submission asked for, decided by comparing the packet's
    // own pts with the sample time handed to ProcessInput - not by the mere fact that
    // some packet came back. The transform is async and answers in submission order,
    // so with two output events queued the single prefetch drains one and the
    // post-ProcessInput pull can return the EARLIER frame's packet; "a packet came
    // out" is true in that case and "this packet is mine" is not.
    //
    // Every other return leaves it false: the prefetch returns, the not-accepting
    // drains, NEED_MORE_INPUT, STREAM_CHANGE and the failures.
    bool submitInputSample(IMFSample *inputSample, LONGLONG timestamp, int64_t sourceTimestamp,
                           EncodedPacket &output, bool *packetIsForThisSubmission = nullptr) {
        if (packetIsForThisSubmission != nullptr) {
            *packetIsForThisSubmission = false;
        }
        // Consumed here, at the top, so the seam changes what the comparison SEES (the
        // packet looks like an earlier frame's) rather than what the comparison
        // decides. That is what lets a hard-coded `= true` mutation fail the gate.
        const bool testOnlyEarlierPacket =
            g_testOnlyHandoffPrefetchedPacket.exchange(false, std::memory_order_relaxed);
        const auto recordPacketIdentity = [&](const EncodedPacket &packet) {
            if (packetIsForThisSubmission == nullptr) {
                return;
            }
            const LONGLONG observedPts = testOnlyEarlierPacket ? (timestamp - 1) : packet.pts;
            *packetIsForThisSubmission = (observedPts == timestamp);
        };
    // The submission's own HRESULT: encode() used to share one variable with the
    // sample-construction block that now lives in the caller.
    HRESULT hr = S_OK;

    // Preserve the capture identity exactly, including zero. The sample
    // time above may be sanitized for Media Foundation's transport clock,
    // but it must never replace the source identity used for alpha pairing.
    const int64_t submittedSourceTimestamp = sourceTimestamp;
    auto recordSubmittedSource = [&]() {
        mfPendingSourceTimestamps_.emplace_back(timestamp, submittedSourceTimestamp);
        while (mfPendingSourceTimestamps_.size() > 128) {
            mfPendingSourceTimestamps_.pop_front();
        }
    };
    auto takeSubmittedSource = [&](LONGLONG outputTimestamp) {
        const auto match = std::find_if(
            mfPendingSourceTimestamps_.begin(),
            mfPendingSourceTimestamps_.end(),
            [outputTimestamp](const auto &entry) {
                return entry.first == outputTimestamp;
            });
        if (match == mfPendingSourceTimestamps_.end()) {
            return std::numeric_limits<int64_t>::min();
        }
        const int64_t sourceTimestamp = match->second;
        mfPendingSourceTimestamps_.erase(match);
        return sourceTimestamp;
    };

    auto pullOutput = [&](EncodedPacket &packet, bool &produced) -> HRESULT {
        produced = false;
        MFT_OUTPUT_DATA_BUFFER outputDataBuffer = {};
        DWORD status = 0;

        MFT_OUTPUT_STREAM_INFO streamInfo = {};
        HRESULT localHr = transform_->GetOutputStreamInfo(0, &streamInfo);

        static bool loggedStreamInfo = false;
        if (!loggedStreamInfo && SUCCEEDED(localHr)) {
            spdlog::info("[MFEncoder] Output stream info: flags=0x{:x}, cbSize={}",
                         streamInfo.dwFlags, streamInfo.cbSize);
            loggedStreamInfo = true;
        }

        ComPtr<IMFSample> outputSample;
        ComPtr<IMFMediaBuffer> outputBuffer;

        if (SUCCEEDED(localHr) && !(streamInfo.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
            const DWORD bufferSize = (streamInfo.cbSize > 0) ? streamInfo.cbSize : (4 * 1024 * 1024);
            localHr = MFCreateMemoryBuffer(bufferSize, &outputBuffer);
            if (FAILED(localHr)) {
                return localHr;
            }
            localHr = MFCreateSample(&outputSample);
            if (FAILED(localHr)) {
                return localHr;
            }
            outputSample->AddBuffer(outputBuffer.Get());
            outputDataBuffer.pSample = outputSample.Get();
        }

        localHr = transform_->ProcessOutput(0, 1, &outputDataBuffer, &status);
        if (localHr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            return localHr;
        }
        if (localHr == MF_E_TRANSFORM_STREAM_CHANGE) {
            spdlog::info("[MFEncoder] Stream format change, retrieving new output type");
            ComPtr<IMFMediaType> newOutputType;
            HRESULT hr2 = transform_->GetOutputAvailableType(0, 0, &newOutputType);
            if (SUCCEEDED(hr2)) {
                hr2 = transform_->SetOutputType(0, newOutputType.Get(), 0);
                if (SUCCEEDED(hr2)) {
                    spdlog::info("[MFEncoder] Successfully set new output type");
                }
            }
            if (outputDataBuffer.pEvents) {
                outputDataBuffer.pEvents->Release();
            }
            return localHr;
        }
        if (FAILED(localHr)) {
            if (outputDataBuffer.pEvents) {
                outputDataBuffer.pEvents->Release();
            }
            return localHr;
        }

        ComPtr<IMFSample> resultSample = outputSample;
        if (outputDataBuffer.pSample && outputDataBuffer.pSample != outputSample.Get()) {
            resultSample.Attach(outputDataBuffer.pSample);
        }
        if (!resultSample) {
            if (outputDataBuffer.pEvents) {
                outputDataBuffer.pEvents->Release();
            }
            return E_FAIL;
        }

        ComPtr<IMFMediaBuffer> encodedBuffer;
        localHr = resultSample->GetBufferByIndex(0, &encodedBuffer);
        if (FAILED(localHr) || !encodedBuffer) {
            if (outputDataBuffer.pEvents) {
                outputDataBuffer.pEvents->Release();
            }
            return E_FAIL;
        }

        BYTE *encodedData = nullptr;
        DWORD encodedSize = 0;
        localHr = encodedBuffer->Lock(&encodedData, nullptr, &encodedSize);
        if (FAILED(localHr)) {
            if (outputDataBuffer.pEvents) {
                outputDataBuffer.pEvents->Release();
            }
            return localHr;
        }

        packet.data.assign(encodedData, encodedData + encodedSize);
        const auto colorPacking = inputPackingFromSubtype(inputSubtype_);
        if (config_.codec == VideoCodec::H264 && !usingHardware_ &&
            (colorPacking == InputPacking::NV12 || colorPacking == InputPacking::I420 ||
             colorPacking == InputPacking::YV12)) {
            detail::tagSoftwareH264Color(packet.data);
        }
        LONGLONG outTimestamp = timestamp;
        if (FAILED(resultSample->GetSampleTime(&outTimestamp))) {
            outTimestamp = mfPendingSourceTimestamps_.empty()
                ? timestamp
                : mfPendingSourceTimestamps_.front().first;
        }
        packet.pts = outTimestamp;
        packet.dts = outTimestamp;
        packet.sourceTimestamp = takeSubmittedSource(outTimestamp);
        if (config_.codec == VideoCodec::H264) {
            packet.isKeyframe = detail::h264AccessUnitIsKeyframe(packet.data);
        } else {
            // CleanPoint is the fast signal; when an MFT omits it, read the
            // bitstream rather than reporting every packet as a non-keyframe and
            // starving a peer that is waiting for one. An attribute that is present
            // and 0 is an ordinary inter frame and must not be warned about.
            UINT32 cleanPoint = 0;
            const HRESULT cleanPointHr =
                resultSample->GetUINT32(MFSampleExtension_CleanPoint, &cleanPoint);
            const bool flagged = SUCCEEDED(cleanPointHr) && cleanPoint != 0;
            packet.isKeyframe =
                flagged || detail::accessUnitIsKeyframe(config_.codec, packet.data);
            if (FAILED(cleanPointHr)) {
                static std::atomic<bool> cleanPointWarned{false};
                if (!cleanPointWarned.exchange(true, std::memory_order_relaxed)) {
                    spdlog::warn(
                        "[VideoEncoder] MFT provides no CleanPoint for {}; keyframe flags are read from the bitstream",
                        videoCodecName(config_.codec));
                }
            }
        }

        packet.codec = activeCodec();

        encodedBuffer->Unlock();
        if (outputDataBuffer.pEvents) {
            outputDataBuffer.pEvents->Release();
        }
        produced = true;
        // The single point where a packet is produced, for both transports and both
        // MFT modes: this is the evidence that the transform consumed the input it
        // was handed, so it is also where a pending hand-off confirmation clears.
        ++producedPackets_;
        packedHandoffAwaitingConfirmation_ = false;

        static std::once_flag firstEncoded;
        std::call_once(firstEncoded, [&] {
            std::string hexDump;
            for (size_t i = 0; i < std::min<size_t>(packet.data.size(), 32); i++) {
                char buf[4];
                snprintf(buf, sizeof(buf), "%02x ", packet.data[i]);
                hexDump += buf;
            }
            spdlog::info("[MFEncoder] First frame encoded successfully, size={}", packet.data.size());
            spdlog::info("[MFEncoder] First bytes: {}", hexDump);
        });
        static std::atomic<int> nalLogCount{0};
        if (spdlog::should_log(spdlog::level::debug) && packet.codec == VideoCodec::H264) {
            size_t pos = 0, prefix = 0;
            while (nalLogCount.load(std::memory_order_relaxed) < 40 &&
                   (pos = findAnnexBStartCode(packet.data, pos, prefix)) != std::string::npos) {
                const auto type = annexBNalType(packet.data, pos, prefix, packet.codec);
                if ((type == 5 || type == 7 || type == 1) &&
                    nalLogCount.fetch_add(1, std::memory_order_relaxed) < 40) {
                    spdlog::debug("[MFEncoder] NAL type {} at offset {} (frame {})", type, pos, frameCount_);
                }
                pos += prefix;
            }
        }
        return S_OK;
    };

    if (asyncMft_) {
        bool produced = false;
        bool havePrefetchedOutput = false;
        EncodedPacket prefetchedOutput;
        HRESULT inputHr = MF_E_NOTACCEPTING;

        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::microseconds(std::clamp(250000 / std::max(1, config_.frameRate), 250, 4000));
        auto collectPrefetch = [&]() -> bool {
            EncodedPacket preInputPacket;
            const HRESULT outHr = pullOutput(preInputPacket, produced);
            if (SUCCEEDED(outHr) && produced) {
                pendingHaveOutputEvents_ = std::max(0, pendingHaveOutputEvents_ - 1);
                prefetchedOutput = std::move(preInputPacket);
                havePrefetchedOutput = true;
                return true;
            }
            if (outHr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                pendingHaveOutputEvents_ = 0;
            } else {
                pendingHaveOutputEvents_ = std::max(0, pendingHaveOutputEvents_ - 1);
            }
            if (FAILED(outHr) && outHr != MF_E_TRANSFORM_STREAM_CHANGE) {
                static int asyncOutputFailCount = 0;
                if (++asyncOutputFailCount % 100 == 1) {
                    spdlog::warn("[MFEncoder] Async ProcessOutput failed hr=0x{:08x} (count={})",
                                 static_cast<unsigned>(outHr), asyncOutputFailCount);
                }
            }
            return false;
        };
        const bool accepted = detail::submitAsyncInput(
            pendingNeedInputEvents_,
            pendingHaveOutputEvents_,
            [&]() { pumpAsyncEvents(); },
            collectPrefetch,
            [&]() {
                inputHr = transform_->ProcessInput(0, inputSample, 0);
                return SUCCEEDED(inputHr);
            },
            [&]() {
                const auto now = std::chrono::steady_clock::now();
                if (inputHr != MF_E_NOTACCEPTING || now >= deadline) {
                    return false;
                }
                inputWaiter_.waitUntil(std::min(deadline, now + std::chrono::microseconds(250)));
                return true;
            });
        if (!accepted) {
            const bool busy = inputHr == MF_E_NOTACCEPTING;
            if (++asyncInputFailures_ % 100 == 1) {
                spdlog::warn("[MFEncoder] Async ProcessInput {} hr=0x{:08x} (count={}, needInput={}, haveOutput={})",
                             busy ? "busy" : "failed",
                             static_cast<unsigned>(inputHr),
                             asyncInputFailures_,
                             pendingNeedInputEvents_,
                             pendingHaveOutputEvents_);
            }
            if (havePrefetchedOutput) {
                output = std::move(prefetchedOutput);
                return true;
            }
            lastEncodeFailureKind_.store(
                busy ? EncodeFailureKind::Backpressure : EncodeFailureKind::IoFailure,
                std::memory_order_relaxed);
            return false;
        }
        recordSubmittedSource();
        frameCount_++;

        // The frame was just accepted, so wait for the packet that belongs to it:
        // this MFT answers inside its own frame interval (see
        // docs/research/mft-latency-depth-2026-10-11.md), and the single no-wait
        // pump that used to sit here answered with the previous frame's prefetch,
        // charging one whole frame interval of latency. One frame interval plus
        // 4 ms of slack, so a slow answer still fits inside the pacer's
        // one-late-slot allowance (versus/app/encoder_recovery_policy.h:
        // outputFrameSlotExpired discards a slot only after two intervals). A
        // bounded miss falls through to
        // the prefetch and, failing that, to a reported failure.
        const DWORD outputWaitMs = static_cast<DWORD>(
            std::max(1, (1000 / std::max(1, config_.frameRate))) + 4);
        pumpAsyncEvents(outputWaitMs);
        if (pendingHaveOutputEvents_ > 0) {
            hr = pullOutput(output, produced);
            if (SUCCEEDED(hr) && produced) {
                pendingHaveOutputEvents_ = std::max(0, pendingHaveOutputEvents_ - 1);
                // A prefetched packet can only be held here when an earlier call
                // reported its bounded miss as a failure, and the caller already
                // discarded that call's frame, so this fresh answer replaces it
                // rather than being handed out an interval late.
                //
                // "Replaces it" means the held packet is never handed out, and it
                // can belong to a call that returned true, so no failure was
                // counted for its frame. Losing a picture the encoder already
                // coded breaks reference continuity for every P-frame after it,
                // which a viewer sees as corruption until the natural keyframe
                // (up to 2.5 s). Ask for an IDR rather than leave that silently.
                if (havePrefetchedOutput) {
                    requestKeyframe();
                }
                recordPacketIdentity(output);
                return true;
            }
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                pendingHaveOutputEvents_ = 0;
            } else {
                pendingHaveOutputEvents_ = std::max(0, pendingHaveOutputEvents_ - 1);
            }
        }
        // Bounded miss. A packet already pulled for an earlier frame keeps the call
        // productive; with none, the miss is reported as a failure, not as success.
        if (havePrefetchedOutput) {
            output = std::move(prefetchedOutput);
            return true;
        }
        lastEncodeFailureKind_.store(EncodeFailureKind::Timeout, std::memory_order_relaxed);
        return false;
    }

    hr = transform_->ProcessInput(0, inputSample, 0);
    if (hr == MF_E_NOTACCEPTING) {
        bool drained = false;
        const HRESULT drainHr = pullOutput(output, drained);
        if (SUCCEEDED(drainHr) && drained) {
            frameCount_++;
            return true;
        }
        hr = transform_->ProcessInput(0, inputSample, 0);
    }
    if (FAILED(hr)) {
        static int inputFailCount = 0;
        if (++inputFailCount % 100 == 1) {
            spdlog::warn("[MFEncoder] ProcessInput failed hr=0x{:08x} (count={})",
                         static_cast<unsigned>(hr), inputFailCount);
        }
        return false;
    }

    recordSubmittedSource();

    bool produced = false;
    hr = pullOutput(output, produced);
    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
        frameCount_++;
        static int needMoreCount = 0;
        if (++needMoreCount % 100 == 1) {
            spdlog::info("[MFEncoder] Need more input (count={})", needMoreCount);
        }
        return false;
    }
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        frameCount_++;
        return false;
    }
    if (FAILED(hr)) {
        static int outputFailCount = 0;
        if (++outputFailCount % 100 == 1) {
            spdlog::warn("[MFEncoder] ProcessOutput failed hr=0x{:08x} (count={})",
                         static_cast<unsigned>(hr), outputFailCount);
        }
        return false;
    }

    if (produced) {
        frameCount_++;
        recordPacketIdentity(output);
    }
    return produced;
    }

    // The ownership rule, enforced rather than assumed.
    //
    // What is measurable here, and what is not. The transform is async, and an
    // attempt to observe its release of the input SAMPLE does not work on this MFT:
    // holding the sample and checking its reference count after a successful encode
    // still reports it held, because the transform pools the buffer object rather
    // than reading it. Measuring that is what rules the "wait for the sample's
    // references to drop" formulation out (see docs/sbs-perf-baseline-2026-11-01.md
    // section 8.8). What IS decidable is the transform's own progress: it cannot
    // produce the output for a later frame without having consumed an earlier
    // input, so a PRODUCED OUTPUT is the confirmation that the surface behind that
    // input is no longer being read.
    //
    // After a hand-off that produced no output (bounded miss or failed submit),
    // nothing may be handed over until a packet is produced; the host path drains
    // the transform and the hand-off resumes. Two pooled surfaces bound this to one
    // outstanding surface.
    void refusePackedTexture(const char *why) {
        ++packedTextureHandoffRefusals_;
        if (packedTextureRefused_) {
            return;
        }
        packedTextureRefused_ = true;
        spdlog::warn(
            "[VideoEncoder] The packed-texture hand-off is off for this encoder ({}); every frame "
            "from here is packed to host bytes instead",
            why);
    }

    unsigned long long packedTextureHandoffs() const { return packedTextureHandoffs_; }
    unsigned long long packedTextureHandoffRefusals() const { return packedTextureHandoffRefusals_; }
    bool packedTextureHandoffUnconfirmed() const { return packedHandoffAwaitingConfirmation_; }

    // Adopt the packer's D3D11 device so this encoder's MF device manager runs on
    // the device the packed texture lives on. Caller keeps ownership; only valid
    // before initialize() (the manager is reset once).
    //
    // Turns on D3D11 multithread protection: the transform and the capture thread
    // share the immediate context via LockDevice, and the manager serialises only
    // the MFT's calls. Enabled only when a hand-off is being set up, which is why
    // this site owns it.
    void adoptD3D11Device(ID3D11Device *device) {
        if (device && dxgiDeviceManager_) {
            spdlog::warn(
                "[VideoEncoder] D3D11 device adopted after the DXGI device manager already existed; "
                "the packed-texture hand-off stays off for this encoder");
            return;
        }
        adoptedDevice_ = device;
        if (!device) {
            return;
        }
        ComPtr<ID3D10Multithread> multithread;
        if (SUCCEEDED(adoptedDevice_.As(&multithread)) && multithread) {
            multithread->SetMultithreadProtected(TRUE);
        }
    }

    // True when a packed NV12 texture of exactly this wire geometry can be handed
    // straight to the transform, AND the previous hand-off has been released by it.
    //
    // Three things are checked, in the order that decides the frame:
    //   1. the encoder is one that can take a surface at all - an in-process
    //      hardware Media Foundation transform with an NV12 input type on the
    //      adopted device. The external FFmpeg child is excluded on purpose (fed on
    //      a pipe, it genuinely needs host bytes) as is a software MFT (converts on
    //      the CPU).
    //   2. the geometry agrees, so the pack cannot succeed into a shape the
    //      transform then refuses - the refusal path would cost the frame.
    //   3. the SAMPLE of the previous hand-off has no references left. This is the
    //      ownership chain that makes the pooled-surface reuse safe: a surface may
    //      be handed over only once the sample that referenced it is gone from the
    //      transform, and until then this returns false and the caller takes the
    //      host-byte path for the frame. Without this the pool's two surfaces only
    //      bound the hazard; they do not remove it.
    bool acceptsPackedTexture(int wireWidth, int wireHeight) const {
        if (usingExternalFfmpeg_ || !initialized_ || !transform_ || !usingHardware_ ||
            !d3d11Aware_ || !adoptedDevice_ || !dxgiDeviceManager_ || packedTextureRefused_) {
            return false;
        }
        if (wireWidth != std::max(1, config_.width) || wireHeight != std::max(1, config_.height)) {
            return false;
        }
        if (inputPackingFromSubtype(inputSubtype_) != InputPacking::NV12) {
            return false;
        }
        // Nothing outstanding: the transform has produced output since the last
        // hand-off, so the surface it read is no longer being read.
        return !packedHandoffAwaitingConfirmation_;
    }

    // One hand-off reached the transform, and the sample it used is still here until
    // the next one replaces it: that reference is what makes the release check above
    // answerable, and it is dropped with the surface it describes.
    std::string packedZeroCopyUnavailableReason() const {
        return packedZeroCopyUnavailableReasonFor(
            usingExternalFfmpeg_, initialized_ && transform_ != nullptr, usingHardware_,
            d3d11Aware_, adoptedDevice_ != nullptr, dxgiDeviceManager_ != nullptr,
            packedTextureRefused_,
            inputPackingFromSubtype(inputSubtype_) == InputPacking::NV12);
    }
    // Whether a GPU surface source exists at all: a texture-carrying capture path
    // adopted its device, or the route is the child. Distinguishes "zero-copy was
    // possible and lost" (warn) from "this stream never had a surface to hand over"
    // (info), so byte-source packed streams do not produce a warning per start.
    bool packedSurfaceSourceAvailable() const {
        return !usingExternalFfmpeg_ && adoptedDevice_ != nullptr;
    }
    bool encodePackedTexture(ID3D11Texture2D *packedNv12,
                             int wireWidth,
                             int wireHeight,
                             int64_t frameTimestamp,
                             EncodedPacket &output,
                             int64_t sourceTimestamp) {
        lastEncodeFailureKind_.store(EncodeFailureKind::None, std::memory_order_relaxed);
        if (!initialized_ || !transform_) {
            lastEncodeFailureKind_.store(EncodeFailureKind::InvalidInput, std::memory_order_relaxed);
            return false;
        }
        // A caller that asked whether the texture can be taken has already been
        // told false here; this is the refusal for one that did not ask, and it is
        // reported as Backpressure - not a defect, just "not this frame".
        if (!acceptsPackedTexture(wireWidth, wireHeight)) {
            lastEncodeFailureKind_.store(
                packedHandoffAwaitingConfirmation_ ? EncodeFailureKind::Backpressure
                                                   : EncodeFailureKind::Unsupported,
                std::memory_order_relaxed);
            return false;
        }
        // The geometry guard the host-bytes passthrough enforces, restated for the
        // surface: the sample's size comes from the RESOURCE, so a surface that is
        // not the configured geometry would be shipped as a frame the decoder reads
        // at the wrong size. The resource is rounded up to even, so an odd packed
        // height is refused here and keeps the host path.
        const int dstW = std::max(1, config_.width);
        const int dstH = std::max(1, config_.height);
        D3D11_TEXTURE2D_DESC desc{};
        if (packedNv12 == nullptr) {
            lastEncodeFailureKind_.store(EncodeFailureKind::InvalidInput, std::memory_order_relaxed);
            return false;
        }
        packedNv12->GetDesc(&desc);
        if (desc.Format != DXGI_FORMAT_NV12 || desc.Width != static_cast<UINT>(dstW) ||
            desc.Height != static_cast<UINT>(dstH)) {
            // Behind the latch: this is a public entry point, and a caller that does
            // not pre-check would otherwise write one error per frame.
            if (!packedTextureRefused_) {
                spdlog::error(
                    "[VideoEncoder] Refusing a packed texture of {}x{} ({}) as the encoder's {}x{} NV12 "
                    "input; the packer's surface and the configured geometry must agree",
                    desc.Width,
                    desc.Height,
                    static_cast<int>(desc.Format),
                    dstW,
                    dstH);
            }
            refusePackedTexture("geometry");
            lastEncodeFailureKind_.store(EncodeFailureKind::InvalidInput, std::memory_order_relaxed);
            return false;
        }
        ComPtr<ID3D11Device> owner;
        packedNv12->GetDevice(owner.GetAddressOf());
        if (!owner || owner.Get() != adoptedDevice_.Get()) {
            if (!packedTextureRefused_) {
                spdlog::error(
                    "[VideoEncoder] Refusing a packed texture that was not created on the adopted "
                    "device; a DXGI surface buffer is only usable by the device its manager holds");
            }
            refusePackedTexture("foreign device");
            lastEncodeFailureKind_.store(EncodeFailureKind::Unsupported, std::memory_order_relaxed);
            return false;
        }

        ComPtr<IMFMediaBuffer> surfaceBuffer;
        HRESULT hr = MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), packedNv12, 0, FALSE,
                                              surfaceBuffer.ReleaseAndGetAddressOf());
        if (FAILED(hr)) {
            spdlog::error("[VideoEncoder] MFCreateDXGISurfaceBuffer failed hr=0x{:08x}",
                          static_cast<unsigned>(hr));
            refusePackedTexture("surface buffer");
            lastEncodeFailureKind_.store(EncodeFailureKind::InvalidInput, std::memory_order_relaxed);
            return false;
        }
        ComPtr<IMFSample> inputSample;
        hr = MFCreateSample(inputSample.ReleaseAndGetAddressOf());
        if (FAILED(hr)) {
            refusePackedTexture("sample");
            lastEncodeFailureKind_.store(EncodeFailureKind::InvalidInput, std::memory_order_relaxed);
            return false;
        }
        hr = inputSample->AddBuffer(surfaceBuffer.Get());
        if (FAILED(hr)) {
            refusePackedTexture("sample buffer");
            lastEncodeFailureKind_.store(EncodeFailureKind::InvalidInput, std::memory_order_relaxed);
            return false;
        }
        // The measured left-hand side of the ingest invariant, on the surface path:
        // the same record prepareInputBuffer makes for the host-byte path, from the
        // sample's own extent. Without it the shipping packed path reports
        // ingestFrames=0 / ingestBytes=0 while frames encode, which reads as "not
        // measured" and is how the next size regression would go unseen.
        if (ingestDiag_) {
            ingestDiag_->recordIngestBytes(versus::video::nv12FrameBytes(wireWidth, wireHeight),
                                             wireWidth,
                                             wireHeight);
        }
        LONGLONG sampleDuration = 0;
        const LONGLONG timestamp = nextSampleTime(frameTimestamp, sampleDuration);
        inputSample->SetSampleTime(timestamp);
        inputSample->SetSampleDuration(sampleDuration);
        bool packetIsForThisSubmission = false;
        bool submitted = submitInputSample(inputSample.Get(), timestamp, sourceTimestamp, output,
                                          &packetIsForThisSubmission);
        if (g_testOnlyHandoffMiss.exchange(false, std::memory_order_relaxed)) {
            // Test-only seam: pretend this call produced nothing, which is what a
            // bounded miss looks like from here. The rule under test is what happens
            // NEXT, not how the miss was made.
            submitted = false;
            packetIsForThisSubmission = false;
            lastEncodeFailureKind_.store(EncodeFailureKind::Backpressure,
                                         std::memory_order_relaxed);
        }
        // The prefetched-packet case needs no seam here: submitInputSample decides
        // identity from the packet's pts, so an earlier frame's packet reports false
        // on its own (and testOnlySimulateHandoffPrefetchedPacket makes its pts look
        // like one, inside the comparison rather than after it).
        // Confirmed only when the packet that came back is this submission's own. A
        // produced packet is not enough: an async transform answers in submission
        // order, so it can answer an earlier frame while this input is still queued.
        if (!submitted || !packetIsForThisSubmission) {
            if (!packedHandoffAwaitingConfirmation_) {
                ++packedHandoffUnconfirmed_;
            }
            packedHandoffAwaitingConfirmation_ = true;
        }
        ++packedTextureHandoffs_;
        return submitted;
    }

    bool encode(const CapturedFrame &input,
                EncodedPacket &output,
                int64_t sourceTimestamp) {
        lastEncodeFailureKind_.store(EncodeFailureKind::None, std::memory_order_relaxed);
        if (usingExternalFfmpeg_) {
            return encodeExternalFfmpegNvenc(input, output, sourceTimestamp);
        }

        if (!initialized_ || !transform_) {
            lastEncodeFailureKind_.store(EncodeFailureKind::InvalidInput, std::memory_order_relaxed);
            return false;
        }

        // Matching RGB32 samples can go straight into the transform's own
        // buffer. Keep the aspect-fit and YUV conversions for all other inputs.
        const bool directRgb = input.format == CapturedFrame::Format::BGRA &&
            inputPackingFromSubtype(inputSubtype_) == InputPacking::RGB32 &&
            input.width == config_.width && input.height == config_.height &&
            input.width > 0 && input.height > 0 && input.stride >= input.width * 4;
        if (directRgb) {
            const size_t lastRow = static_cast<size_t>(input.stride) * (input.height - 1);
            if (input.data.size() < lastRow + static_cast<size_t>(input.width) * 4) return false;
        } else if (!prepareInputBuffer(input, mfInputBuffer_)) {
            return false;
        }
        const DWORD sampleBytes = directRgb ? sampleSizeForSubtype(inputSubtype_)
                                            : static_cast<DWORD>(mfInputBuffer_.size());

        // Create input sample
        ComPtr<IMFSample> inputSample;
        ComPtr<IMFMediaBuffer> inputBuffer;

        HRESULT hr = MFCreateMemoryBuffer(sampleBytes, &inputBuffer);
        if (FAILED(hr)) return false;

        BYTE* bufferData = nullptr;
        hr = inputBuffer->Lock(&bufferData, nullptr, nullptr);
        if (FAILED(hr)) return false;

        if (directRgb) {
            copyOpaqueBgra(input, bufferData);
        } else {
            std::memcpy(bufferData, mfInputBuffer_.data(), sampleBytes);
        }
        if (FAILED(inputBuffer->Unlock()) || FAILED(inputBuffer->SetCurrentLength(sampleBytes))) return false;

        hr = MFCreateSample(&inputSample);
        if (FAILED(hr)) return false;

        if (FAILED(inputSample->AddBuffer(inputBuffer.Get()))) return false;

        LONGLONG sampleDuration = 0;
        const LONGLONG timestamp = nextSampleTime(input.timestamp, sampleDuration);
        inputSample->SetSampleTime(timestamp);
        inputSample->SetSampleDuration(sampleDuration);

        // The submission itself is shared with the packed-texture entry point:
        // both differ only in how the sample's buffer was made, and a second copy
        // of this sequence would be a second place for the prefetch, the drain and
        // the failure accounting to drift.
        return submitInputSample(inputSample.Get(), timestamp, sourceTimestamp, output);
    }

    void setBitrate(int kbps) {
        config_.bitrate = kbps;
        if (usingExternalFfmpeg_) {
            restartExternalFfmpegNvenc(true);
            return;
        }
        if (!codecApi_) {
            return;
        }
        setCodecApiUi4(CODECAPI_AVEncCommonMeanBitRate,
                       static_cast<ULONG>(std::max(1, kbps) * 1000),
                       "Updated mean bitrate (kbps):");
        const int maxKbps = std::max(config_.maxBitrate, kbps);
        setCodecApiUi4(CODECAPI_AVEncCommonMaxBitRate,
                       static_cast<ULONG>(std::max(1, maxKbps) * 1000),
                       "Updated max bitrate (kbps):");
    }

    void requestKeyframe() {
        if (usingExternalFfmpeg_) {
            externalForceKeyframeRequested_ = true;
            return;
        }
        if (!codecApi_) {
            spdlog::warn("[VideoEncoder] requestKeyframe: no ICodecAPI available");
            return;
        }
        VARIANT forceKeyframe;
        VariantInit(&forceKeyframe);
        forceKeyframe.vt = VT_UI4;
        forceKeyframe.ulVal = 1;  // Request keyframe
        HRESULT hr = codecApi_->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &forceKeyframe);
        VariantClear(&forceKeyframe);
        if (SUCCEEDED(hr)) {
            spdlog::info("[VideoEncoder] Keyframe requested");
        } else {
            spdlog::warn("[VideoEncoder] Failed to request keyframe hr=0x{:08x}", (unsigned)hr);
        }
    }

    static std::string trimCopy(const std::string &value) {
        size_t begin = 0;
        while (begin < value.size() && std::isspace(static_cast<unsigned char>(value[begin])) != 0) {
            ++begin;
        }
        size_t end = value.size();
        while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
            --end;
        }
        return value.substr(begin, end - begin);
    }

    static std::wstring utf8ToWide(const std::string &value) {
        if (value.empty()) {
            return {};
        }
        int length = MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, nullptr, 0);
        UINT codePage = CP_UTF8;
        if (length <= 0) {
            codePage = CP_ACP;
            length = MultiByteToWideChar(codePage, 0, value.c_str(), -1, nullptr, 0);
        }
        if (length <= 0) {
            return {};
        }
        std::wstring result(static_cast<size_t>(length), L'\0');
        MultiByteToWideChar(codePage, 0, value.c_str(), -1, result.data(), length);
        if (!result.empty() && result.back() == L'\0') {
            result.pop_back();
        }
        return result;
    }

    static std::wstring quoteCommandArg(const std::wstring &arg) {
        if (arg.empty()) {
            return L"\"\"";
        }
        if (arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
            return arg;
        }
        std::wstring quoted;
        quoted.push_back(L'"');
        int backslashes = 0;
        for (wchar_t ch : arg) {
            if (ch == L'\\') {
                ++backslashes;
                continue;
            }
            if (ch == L'"') {
                quoted.append(static_cast<size_t>(backslashes * 2 + 1), L'\\');
                quoted.push_back(L'"');
                backslashes = 0;
                continue;
            }
            if (backslashes > 0) {
                quoted.append(static_cast<size_t>(backslashes), L'\\');
                backslashes = 0;
            }
            quoted.push_back(ch);
        }
        if (backslashes > 0) {
            quoted.append(static_cast<size_t>(backslashes * 2), L'\\');
        }
        quoted.push_back(L'"');
        return quoted;
    }

    static std::vector<std::string> splitCommandArgs(const std::string &value) {
        std::vector<std::string> args;
        std::string current;
        bool inQuotes = false;
        char quoteChar = '\0';
        for (char ch : value) {
            if (inQuotes) {
                if (ch == quoteChar) {
                    inQuotes = false;
                } else {
                    current.push_back(ch);
                }
                continue;
            }

            if (ch == '"' || ch == '\'') {
                inQuotes = true;
                quoteChar = ch;
                continue;
            }
            if (std::isspace(static_cast<unsigned char>(ch)) != 0) {
                if (!current.empty()) {
                    args.push_back(current);
                    current.clear();
                }
                continue;
            }
            current.push_back(ch);
        }
        if (!current.empty()) {
            args.push_back(current);
        }
        return args;
    }

    std::filesystem::path resolveExternalFfmpegPath() const {
        return resolveFfmpegPathImpl(config_.ffmpegPath);
    }

    bool initializeExternalFfmpegNvenc() {
        if (config_.preferredHardware != HardwareEncoder::None &&
            g_testOnlyForceExternalVendorFailure.load(std::memory_order_relaxed)) {
            spdlog::warn("[FFmpegEncoder] Test-only: vendor child failure forced");
            return false;
        }
        shutdownExternalFfmpegNvenc();
        externalFfmpegPath_ = resolveExternalFfmpegPath();
        if (externalFfmpegPath_.empty()) {
            spdlog::warn("[FFmpegEncoder] ffmpeg.exe not found (use bundled FFmpeg, --ffmpeg-path, or VERSUS_FFMPEG_PATH for development)");
            return false;
        }
        const FfmpegProbeInfo ffmpegInfo = probeFfmpegImpl(config_.ffmpegPath);
        if (ffmpegInfo.bundled && (ffmpegInfo.gplEnabled || ffmpegInfo.nonfreeEnabled)) {
            spdlog::warn("[FFmpegEncoder] Bundled FFmpeg has GPL/nonfree flags; refusing to use bundled binary");
            return false;
        }
        if (config_.codec == VideoCodec::VP9 && !ffmpegInfo.hasLibvpxVp9) {
            spdlog::warn("[FFmpegEncoder] VP9 requires FFmpeg with libvpx-vp9 encoder; resolved path='{}'",
                         externalFfmpegPath_.string());
            return false;
        }
        if (config_.codec == VideoCodec::VP8) {
            spdlog::warn("[FFmpegEncoder] Codec {} is not supported in current RTP transport path",
                         videoCodecName(config_.codec));
            return false;
        }

        const int width = std::max(1, config_.width);
        const int height = std::max(1, config_.height);
        const int frameRate = std::max(1, config_.frameRate);
        const int bitrate = std::max(250, config_.bitrate);
        // libvpx selects CBR only when minrate == maxrate == bitrate. Using
        // the general ceiling here silently selected VBR even at lower targets.
        //
        // Every other codec takes its ceiling from the requested bitrate rather
        // than from EncoderConfig::maxBitrate, but through the same expression
        // the EncoderConfig callers use for maxBitrate, so this path and the
        // native Media Foundation ceiling agree exactly at every bitrate at or
        // above the 250 kbps floor below. See externalFfmpegMaxRateKbps.
        const int maxBitrate = config_.codec == VideoCodec::VP9
            ? bitrate : detail::externalFfmpegMaxRateKbps(bitrate);
        const int gop = config_.lowLatency
            ? std::max(1, std::min(std::max(1, config_.gopSize), frameRate))
            : std::max(1, config_.gopSize);
        const int bFrames = std::max(0, config_.bFrames);
        const int bufferSize = std::max(maxBitrate, bitrate) * 2;
        const auto softwareWorkers = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 4u);

        std::string encoderName;
        auto chooseEncoder = [&](const char *nvenc,
                                 const char *qsv,
                                 const char *amf,
                                 const char *software) {
            switch (config_.preferredHardware) {
                case HardwareEncoder::QuickSync:
                    encoderName = qsv;
                    break;
                case HardwareEncoder::AMF:
                    encoderName = amf;
                    break;
                case HardwareEncoder::None:
                    encoderName = software;
                    break;
                case HardwareEncoder::NVENC:
                default:
                    encoderName = nvenc;
                    break;
            }
        };
        switch (config_.codec) {
            case VideoCodec::H265:
                // The software slot must name an encoder the bundled FFmpeg
                // actually advertises: it is LGPL and carries libkvazaar, not
                // libx265 (`native-qt/third_party/ffmpeg/README.md:32`).
                chooseEncoder("hevc_nvenc", "hevc_qsv", "hevc_amf", "libkvazaar");
                externalOutputFormat_ = ExternalOutputFormat::AnnexB;
                break;
            case VideoCodec::AV1:
                chooseEncoder("av1_nvenc", "av1_qsv", "av1_amf", "libaom-av1");
                externalOutputFormat_ = ExternalOutputFormat::Ivf;
                break;
            case VideoCodec::VP9:
                // VP9 is always software (libvpx-vp9); no hardware variant.
                encoderName = "libvpx-vp9";
                externalOutputFormat_ = ExternalOutputFormat::Ivf;
                break;
            case VideoCodec::H264:
            default:
                // Same rule as H265 above: libopenh264 is the software H.264
                // encoder the LGPL bundle ships. Naming libx264 here launched
                // ffmpeg with an encoder it does not have, so the Software mode
                // never produced a frame.
                chooseEncoder("h264_nvenc", "h264_qsv", "h264_amf", "libopenh264");
                externalOutputFormat_ = ExternalOutputFormat::AnnexB;
                break;
        }
        externalUsingHardware_ = encoderName.find("_nvenc") != std::string::npos ||
                                 encoderName.find("_qsv") != std::string::npos ||
                                 encoderName.find("_amf") != std::string::npos;
        externalEncoderName_ = "FFmpeg " + encoderName;
        externalIvfHeaderParsed_ = false;
        externalInputIsNv12_ = true;
        externalInputIsGray_ = false;
        if (config_.codec == VideoCodec::AV1 && config_.enableAlpha && !externalUsingHardware_) {
            // Keep BGRA input for software AV1 alpha workflows.
            externalInputIsNv12_ = false;
        } else if (config_.codec == VideoCodec::VP9 && config_.enableAlpha) {
            // VP9 alpha encoder receives gray (Y-plane only) input representing the alpha channel.
            externalInputIsNv12_ = false;
            externalInputIsGray_ = true;
        }
        const char *inputPixelFormat = externalInputIsGray_ ? "gray" : (externalInputIsNv12_ ? "nv12" : "bgra");
        const auto extraArgs = splitCommandArgs(config_.ffmpegOptions);
        const bool customVideoPipeline = std::any_of(extraArgs.begin(), extraArgs.end(), [](const std::string &arg) {
            const auto option = detail::normalizeFfmpegOption(arg);
            return option.valid && (option.name == "vf" || option.name == "filter" ||
                option.name == "filter_complex" || option.name == "filter_complex_script" ||
                option.name == "filter_script" || option.name == "init_hw_device" ||
                option.name == "filter_hw_device" || option.name == "pix_fmt" ||
                option.name == "c" || option.name == "codec" || option.name == "vcodec");
        });
        const bool qsvHardwareUpload = encoderName == "h264_qsv" && !customVideoPipeline;

        std::vector<std::string> args = {
            "-hide_banner",
            "-loglevel", "error",
            "-nostats",
            "-filter_threads", "1",
            // Keep the frame consumed by rawvideo stream analysis. nobuffer
            // discards it, delaying startup until a second input arrives and
            // shifting the FIFO input-PTS/output-packet association by a frame.
            "-f", "rawvideo",
            "-pix_fmt", inputPixelFormat,
            "-video_size", std::to_string(width) + "x" + std::to_string(height),
            "-framerate", std::to_string(frameRate),
            "-i", "-",
            "-an",
            "-c:v", encoderName,
            "-b:v", std::to_string(bitrate) + "k",
            "-maxrate", std::to_string(maxBitrate) + "k",
            "-bufsize", std::to_string(bufferSize) + "k",
        };
        // Match the Constrained Baseline RTP offer and the native MF path.
        // Advanced options may override this for a receiver known to accept High.
        if (config_.codec == VideoCodec::H264) {
            args.insert(args.end(), {"-profile:v",
                (encoderName == "h264_amf" || encoderName == "libopenh264")
                    ? "constrained_baseline"
                    : "baseline"});
        }
        if (qsvHardwareUpload) {
            // Pool raw decoder input before hardware upload. Direct raw-frame
            // upload still grows driver memory on affected Intel drivers; a
            // software copy alone does not replace hardware surface allocation.
            // A dynamic upload pool uses individual textures: fixed render-target
            // texture arrays fail creation on these same devices (E_INVALIDARG).
            args.insert(args.begin(), {"-init_hw_device", "d3d11va=gcIntel:,vendor_id=0x8086",
                                      "-init_hw_device", "qsv=gcQsv@gcIntel",
                                      "-filter_hw_device", "gcQsv"});
            args.insert(args.end(), {"-vf",
                "copy,setparams=range=limited:color_primaries=bt709:color_trc=iec61966-2-1:colorspace=smpte170m,hwupload"});
            spdlog::info("[FFmpegEncoder] QSV H.264 uses dynamic D3D11 hardware upload");
        }
        // VP9 uses -g 1 (all-keyframes) for sync-safe streaming; other codecs use GOP-based keyframes.
        if (config_.codec != VideoCodec::VP9) {
            args.push_back("-g");
            args.push_back(std::to_string(gop));
            args.push_back("-force_key_frames");
            // The first post-preparation input must start a new prediction
            // chain. Preparation frames are never sent to a receiver.
            if (encoderName == "h264_amf") {
                // AMF's periodic I frames are not necessarily IDRs. External
                // encoders cannot service PLI without restarting the process,
                // so force independently decodable frames at the requested
                // GOP interval (at most one second in low-latency mode).
                args.push_back(std::string(handoverPrimingFrames_ > 0
                    ? "expr:eq(n,8)+eq(mod(n," : "expr:eq(mod(n,") +
                    std::to_string(gop) + "),0)");
            } else {
                args.push_back(handoverPrimingFrames_ > 0
                    ? "expr:eq(n,8)+gte(t,n_forced*2.5)"
                    : "expr:gte(t,n_forced*2.5)");
            }
        }
        if (encoderName.find("_nvenc") != std::string::npos) {
            args.push_back("-preset");
            // The legacy llhq alias is not exposed by newer AV1 NVENC builds.
            // p4 plus the low-latency tune is the supported cross-codec equivalent.
            args.push_back("p4");
            args.insert(args.end(), {"-multipass", "disabled", "-spatial-aq", "0", "-temporal-aq", "0"});
            args.push_back("-tune");
            args.push_back("ll");
            args.push_back("-zerolatency");
            args.push_back("1");
            // zeroReorderDelay does not disable FFmpeg's separate asynchronous
            // output queue. Avoid holding extra frames in low-latency H.264.
            if (config_.codec == VideoCodec::H264 && config_.lowLatency && bFrames == 0) {
                args.insert(args.end(), {"-delay", "0"});
            }
            args.push_back("-rc");
            args.push_back("cbr");
            args.push_back("-strict_gop");
            args.push_back("1");
            args.push_back("-rc-lookahead");
            args.push_back("0");
            args.push_back("-bf");
            args.push_back(std::to_string(bFrames));
            if (config_.codec == VideoCodec::H264 || config_.codec == VideoCodec::H265) {
                args.push_back("-forced-idr");
                args.push_back("1");
                args.push_back("-aud");
                args.push_back("1");
            }
        } else if (encoderName.find("_qsv") != std::string::npos) {
            // Raw elementary output is correlated with input PTS in FIFO order.
            // QSV permits B frames by default; reordering breaks that mapping.
            args.insert(args.end(), {"-preset", "veryfast", "-bf", "0", "-async_depth", "1"});
            if (config_.codec == VideoCodec::H264) {
                args.insert(args.end(), {"-look_ahead", "0"});
            }
            if (config_.codec == VideoCodec::H264 || config_.codec == VideoCodec::H265) {
                args.insert(args.end(), {"-forced_idr", "1"});
            }
        } else if (encoderName.find("_amf") != std::string::npos) {
            // Elementary packets are matched to input timestamps in FIFO order.
            // AMF's transcoding defaults can reorder/delay frames and ordinary
            // forced I frames do not reset a receiver's prediction chain.
            const auto amfArgs = detail::amfEncoderArgs(config_.codec);
            args.insert(args.end(), amfArgs.begin(), amfArgs.end());
        } else if (encoderName == "libx264") {
            args.insert(args.end(), {"-threads", std::to_string(softwareWorkers), "-bf", "0"});
            args.push_back("-preset");
            args.push_back("veryfast");
            args.push_back("-tune");
            args.push_back("zerolatency");
        } else if (encoderName == "libx265") {
            args.insert(args.end(), {"-x265-params", "pools=" + std::to_string(softwareWorkers) +
                ":frame-threads=1:bframes=0:rc-lookahead=0"});
            args.push_back("-preset");
            args.push_back("veryfast");
            args.push_back("-tune");
            args.push_back("zerolatency");
        } else if (encoderName == "libaom-av1") {
            args.insert(args.end(), {"-usage", "realtime", "-threads", std::to_string(softwareWorkers)});
            args.push_back("-cpu-used");
            args.push_back("8");
            args.push_back("-row-mt");
            args.push_back("1");
            args.push_back("-lag-in-frames");
            args.push_back("0");
        } else if (encoderName == "libvpx-vp9") {
            // Real-time low-latency VP9 settings.
            // Use all-keyframes so viewers can recover without relying on RTCP PLI handling.
            // Match minrate to bitrate and maxrate to select libvpx CBR.
            const int vp9Threads = recommendedRealtimeVp9Threads(width, height);
            spdlog::info("[FFmpegEncoder] libvpx-vp9 realtime threads={} row-mt=1 tile-columns=2 tile-rows=1 frame-parallel=1",
                         vp9Threads);
            args.push_back("-deadline");
            args.push_back("realtime");
            args.push_back("-cpu-used");
            args.push_back("8");
            args.push_back("-threads");
            args.push_back(std::to_string(vp9Threads));
            args.push_back("-lag-in-frames");
            args.push_back("0");
            args.push_back("-row-mt");
            args.push_back("1");
            args.push_back("-tile-columns");
            args.push_back("2");
            args.push_back("-tile-rows");
            args.push_back("1");
            args.push_back("-frame-parallel");
            args.push_back("1");
            if (!config_.requireEveryFrameKeyframe) {
                // Ordinary VP9 keeps the historical all-keyframe default, but
                // advanced users may override it below. Protected alpha mode
                // appends its non-overrideable contract after custom options.
                args.push_back("-g");
                args.push_back("1");
                args.push_back("-keyint_min");
                args.push_back("1");
            }
            args.push_back("-minrate");
            args.push_back(std::to_string(bitrate) + "k");
            // Every default VP9 frame is intra. libvpx's keyframe boost must
            // not repeatedly exceed the average per-frame CBR budget. This
            // limits the frame target, not the exact encoded packet size.
            args.push_back("-max-intra-rate");
            args.push_back("100");
            if (config_.requireEveryFrameKeyframe) {
                // libvpx's cold-start CBR quantizer can shift even a solid color
                // by 13 channel levels before its rate control settles. Bound
                // that loss for synchronized color/alpha tracks without adding
                // buffered frames or weakening the existing intra-rate budget.
                args.push_back("-qmax");
                args.push_back("56");
            }
        }

        if (config_.codec == VideoCodec::AV1) {
            if (config_.enableAlpha && !externalUsingHardware_) {
                args.push_back("-pix_fmt");
                args.push_back("yuva420p");
            } else {
                if (config_.enableAlpha && externalUsingHardware_) {
                    spdlog::warn("[FFmpegEncoder] Alpha workflow requested but AV1 hardware encoders do not preserve alpha");
                }
                args.push_back("-pix_fmt");
                args.push_back("yuv420p");
            }
        } else if (config_.codec == VideoCodec::VP9) {
            args.push_back("-pix_fmt");
            args.push_back("yuv420p");
            if (config_.enableAlpha) {
                // Alpha encoder: full color range so Y=0 maps to transparent and Y=255 to opaque.
                // FFmpeg expects the CLI token "pc" here rather than "full".
                args.push_back("-color_range");
                args.push_back("pc");
            }
        } else {
            args.push_back("-pix_fmt");
            args.push_back(qsvHardwareUpload ? "qsv" : (externalUsingHardware_ ? "nv12" : "yuv420p"));
        }

        if (externalInputIsNv12_) {
            // convertBGRAtoNV12 produces limited-range BT.601 from SDR sRGB.
            // Untagged HD streams may be decoded as BT.709, shifting colors.
            args.insert(args.end(), {"-colorspace", "smpte170m",
                                     "-color_primaries", "bt709",
                                     "-color_trc", "iec61966-2-1",
                                     "-color_range", "tv"});
        }

        if (config_.codec == VideoCodec::VP9 && config_.requireEveryFrameKeyframe) {
            auto protectedOptions = detail::appendProtectedVp9Options(
                std::move(args),
                extraArgs);
            args = std::move(protectedOptions.args);
            for (const auto &rejected : protectedOptions.rejectedOptions) {
                spdlog::warn(
                    "[FFmpegEncoder] Ignoring VP9 option '{}' because dual-track alpha requires libvpx-vp9, zero lag, and every frame to be a keyframe",
                    rejected);
            }
        } else {
            args.insert(args.end(), extraArgs.begin(), extraArgs.end());
        }
        if (config_.codec == VideoCodec::H264) {
            args.push_back("-bsf:v");
            // AMF emits its live SPS/PPS after the AUD (-header_spacing 1).
            // Its initialization extradata can have different VUI metadata.
            // dump_extra prepends that stale SPS before the AUD, attaching it
            // to the preceding access unit in our pipe parser. External
            // outputs then reconnect on every GOP as the SPS alternates.
            args.push_back(encoderName == "h264_amf"
                ? "h264_metadata=aud=insert"
                : "h264_metadata=aud=insert,dump_extra=freq=keyframe");
            args.push_back("-f");
            args.push_back("h264");
        } else if (config_.codec == VideoCodec::H265) {
            // AMF already inserts AUDs via -aud 1. Some AMD drivers expose
            // extradata without a VPS, which makes hevc_metadata abort before
            // the first packet even though the in-band VPS/SPS/PPS are valid.
            if (encoderName != "hevc_amf") {
                args.push_back("-bsf:v");
                args.push_back("hevc_metadata=aud=insert");
            }
            args.push_back("-f");
            args.push_back("hevc");
        } else if (config_.codec == VideoCodec::AV1 || config_.codec == VideoCodec::VP9) {
            args.push_back("-f");
            args.push_back("ivf");
        }
        args.push_back("-");

        std::wstring command = quoteCommandArg(externalFfmpegPath_.wstring());
        for (const auto &arg : args) {
            command.push_back(L' ');
            command += quoteCommandArg(utf8ToWide(arg));
        }

        SECURITY_ATTRIBUTES sa = {};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;

        HANDLE childStdInRead = nullptr;
        HANDLE childStdInWrite = nullptr;
        HANDLE childStdOutRead = nullptr;
        HANDLE childStdOutWrite = nullptr;
        HANDLE childStdErrRead = nullptr;
        HANDLE childStdErrWrite = nullptr;
        HANDLE childStdErrFallback = nullptr;

        if (!CreatePipe(&childStdInRead, &childStdInWrite, &sa, 0) ||
            !SetHandleInformation(childStdInWrite, HANDLE_FLAG_INHERIT, 0)) {
            if (childStdInRead) CloseHandle(childStdInRead);
            if (childStdInWrite) CloseHandle(childStdInWrite);
            spdlog::warn("[FFmpegEncoder] Failed to create stdin pipe");
            return false;
        }

        if (!CreatePipe(&childStdOutRead, &childStdOutWrite, &sa, 0) ||
            !SetHandleInformation(childStdOutRead, HANDLE_FLAG_INHERIT, 0)) {
            CloseHandle(childStdInRead);
            CloseHandle(childStdInWrite);
            if (childStdOutRead) CloseHandle(childStdOutRead);
            if (childStdOutWrite) CloseHandle(childStdOutWrite);
            spdlog::warn("[FFmpegEncoder] Failed to create stdout pipe");
            return false;
        }

        if (!CreatePipe(&childStdErrRead, &childStdErrWrite, &sa, 0) ||
            !SetHandleInformation(childStdErrRead, HANDLE_FLAG_INHERIT, 0)) {
            if (childStdErrRead) CloseHandle(childStdErrRead);
            if (childStdErrWrite) CloseHandle(childStdErrWrite);
            childStdErrRead = nullptr;
            childStdErrWrite = nullptr;
            childStdErrFallback = CreateFileW(L"NUL",
                                              FILE_GENERIC_WRITE,
                                              FILE_SHARE_READ | FILE_SHARE_WRITE,
                                              &sa,
                                              OPEN_EXISTING,
                                              FILE_ATTRIBUTE_NORMAL,
                                              nullptr);
            if (childStdErrFallback == INVALID_HANDLE_VALUE) {
                childStdErrFallback = nullptr;
            }
            spdlog::warn("[FFmpegEncoder] Failed to create stderr pipe; FFmpeg stderr will not be captured");
        }

        STARTUPINFOW startupInfo = {};
        startupInfo.cb = sizeof(startupInfo);
        startupInfo.dwFlags = STARTF_USESTDHANDLES;
        startupInfo.hStdInput = childStdInRead;
        startupInfo.hStdOutput = childStdOutWrite;
        startupInfo.hStdError = childStdErrWrite ? childStdErrWrite : childStdErrFallback;

        PROCESS_INFORMATION processInfo = {};
        std::vector<wchar_t> mutableCommand(command.begin(), command.end());
        mutableCommand.push_back(L'\0');
        const BOOL spawned = CreateProcessW(
            externalFfmpegPath_.wstring().c_str(),
            mutableCommand.data(),
            nullptr,
            nullptr,
            TRUE,
            CREATE_NO_WINDOW,
            nullptr,
            nullptr,
            &startupInfo,
            &processInfo);

        CloseHandle(childStdInRead);
        CloseHandle(childStdOutWrite);
        if (childStdErrWrite) {
            CloseHandle(childStdErrWrite);
            childStdErrWrite = nullptr;
        }
        if (childStdErrFallback) {
            CloseHandle(childStdErrFallback);
            childStdErrFallback = nullptr;
        }

        if (!spawned) {
            CloseHandle(childStdInWrite);
            CloseHandle(childStdOutRead);
            if (childStdErrRead) {
                CloseHandle(childStdErrRead);
            }
            spdlog::warn("[FFmpegEncoder] CreateProcess failed for '{}'", externalFfmpegPath_.string());
            return false;
        }

        externalStdInWrite_ = childStdInWrite;
        externalStdOutRead_ = childStdOutRead;
        externalStdErrRead_ = childStdErrRead;
        externalProcess_ = processInfo.hProcess;
        externalThread_ = processInfo.hThread;
        externalFfmpegArgs_ = args;
        externalInputBuffer_.clear();
        externalFramesSubmitted_ = 0;
        externalPacketCount_ = 0;
        externalFirstPacketLogged_ = false;
        externalForceKeyframeRequested_ = false;
        externalIvfHeaderParsed_ = false;
        usingExternalFfmpeg_ = true;

        if (!startExternalIoWorkers()) {
            spdlog::warn("[FFmpegEncoder] Failed to start FFmpeg IO workers");
            shutdownExternalFfmpegNvenc();
            return false;
        }

        const DWORD waitResult = WaitForSingleObject(externalProcess_, 25);
        if (waitResult == WAIT_OBJECT_0) {
            DWORD exitCode = 0;
            GetExitCodeProcess(externalProcess_, &exitCode);
            spdlog::warn("[FFmpegEncoder] ffmpeg exited immediately (code={})", exitCode);
            shutdownExternalFfmpegNvenc();
            return false;
        }

        const char *loggedInputPixelFormat =
            externalInputIsGray_ ? "gray" : (externalInputIsNv12_ ? "nv12" : "bgra");
        spdlog::info("[FFmpegEncoder] Started FFmpeg pipeline: {} codec={} encoder={} input={}",
                     externalFfmpegPath_.string(),
                     videoCodecName(config_.codec),
                     encoderName,
                     loggedInputPixelFormat);
        // The exact argument vector, once per pipeline start. A latency or
        // rate-control question ("did `-delay 0` reach the encoder?") is
        // otherwise only answerable by reading this function, and the answer
        // depends on the live config rather than on the code.
        {
            std::string argvLine;
            for (const auto &arg : args) {
                argvLine.push_back(' ');
                argvLine += arg;
            }
            spdlog::info("[FFmpegEncoder] argv:{}", argvLine);
        }
        return true;
    }

    void shutdownExternalFfmpegNvenc() {
        {
            std::lock_guard<std::mutex> lock(externalIoMutex_);
            externalIoStopRequested_ = true;
        }
        externalIoCv_.notify_all();

        HANDLE stdInWrite = nullptr;
        {
            std::lock_guard<std::mutex> lock(externalIoMutex_);
            stdInWrite = externalStdInWrite_;
            externalStdInWrite_ = nullptr;
        }
        if (stdInWrite) {
            CloseHandle(stdInWrite);
        }

        if (externalProcess_) {
            DWORD waitResult = WaitForSingleObject(externalProcess_, 1200);
            if (waitResult == WAIT_TIMEOUT) {
                TerminateProcess(externalProcess_, 1);
                WaitForSingleObject(externalProcess_, 500);
            }
        }

        HANDLE stdOutRead = nullptr;
        {
            std::lock_guard<std::mutex> lock(externalIoMutex_);
            stdOutRead = externalStdOutRead_;
            externalStdOutRead_ = nullptr;
        }
        if (stdOutRead) {
            CloseHandle(stdOutRead);
        }

        HANDLE stdErrRead = nullptr;
        {
            std::lock_guard<std::mutex> lock(externalIoMutex_);
            stdErrRead = externalStdErrRead_;
            externalStdErrRead_ = nullptr;
        }
        if (stdErrRead) {
            CloseHandle(stdErrRead);
        }

        if (externalWriterThread_.joinable()) {
            externalWriterThread_.join();
        }
        if (externalReaderThread_.joinable()) {
            externalReaderThread_.join();
        }
        if (externalStderrThread_.joinable()) {
            externalStderrThread_.join();
        }

        if (externalThread_) {
            CloseHandle(externalThread_);
            externalThread_ = nullptr;
        }
        if (externalProcess_) {
            CloseHandle(externalProcess_);
            externalProcess_ = nullptr;
        }

        externalOutputBuffer_.clear();
        externalInputBuffer_.clear();
        externalReusableInputBuffers_.clear();
        externalFfmpegArgs_.clear();
        externalFramesSubmitted_ = 0;
        externalPacketCount_ = 0;
        externalPendingOutputPts_.clear();
        externalHeldPackets_.clear();
        externalLastSubmittedIdentity_ = std::numeric_limits<int64_t>::min();
        externalFirstPacketLogged_ = false;
        externalForceKeyframeRequested_ = false;
        externalIvfHeaderParsed_ = false;
        externalInputIsNv12_ = true;
        externalInputIsGray_ = false;
        externalIoStopRequested_ = false;
        externalWriterFailed_ = false;
        externalReaderFailed_ = false;
        externalStdErrRead_ = nullptr;
        externalPendingInputBytes_ = 0;
        externalFramesWritten_ = 0;
        externalEncoderName_.clear();
        externalUsingHardware_ = false;
        usingExternalFfmpeg_ = false;
    }

    bool restartExternalFfmpegNvenc(bool runWarmup) {
        if (!usingExternalFfmpeg_) {
            return false;
        }
        spdlog::info("[FFmpegEncoder] Restarting FFmpeg pipeline");
        shutdownExternalFfmpegNvenc();
        if (!initializeExternalFfmpegNvenc()) {
            spdlog::warn("[FFmpegEncoder] Failed to restart FFmpeg pipeline");
            lastEncodeFailureKind_.store(EncodeFailureKind::ProcessExited, std::memory_order_relaxed);
            return false;
        }
        if (runWarmup && !runWarmupProbeAndPrepareLivePipeline()) {
            spdlog::warn("[FFmpegEncoder] Restarted FFmpeg pipeline failed warm-up probe");
            shutdownExternalFfmpegNvenc();
            lastEncodeFailureKind_.store(EncodeFailureKind::Timeout, std::memory_order_relaxed);
            return false;
        }
        lastEncodeFailureKind_.store(EncodeFailureKind::None, std::memory_order_relaxed);
        return true;
    }

    bool recoverExternalFfmpegNvenc() {
        if (externalWarmupInProgress_) {
            // Initialization owns fallback selection. Restarting with another
            // warm-up from inside the warm-up probe would recurse forever when
            // an encoder process cannot start on this machine.
            shutdownExternalFfmpegNvenc();
            return false;
        }
        return restartExternalFfmpegNvenc(true);
    }

    // Hands back every packet the last encode calls parsed that did not belong
    // to the frame the call submitted, oldest first. The caller must send these
    // before the packet encode() returned, or the stream starves: with nothing
    // draining, every call holds the packet it parsed and never reaches its
    // own. Empty unless the external path parsed ahead of the submitted frame.
    std::vector<EncodedPacket> takePendingPackets() {
        if (!usingExternalFfmpeg_) {
            return {};
        }
        if (handoverFirstLivePacket_ && !externalWarmupInProgress_) {
            // The transient, NOT `handoverPrimingFrames_`. That one means
            // "handover was prepared" and stays 8 for the life of a primed
            // encoder, so gating on it disables the drain for the whole run:
            // the held list fills to its cap and the oldest held frames are
            // dropped for the rest of the session. `handoverFirstLivePacket_`
            // is the prefix that is still live - set by primeHandover, cleared
            // when the parser crosses the boundary - and nothing is released
            // until then.
            return {};
        }
        std::lock_guard<std::mutex> lock(externalIoMutex_);
        std::vector<EncodedPacket> drained;
        drained.reserve(externalHeldPackets_.size());
        while (!externalHeldPackets_.empty()) {
            drained.push_back(std::move(externalHeldPackets_.front()));
            externalHeldPackets_.pop_front();
        }
        return drained;
    }

    // Test-only: start the IO workers again while a set is already running. This is the exact
    // operation that used to terminate the process (assigning over a joinable std::thread aborts
    // with no message), so a test can pin the invariant deterministically instead of waiting for
    // the production path to hit it once in a dozen runs.
    bool restartExternalIoWorkersForTesting() { return startExternalIoWorkers(); }

    bool startExternalIoWorkers() {
        // The thread members below are assigned, not constructed: assigning over a joinable
        // std::thread calls std::terminate, which aborts the process with no message at all - the
        // hallmark of the SpoutCapture batching abort that arrived as "***Failed" with no text.
        // Every caller is expected to have shut the previous pipeline down first; joining here as
        // well makes a broken expectation a clean restart instead of a silent terminate. It is a
        // no-op on the normal path, where the threads were already joined by the shutdown.
        if (externalWriterThread_.joinable() || externalReaderThread_.joinable() ||
            externalStderrThread_.joinable()) {
            // Refuse, do not join. The threads are std::thread members that this function ASSIGNS,
            // and assigning over a joinable std::thread calls std::terminate - the silent abort this
            // guard exists for. Joining here is not an alternative: the reader blocks in ReadFile on
            // the child until its handle is closed, which only shutdownExternalFfmpegNvenc() does,
            // so joining here would hang instead of aborting. A second start over live threads is a
            // lifecycle error in the caller; the old pipeline keeps running and the caller's failure
            // path calls shutdown, which is the sequence that knows how to tear it down.
            spdlog::warn("[FFmpegEncoder] Refusing to start the IO workers over live threads");
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(externalIoMutex_);
            externalIoStopRequested_ = false;
            externalWriterFailed_ = false;
            externalReaderFailed_ = false;
            externalInputQueue_.clear();
            externalReusableInputBuffers_.clear();
            externalPendingOutputPts_.clear();
            externalHeldPackets_.clear();
            externalLastSubmittedIdentity_ = std::numeric_limits<int64_t>::min();
            externalOutputBuffer_.clear();
            externalPendingInputBytes_ = 0;
            externalFramesWritten_ = 0;
        }

        try {
            externalWriterThread_ = std::thread([this]() { externalWriterLoop(); });
            externalReaderThread_ = std::thread([this]() { externalReaderLoop(); });
            if (externalStdErrRead_) {
                externalStderrThread_ = std::thread([this]() { externalStderrLoop(); });
            }
        } catch (const std::exception &e) {
            spdlog::warn("[FFmpegEncoder] Failed to start IO worker thread: {}", e.what());
            {
                std::lock_guard<std::mutex> lock(externalIoMutex_);
                externalIoStopRequested_ = true;
            }
            externalIoCv_.notify_all();
            if (externalWriterThread_.joinable()) {
                externalWriterThread_.join();
            }
            if (externalReaderThread_.joinable()) {
                externalReaderThread_.join();
            }
            if (externalStderrThread_.joinable()) {
                externalStderrThread_.join();
            }
            return false;
        } catch (...) {
            spdlog::warn("[FFmpegEncoder] Failed to start IO worker thread (unknown exception)");
            {
                std::lock_guard<std::mutex> lock(externalIoMutex_);
                externalIoStopRequested_ = true;
            }
            externalIoCv_.notify_all();
            if (externalWriterThread_.joinable()) {
                externalWriterThread_.join();
            }
            if (externalReaderThread_.joinable()) {
                externalReaderThread_.join();
            }
            if (externalStderrThread_.joinable()) {
                externalStderrThread_.join();
            }
            return false;
        }
        return true;
    }

    static void logFfmpegStderrLine(std::string line) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
            line.pop_back();
        }
        if (!line.empty()) {
            spdlog::warn("[FFmpegEncoder] stderr: {}", line);
        }
    }

    void externalWriterLoop() {
        for (;;) {
            std::vector<uint8_t> frame;
            {
                std::unique_lock<std::mutex> lock(externalIoMutex_);
                externalIoCv_.wait(lock, [this]() {
                    return externalIoStopRequested_ || !externalInputQueue_.empty();
                });
                if (externalIoStopRequested_) {
                    return;
                }
                if (externalInputQueue_.empty()) {
                    continue;
                }
                frame = std::move(externalInputQueue_.front());
                externalInputQueue_.pop_front();
                if (externalPendingInputBytes_ >= frame.size()) {
                    externalPendingInputBytes_ -= frame.size();
                } else {
                    externalPendingInputBytes_ = 0;
                }
                externalIoCv_.notify_all();
            }

            // The pipe figure, measured rather than inferred: `offset` is the sum
            // of what WriteFile reported, and the bracket is the whole write loop
            // for this frame including any backpressure inside WriteFile.
            const auto writeStart = std::chrono::steady_clock::now();
            size_t offset = 0;
            while (offset < frame.size()) {
                HANDLE stdInHandle = nullptr;
                {
                    std::lock_guard<std::mutex> lock(externalIoMutex_);
                    if (externalIoStopRequested_) {
                        return;
                    }
                    stdInHandle = externalStdInWrite_;
                }

                if (!stdInHandle) {
                    std::lock_guard<std::mutex> lock(externalIoMutex_);
                    externalWriterFailed_ = true;
                    externalIoStopRequested_ = true;
                    externalIoCv_.notify_all();
                    return;
                }

                const DWORD chunkBytes = static_cast<DWORD>(std::min<size_t>(64 * 1024, frame.size() - offset));
                DWORD bytesWritten = 0;
                const BOOL writeOk = WriteFile(stdInHandle,
                                               frame.data() + offset,
                                               chunkBytes,
                                               &bytesWritten,
                                               nullptr);
                if (!writeOk || bytesWritten == 0) {
                    const DWORD err = GetLastError();
                    if (err != ERROR_BROKEN_PIPE && err != ERROR_NO_DATA && err != ERROR_INVALID_HANDLE) {
                        spdlog::warn("[FFmpegEncoder] FFmpeg writer thread failed to write frame chunk (err={})", err);
                    }
                    std::lock_guard<std::mutex> lock(externalIoMutex_);
                    externalWriterFailed_ = true;
                    externalIoStopRequested_ = true;
                    externalIoCv_.notify_all();
                    return;
                }
                offset += bytesWritten;
            }

            // The writer's own byte count for this frame, from WriteFile rather
            // than from the buffer's size.
            if (ingestDiag_) {
                const auto writeUs =
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - writeStart)
                        .count();
                ingestDiag_->recordWriter(static_cast<int64_t>(offset), writeUs);
            }

            {
                std::lock_guard<std::mutex> lock(externalIoMutex_);
                externalFramesWritten_++;
                if (!externalIoStopRequested_ && externalReusableInputBuffers_.size() < 4) {
                    frame.clear();
                    externalReusableInputBuffers_.push_back(std::move(frame));
                }
            }
            externalIoCv_.notify_all();
        }
    }

    void externalReaderLoop() {
        std::array<uint8_t, 65536> chunk = {};
        for (;;) {
            HANDLE stdOutHandle = nullptr;
            {
                std::lock_guard<std::mutex> lock(externalIoMutex_);
                if (externalIoStopRequested_) {
                    return;
                }
                stdOutHandle = externalStdOutRead_;
            }

            if (!stdOutHandle) {
                return;
            }

            DWORD bytesRead = 0;
            const BOOL readOk = ReadFile(stdOutHandle, chunk.data(), static_cast<DWORD>(chunk.size()), &bytesRead, nullptr);
            if (!readOk || bytesRead == 0) {
                const DWORD err = GetLastError();
                if (err != ERROR_BROKEN_PIPE && err != ERROR_NO_DATA && err != ERROR_INVALID_HANDLE) {
                    std::lock_guard<std::mutex> lock(externalIoMutex_);
                    if (!externalIoStopRequested_) {
                        spdlog::warn("[FFmpegEncoder] FFmpeg reader thread failed to read output (err={})", err);
                        externalReaderFailed_ = true;
                        externalIoStopRequested_ = true;
                    }
                }
                externalIoCv_.notify_all();
                return;
            }

            {
                std::lock_guard<std::mutex> lock(externalIoMutex_);
                externalOutputBuffer_.insert(externalOutputBuffer_.end(), chunk.begin(), chunk.begin() + bytesRead);
            }
            externalIoCv_.notify_all();
        }
    }

    void externalStderrLoop() {
        std::array<char, 4096> chunk = {};
        std::string pending;
        for (;;) {
            HANDLE stdErrHandle = nullptr;
            {
                std::lock_guard<std::mutex> lock(externalIoMutex_);
                if (externalIoStopRequested_) {
                    break;
                }
                stdErrHandle = externalStdErrRead_;
            }

            if (!stdErrHandle) {
                break;
            }

            DWORD bytesRead = 0;
            const BOOL readOk = ReadFile(stdErrHandle, chunk.data(), static_cast<DWORD>(chunk.size()), &bytesRead, nullptr);
            if (!readOk || bytesRead == 0) {
                break;
            }

            pending.append(chunk.data(), bytesRead);
            size_t lineStart = 0;
            for (;;) {
                const size_t lineEnd = pending.find('\n', lineStart);
                if (lineEnd == std::string::npos) {
                    break;
                }
                logFfmpegStderrLine(pending.substr(lineStart, lineEnd - lineStart + 1));
                lineStart = lineEnd + 1;
            }
            if (lineStart > 0) {
                pending.erase(0, lineStart);
            }
            if (pending.size() > 8192) {
                logFfmpegStderrLine(pending);
                pending.clear();
            }
        }

        logFfmpegStderrLine(pending);
    }

    enum class ExternalEnqueueResult {
        Queued,
        InvalidInput,
        Backpressure,
        OutputStalled,
        IoFailure
    };

    ExternalEnqueueResult enqueueExternalInputFrame(std::vector<uint8_t> frame, int64_t timestamp) {
        constexpr size_t kMaxQueuedFrames = 3;
        constexpr size_t kMaxQueuedBytes = 64 * 1024 * 1024;
        // How many submitted source identities may be outstanding before the
        // encoder is declared stalled. A hardware encoder emits its first access
        // unit within a handful of frames (measured: hevc_nvenc warms on frames
        // 4-10 at 2560x720), so a tight bound detects a dead hardware pipeline
        // sooner. Software encoders do not: libkvazaar's cold start needs well
        // over sixteen frames of input before it emits anything, and the
        // hardware-sized bound therefore rejected the whole software HEVC path
        // during warm-up ("accepted input without producing output"). Measured
        // through this pipeline, the software path needs more than 16 and fewer
        // than 64 frames at both shipped packed geometries: 22 at 2560x720 and
        // 21 at 3840x1080.
        constexpr size_t kHardwareOutstandingOutputFrames = 16;
        constexpr size_t kSoftwareOutstandingOutputFrames = 64;

        if (frame.empty()) {
            return ExternalEnqueueResult::InvalidInput;
        }

        std::unique_lock<std::mutex> lock(externalIoMutex_);
        if (externalWriterFailed_ || externalReaderFailed_ || externalIoStopRequested_) {
            return ExternalEnqueueResult::IoFailure;
        }

        if (externalInputQueue_.size() >= kMaxQueuedFrames) {
            // Frame depth and byte depth are different walls. Counted where the
            // refusal happens, before returning, so the counter and the rejection
            // cannot drift apart.
            if (ingestDiag_) {
                ingestDiag_->recordIngestBackpressure(false);
            }
            return ExternalEnqueueResult::Backpressure;
        }

        if (externalWriterFailed_ || externalReaderFailed_ || externalIoStopRequested_) {
            return ExternalEnqueueResult::IoFailure;
        }
        if ((externalPendingInputBytes_ + frame.size()) > kMaxQueuedBytes) {
            if (ingestDiag_) {
                ingestDiag_->recordIngestBackpressure(true);
            }
            return ExternalEnqueueResult::Backpressure;
        }

        const size_t outstandingBound = externalUsingHardware_
            ? kHardwareOutstandingOutputFrames
            : kSoftwareOutstandingOutputFrames;
        if (externalPendingOutputPts_.size() >= outstandingBound ||
            !externalPendingOutputPts_.tryPush(timestamp)) {
            if (ingestDiag_) {
                ingestDiag_->recordIngestStall();
            }
            return ExternalEnqueueResult::OutputStalled;
        }
        externalPendingInputBytes_ += frame.size();
        externalInputQueue_.push_back(std::move(frame));
        if (ingestDiag_) {
            ingestDiag_->recordQueueDepth(externalInputQueue_.size(), externalPendingInputBytes_);
        }
        externalIoCv_.notify_all();
        return ExternalEnqueueResult::Queued;
    }

    void resizeExternalInputBuffer(size_t frameSize) {
        if (externalInputBuffer_.capacity() < frameSize) {
            std::lock_guard<std::mutex> lock(externalIoMutex_);
            auto best = externalReusableInputBuffers_.end();
            for (auto it = externalReusableInputBuffers_.begin(); it != externalReusableInputBuffers_.end(); ++it) {
                if (it->capacity() >= frameSize &&
                    (best == externalReusableInputBuffers_.end() || it->capacity() < best->capacity())) {
                    best = it;
                }
            }
            if (best != externalReusableInputBuffers_.end()) {
                externalInputBuffer_ = std::move(*best);
                externalReusableInputBuffers_.erase(best);
            }
        }
        externalInputBuffer_.resize(frameSize);
    }

    bool prepareExternalInputFrame(const CapturedFrame &input) {
        const int dstW = std::max(1, config_.width);
        const int dstH = std::max(1, config_.height);

        if (externalInputIsGray_) {
            // Gray (Y-plane only) for VP9 alpha encoder.
            if (input.format != CapturedFrame::Format::Gray) {
                spdlog::warn("[FFmpegEncoder] Expected Gray input for VP9 alpha encoder, got format {}",
                             static_cast<int>(input.format));
                return false;
            }
            if (input.data.empty() || input.width <= 0 || input.height <= 0) {
                return false;
            }
            const size_t frameSize = static_cast<size_t>(dstW) * static_cast<size_t>(dstH);
            resizeExternalInputBuffer(frameSize);
            if (input.width == dstW && input.height == dstH &&
                input.data.size() >= frameSize) {
                std::memcpy(externalInputBuffer_.data(), input.data.data(), frameSize);
            } else {
                // Nearest-neighbor scale for gray frame.
                const int srcStride = input.stride > 0 ? input.stride : input.width;
                for (int y = 0; y < dstH; ++y) {
                    const int srcY = (y * input.height) / dstH;
                    for (int x = 0; x < dstW; ++x) {
                        const int srcX = (x * input.width) / dstW;
                        const size_t srcIdx = static_cast<size_t>(srcY) * static_cast<size_t>(srcStride) +
                                             static_cast<size_t>(srcX);
                        const size_t dstIdx = static_cast<size_t>(y) * static_cast<size_t>(dstW) +
                                             static_cast<size_t>(x);
                        externalInputBuffer_[dstIdx] = srcIdx < input.data.size() ? input.data[srcIdx] : 0;
                    }
                }
            }
            return true;
        }

        if (isNv12PassthroughInput(input, externalInputIsNv12_)) {
            // Which path this is depends on the CODEC, not on a fallback order.
            // `initialize()` sets `requireExternalFfmpeg = forceFfmpegNvenc ||
            // codec != H264 || (explicit selection && QuickSync)` and then calls
            // initializeExternalFfmpegNvenc(), so every non-H.264 codec - AV1,
            // HEVC, VP9 - reaches THIS function as its primary path, and MF is
            // the H.264 (and non-FFmpeg-selected) path. A comment here once said
            // this was "the FALLBACK path, not the live one", which is backwards
            // and is easy to believe because initialize() logs "Initializing MF
            // encoder" before it decides; that log is emitted before the branch,
            // not by it.
            //
            // The branch exists because this path rejected every non-BGRA frame
            // outright, so the fused packer's NV12 output could not be encoded
            // here at all. Same predicate and same refusal as the MF branch, for
            // the same reason: there is no resample behind a passthrough.
            if (!nv12PassthroughGeometryMatches(input, dstW, dstH)) {
                spdlog::error(
                    "[FFmpegEncoder] Refusing an NV12 passthrough: the frame is {}x{} and the encoder "
                    "is configured {}x{}. A passthrough cannot resample",
                    input.width,
                    input.height,
                    dstW,
                    dstH);
                return false;
            }
            const size_t frameSize = static_cast<size_t>(dstW) * static_cast<size_t>(dstH) * 3 / 2;
            resizeExternalInputBuffer(frameSize);
            std::memcpy(externalInputBuffer_.data(), input.data.data(), frameSize);
            return true;
        }

        if (input.format != CapturedFrame::Format::BGRA) {
            spdlog::warn("[FFmpegEncoder] Unsupported input pixel format {}", static_cast<int>(input.format));
            return false;
        }
        if (input.data.empty() || input.width <= 0 || input.height <= 0 || input.stride < (input.width * 4)) {
            return false;
        }

        if (externalInputIsNv12_) {
            const size_t frameSize = static_cast<size_t>(dstW) * static_cast<size_t>(dstH) * 3 / 2;
            resizeExternalInputBuffer(frameSize);
            convertBGRAtoNV12(input.data.data(),
                              input.width,
                              input.height,
                              input.stride,
                              externalInputBuffer_.data(),
                              dstW,
                              dstH);
            return true;
        }

        const size_t frameSize = static_cast<size_t>(dstW) * static_cast<size_t>(dstH) * 4;
        resizeExternalInputBuffer(frameSize);
        if (input.width == dstW &&
            input.height == dstH &&
            input.stride == dstW * 4 &&
            input.data.size() >= frameSize) {
            std::memcpy(externalInputBuffer_.data(), input.data.data(), frameSize);
            return true;
        }

        convertBGRAtoRGB32(input.data.data(),
                           input.width,
                           input.height,
                           input.stride,
                           externalInputBuffer_.data(),
                           dstW,
                           dstH);
        return true;
    }

    static size_t findAnnexBStartCode(const std::vector<uint8_t> &data, size_t from, size_t &prefixLength) {
        prefixLength = 0;
        if (data.size() < 4) {
            return std::string::npos;
        }
        for (size_t i = from; i + 3 < data.size(); ++i) {
            if (data[i] == 0 && data[i + 1] == 0) {
                if (data[i + 2] == 1) {
                    prefixLength = 3;
                    return i;
                }
                if (data[i + 2] == 0 && data[i + 3] == 1) {
                    prefixLength = 4;
                    return i;
                }
            }
        }
        return std::string::npos;
    }

    static uint8_t annexBNalType(const std::vector<uint8_t> &packet,
                                 size_t pos,
                                 size_t prefixLength,
                                 VideoCodec codec) {
        if (pos + prefixLength >= packet.size()) {
            return 0;
        }
        if (codec == VideoCodec::H265) {
            return static_cast<uint8_t>((packet[pos + prefixLength] >> 1) & 0x3F);
        }
        return static_cast<uint8_t>(packet[pos + prefixLength] & 0x1F);
    }

    static bool packetContainsKeyframe(const std::vector<uint8_t> &packet, VideoCodec codec) {
        if (codec == VideoCodec::H264) {
            return detail::h264AccessUnitIsKeyframe(
                packet,
                detail::H264BitstreamFormat::AnnexB);
        }
        size_t pos = 0;
        size_t prefixLength = 0;
        while ((pos = findAnnexBStartCode(packet, pos, prefixLength)) != std::string::npos) {
            if (pos + prefixLength >= packet.size()) {
                break;
            }
            const uint8_t nalType = annexBNalType(packet, pos, prefixLength, codec);
            if (codec == VideoCodec::H265) {
                if (nalType >= 16 && nalType <= 23) {
                    return true;
                }
            }
            pos += prefixLength;
        }
        return false;
    }

    static bool packetContainsVcl(const std::vector<uint8_t> &packet, VideoCodec codec) {
        size_t pos = 0;
        size_t prefixLength = 0;
        while ((pos = findAnnexBStartCode(packet, pos, prefixLength)) != std::string::npos) {
            if (pos + prefixLength >= packet.size()) {
                break;
            }
            const uint8_t nalType = annexBNalType(packet, pos, prefixLength, codec);
            if (codec == VideoCodec::H265) {
                if (nalType <= 31) {
                    return true;
                }
            } else {
                if (nalType == 1 || nalType == 5) {
                    return true;
                }
            }
            pos += prefixLength;
        }
        return false;
    }

    static bool isAnnexBAud(VideoCodec codec, uint8_t nalType) {
        if (codec == VideoCodec::H265) {
            return nalType == 35;
        }
        return nalType == 9;
    }

    bool popExternalAnnexBPacket(EncodedPacket &output) {
        while (!externalOutputBuffer_.empty()) {
            size_t firstAud = std::string::npos;
            size_t secondAud = std::string::npos;
            size_t pos = 0;
            size_t prefixLength = 0;
            while ((pos = findAnnexBStartCode(externalOutputBuffer_, pos, prefixLength)) != std::string::npos) {
                if (pos + prefixLength >= externalOutputBuffer_.size()) {
                    break;
                }
                const uint8_t nalType = annexBNalType(externalOutputBuffer_, pos, prefixLength, config_.codec);
                if (isAnnexBAud(config_.codec, nalType)) {
                    if (firstAud == std::string::npos) {
                        firstAud = pos;
                    } else {
                        secondAud = pos;
                        break;
                    }
                }
                pos += prefixLength;
            }

            size_t packetEnd = std::string::npos;
            if (secondAud != std::string::npos) {
                packetEnd = secondAud;
            } else if (firstAud == std::string::npos && externalOutputBuffer_.size() >= 4096) {
                // Fallback path for builds that do not emit AUD NAL units.
                packetEnd = externalOutputBuffer_.size();
            } else {
                return false;
            }

            if (packetEnd == 0 || packetEnd > externalOutputBuffer_.size()) {
                return false;
            }

            std::vector<uint8_t> candidate(externalOutputBuffer_.begin(),
                                           externalOutputBuffer_.begin() + packetEnd);
            externalOutputBuffer_.erase(externalOutputBuffer_.begin(), externalOutputBuffer_.begin() + packetEnd);
            if (candidate.empty()) {
                continue;
            }

            if (!packetContainsVcl(candidate, config_.codec)) {
                continue;
            }

            output.data = std::move(candidate);
            int64_t pts = 0;
            int64_t sourceTimestamp = std::numeric_limits<int64_t>::min();
            if (externalPendingOutputPts_.tryPop(pts)) {
                sourceTimestamp = pts;
            } else {
                pts = (externalPacketCount_ * 10000000LL) / std::max(1, config_.frameRate);
            }
            output.pts = pts;
            output.dts = pts;
            output.sourceTimestamp = sourceTimestamp;
            output.codec = config_.codec;
            output.isKeyframe = packetContainsKeyframe(output.data, config_.codec);
            externalPacketCount_++;

            if (!externalFirstPacketLogged_) {
                spdlog::info("[FFmpegEncoder] First packet encoded successfully, size={}", output.data.size());
                externalFirstPacketLogged_ = true;
            }
            return true;
        }
        return false;
    }

    static uint32_t readLe32(const uint8_t *data) {
        return static_cast<uint32_t>(data[0]) |
               (static_cast<uint32_t>(data[1]) << 8) |
               (static_cast<uint32_t>(data[2]) << 16) |
               (static_cast<uint32_t>(data[3]) << 24);
    }

    bool popExternalIvfPacket(EncodedPacket &output) {
        if (!externalIvfHeaderParsed_) {
            if (externalOutputBuffer_.size() < 32) {
                return false;
            }
            if (!(externalOutputBuffer_[0] == 'D' &&
                  externalOutputBuffer_[1] == 'K' &&
                  externalOutputBuffer_[2] == 'I' &&
                  externalOutputBuffer_[3] == 'F')) {
                spdlog::warn("[FFmpegEncoder] Unexpected IVF stream header");
                return false;
            }
            externalOutputBuffer_.erase(externalOutputBuffer_.begin(), externalOutputBuffer_.begin() + 32);
            externalIvfHeaderParsed_ = true;
        }

        if (externalOutputBuffer_.size() < 12) {
            return false;
        }
        const uint32_t frameSize = readLe32(externalOutputBuffer_.data());
        if (frameSize == 0) {
            externalOutputBuffer_.erase(externalOutputBuffer_.begin(), externalOutputBuffer_.begin() + 12);
            return false;
        }
        // Folded in size_t: a corrupt 32-bit length must not wrap the check.
        const size_t packetBytes = detail::externalIvfPacketBytes(frameSize);
        if (externalOutputBuffer_.size() < packetBytes) {
            return false;
        }

        output.data.assign(externalOutputBuffer_.begin() + 12,
                           externalOutputBuffer_.begin() + packetBytes);
        externalOutputBuffer_.erase(externalOutputBuffer_.begin(),
                                    externalOutputBuffer_.begin() + packetBytes);
        int64_t queuedSourceTimestamp = 0;
        if (externalPendingOutputPts_.tryPop(queuedSourceTimestamp)) {
            output.pts = queuedSourceTimestamp;
            output.sourceTimestamp = output.pts;
        } else {
            output.pts = (externalPacketCount_ * 10000000LL) / std::max(1, config_.frameRate);
            output.sourceTimestamp = std::numeric_limits<int64_t>::min();
        }
        output.dts = output.pts;
        output.codec = config_.codec;
        // Derive the flag from the encoded IVF payload. Configuration intent is
        // not proof that a packet is independently decodable.
        output.isKeyframe = detail::ivfFrameIsKeyframe(config_.codec, output.data);
        externalPacketCount_++;

        if (!externalFirstPacketLogged_) {
            spdlog::info("[FFmpegEncoder] First packet encoded successfully, size={}", output.data.size());
            externalFirstPacketLogged_ = true;
        }
        return true;
    }

    bool popExternalPacket(EncodedPacket &output) {
        if (handoverPrimingFrames_ > 0 && !externalWarmupInProgress_) {
            while (popExternalAnnexBPacket(output)) {
                if (output.sourceTimestamp == std::numeric_limits<int64_t>::min()) {
                    handoverPrefixKeyframeSeen_ = handoverPrefixKeyframeSeen_ || output.isKeyframe;
                    output = {};
                    continue;
                }
                if (handoverFirstLivePacket_) {
                    if (!output.isKeyframe) {
                        spdlog::error("[FFmpegEncoder] Refusing non-keyframe at prepared handover boundary");
                        output = {};
                        continue;
                    }
                    handoverFirstLivePacket_ = false;
                    spdlog::info("[FFmpegEncoder] Prepared handover first live keyframe source={}", output.sourceTimestamp);
                }
                return true;
            }
            return false;
        }
        if (externalOutputFormat_ == ExternalOutputFormat::Ivf) {
            return popExternalIvfPacket(output);
        }
        return popExternalAnnexBPacket(output);
    }

    // Parse buffered packets in order and answer only with the packet whose
    // identity this call can be answered with. Packets for other frames are held
    // in externalHeldPackets_ (parse = submission order); the caller drains and
    // sends them BEFORE the returned packet, so the stream stays submitted frames,
    // in order, once each.
    //
    // Answer identity depends on framing:
    //   IVF (AV1/VP9), length-delimited: this call's submitted frame.
    //   Annex-B (H.264/H.265): this call's frame closes the PREVIOUS access unit,
    //     so the answer is the previously submitted frame's identity. Answering
    //     with whatever parsed would lag one frame permanently.
    // Waiting for the target is the caller's bounded wait; this never answers with
    // another frame's packet. Caller must hold externalIoMutex_.
    bool popExternalPacketForIdentity(int64_t submittedIdentity,
                                      int64_t previousSubmittedIdentity,
                                      EncodedPacket &output) {
        constexpr std::size_t kMaxHeldExternalPackets = 64;
        constexpr int kMaxParsesPerCall = 2;
        // The identity the child pipeline reports lags the frame that was written:
        // measured at two calls on IVF and one on Annex-B, so matching a single
        // expected identity missed on every call once upstream's rewritten external
        // loop set that depth. The rule is order-based instead - packets arrive in
        // submission order, so the oldest buffered packet belongs to the oldest
        // outstanding frame, and it carries its own identity for the caller.
        (void)previousSubmittedIdentity;
        for (int parsed = 0; parsed < kMaxParsesPerCall; ++parsed) {
            EncodedPacket candidate;
            if (!popExternalPacket(candidate)) {
                break;
            }
            if (candidate.sourceTimestamp == std::numeric_limits<int64_t>::min()) {
                // A discard-marked preparation frame. Preparation output never
                // reaches the live path, so drop it rather than returning it.
                continue;
            }
            if (candidate.sourceTimestamp <= submittedIdentity) {
                output = std::move(candidate);
                return true;
            }
            externalHeldPackets_.push_back(std::move(candidate));
            if (externalHeldPackets_.size() > kMaxHeldExternalPackets) {
                externalHeldPackets_.pop_front();
                ++externalHeldPacketDrops_;
                if (ingestDiag_) {
                    // On the diagnostic as well as in the log below: whether
                    // this cap is ever reached is a property of the run, and a
                    // warn line alone cannot answer it for a window.
                    ingestDiag_->recordExternalHeldDrop();
                }
                if (externalHeldPacketDrops_ == 1 || (externalHeldPacketDrops_ % 300) == 0) {
                    spdlog::warn(
                        "[FFmpegEncoder] Held FFmpeg packet ceiling reached; dropped the oldest held packet (dropped={})",
                        externalHeldPacketDrops_);
                }
            }
        }
        return false;
    }

    bool encodeExternalFfmpegNvenc(const CapturedFrame &input,
                                   EncodedPacket &output,
                                   int64_t sourceTimestamp) {
        if (!usingExternalFfmpeg_ || !externalStdInWrite_ || !externalStdOutRead_ || !externalProcess_) {
            lastEncodeFailureKind_.store(EncodeFailureKind::ProcessExited, std::memory_order_relaxed);
            return false;
        }

        if (externalForceKeyframeRequested_) {
            externalForceKeyframeRequested_ = false;
            recoverExternalFfmpegNvenc();
            if (!usingExternalFfmpeg_) {
                lastEncodeFailureKind_.store(EncodeFailureKind::ProcessExited, std::memory_order_relaxed);
                return false;
            }
        }

        if (WaitForSingleObject(externalProcess_, 0) == WAIT_OBJECT_0) {
            DWORD exitCode = 0;
            GetExitCodeProcess(externalProcess_, &exitCode);
            spdlog::warn("[FFmpegEncoder] ffmpeg process exited unexpectedly (code={})", exitCode);
            lastEncodeFailureKind_.store(EncodeFailureKind::ProcessExited, std::memory_order_relaxed);
            if (!recoverExternalFfmpegNvenc()) {
                spdlog::error("[FFmpegEncoder] Failed to recover FFmpeg after unexpected process exit");
            }
            lastEncodeFailureKind_.store(EncodeFailureKind::ProcessExited, std::memory_order_relaxed);
            return false;
        }

        if (!prepareExternalInputFrame(input)) {
            lastEncodeFailureKind_.store(EncodeFailureKind::InvalidInput, std::memory_order_relaxed);
            return false;
        }

        // On this branch the size invariant is derived by construction: the buffer
        // was sized from config_.width/height and prepareExternalInputFrame already
        // refused mismatched frames, so the comparison cannot fail. The check with
        // teeth is nv12PassthroughGeometryMatches(); removing it is a heap
        // over-read. The counter can still fire on the BGRA conversion arm, and the
        // MF branch records the frame's own size (a real measurement).
        if (ingestDiag_ && externalInputIsNv12_) {
            ingestDiag_->recordIngestBytes(externalInputBuffer_.size(), input.width, input.height);
        }

        const ExternalEnqueueResult enqueueResult =
            enqueueExternalInputFrame(std::move(externalInputBuffer_), sourceTimestamp);
        if (enqueueResult != ExternalEnqueueResult::Queued) {
            if (enqueueResult == ExternalEnqueueResult::IoFailure) {
                spdlog::warn("[FFmpegEncoder] FFmpeg IO worker rejected input; restarting pipeline");
                lastEncodeFailureKind_.store(EncodeFailureKind::IoFailure, std::memory_order_relaxed);
                if (recoverExternalFfmpegNvenc()) {
                    lastEncodeFailureKind_.store(
                        EncodeFailureKind::IoFailure,
                        std::memory_order_relaxed);
                }
            } else if (enqueueResult == ExternalEnqueueResult::OutputStalled) {
                spdlog::warn(
                    "[FFmpegEncoder] FFmpeg accepted input without producing output; restarting the bounded identity pipeline");
                lastEncodeFailureKind_.store(
                    EncodeFailureKind::OutputStalled,
                    std::memory_order_relaxed);
                if (recoverExternalFfmpegNvenc()) {
                    // restartExternalFfmpegNvenc() clears its own transient
                    // status on success. Preserve the rejection observed by
                    // this encode call so callers can distinguish the bounded
                    // stall from an ordinary no-output-yet timeout.
                    lastEncodeFailureKind_.store(
                        EncodeFailureKind::OutputStalled,
                        std::memory_order_relaxed);
                }
            } else if (enqueueResult == ExternalEnqueueResult::Backpressure) {
                spdlog::warn("[FFmpegEncoder] FFmpeg input queue is full; skipping frame while encoder catches up");
                lastEncodeFailureKind_.store(EncodeFailureKind::Backpressure, std::memory_order_relaxed);
            } else {
                lastEncodeFailureKind_.store(EncodeFailureKind::InvalidInput, std::memory_order_relaxed);
            }
            return false;
        }
        externalFramesSubmitted_++;
        // The identity this call can be answered with on the Annex-B paths: the
        // access unit this frame closes belongs to the frame submitted on the
        // previous accepted call, so that is the target for THIS call's wait.
        // The member is then advanced to this call's own identity, which is the
        // next call's target.
        const int64_t previousSubmittedIdentity = externalLastSubmittedIdentity_;
        externalLastSubmittedIdentity_ = sourceTimestamp;

        int waitBudgetMs = std::max(10, (3000 / std::max(1, config_.frameRate)));
        // The first live access unit cannot be closed by this call's frame: an
        // Annex-B access unit ends where the next one begins. The budget is
        // therefore zero - do not wait - but the parse below still has to run:
        // it is what crosses the prepared handover boundary, and while
        // handoverFirstLivePacket_ is true it is the ONLY parse, because the
        // wait loop's body never executes.
        // Hardware encoding and pipe IO already run asynchronously. Once the
        // pipeline is producing packets, waiting here for a later access unit
        // can hold up the very next input it needs and exceed a 60 fps slot.
        // Keep the bounded input/PTS queues intact; collect ready output now
        // and let the output pacer admit the next frame on time.
        // Length-delimited IVF output does not need a following frame boundary;
        // retain its existing wait to avoid adding a frame of delivery latency.
        if (externalUsingHardware_ && config_.lowLatency && externalOutputFormat_ == ExternalOutputFormat::AnnexB &&
            externalFirstPacketLogged_ && !externalWarmupInProgress_) waitBudgetMs = 0;
        // During the warm-up probe there is no previous identity to match, so a
        // wait can only end in the timeout. Waiting it out is not merely wasted
        // time: it withholds the input the cold encoder needs to emit its first
        // access unit, which is exactly the self-blocking wait the external path
        // already documents. A software encoder's start-up needs tens of frames,
        // so per-frame waits stretched the probe past its own deadline and the
        // encoder was declared stalled before it could ever produce output.
        if (externalWarmupInProgress_) waitBudgetMs = 0;
        if (handoverFirstLivePacket_) waitBudgetMs = 0;
        // No previous identity means no Annex-B access unit can be completed by
        // this call, so there is nothing to wait for: the target identity cannot
        // be matched. Waiting the budget here would delay the next submission by
        // a whole interval at every stream start, and again after every pipeline
        // recovery, to reach a conclusion already known. Parse once and fall
        // through to the failure path instead.
        if (externalOutputFormat_ == ExternalOutputFormat::AnnexB &&
            previousSubmittedIdentity == std::numeric_limits<int64_t>::min()) {
            waitBudgetMs = 0;
        }
        if (config_.codec == VideoCodec::VP9) {
            waitBudgetMs = std::max(waitBudgetMs, std::max(100, (6000 / std::max(1, config_.frameRate))));
            if (!externalFirstPacketLogged_) {
                waitBudgetMs = std::max(waitBudgetMs, 500);
            }
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(waitBudgetMs);
        while (std::chrono::steady_clock::now() < deadline) {
            size_t observedOutputBytes = 0;
            {
                std::lock_guard<std::mutex> lock(externalIoMutex_);
                if (popExternalPacketForIdentity(sourceTimestamp, previousSubmittedIdentity, output)) {
                    return true;
                }
                if (externalWriterFailed_ || externalReaderFailed_) {
                    break;
                }
                observedOutputBytes = externalOutputBuffer_.size();
            }

            if (WaitForSingleObject(externalProcess_, 0) == WAIT_OBJECT_0) {
                break;
            }

            std::unique_lock<std::mutex> lock(externalIoMutex_);
            externalIoCv_.wait_for(lock, std::chrono::milliseconds(2), [this, observedOutputBytes]() {
                return externalOutputBuffer_.size() != observedOutputBytes || externalWriterFailed_ || externalReaderFailed_;
            });
        }

        bool ioWorkerFailed = false;
        {
            std::lock_guard<std::mutex> lock(externalIoMutex_);
            // One parse attempt regardless of the budget: a zero budget means
            // "do not wait for this frame's packet", not "do not parse". The
            // parse answers only with the call's own target identity now, so it
            // cannot answer with an older frame's packet, and it is what clears
            // handoverFirstLivePacket_ at the prepared handover boundary.
            // Skipping it there left the flag set for the rest of the run, which
            // kept every later call's budget at zero - the external path stalled
            // permanently in any run that primed the handover.
            if (popExternalPacketForIdentity(sourceTimestamp, previousSubmittedIdentity, output)) {
                return true;
            }
            if (externalWriterFailed_ || externalReaderFailed_) {
                ioWorkerFailed = true;
            }
        }
        if (ioWorkerFailed) {
            spdlog::warn("[FFmpegEncoder] FFmpeg IO worker failure detected; restarting pipeline");
            lastEncodeFailureKind_.store(EncodeFailureKind::IoFailure, std::memory_order_relaxed);
            if (recoverExternalFfmpegNvenc()) {
                lastEncodeFailureKind_.store(
                    EncodeFailureKind::IoFailure,
                    std::memory_order_relaxed);
            }
            return false;
        }

        if (WaitForSingleObject(externalProcess_, 0) == WAIT_OBJECT_0) {
            DWORD exitCode = 0;
            GetExitCodeProcess(externalProcess_, &exitCode);
            spdlog::warn("[FFmpegEncoder] ffmpeg process exited during encode wait (code={})", exitCode);
            lastEncodeFailureKind_.store(EncodeFailureKind::ProcessExited, std::memory_order_relaxed);
            if (!recoverExternalFfmpegNvenc()) {
                spdlog::error("[FFmpegEncoder] Failed to recover FFmpeg after encode-wait process exit");
            }
            lastEncodeFailureKind_.store(EncodeFailureKind::ProcessExited, std::memory_order_relaxed);
            return false;
        }

        lastEncodeFailureKind_.store(EncodeFailureKind::Timeout, std::memory_order_relaxed);
        return false;
    }

  private:
    void setActiveEncoderName(std::string name) {
        std::lock_guard<std::mutex> lock(activeEncoderNameMutex_);
        activeEncoderName_ = std::move(name);
    }

    struct EncoderCandidate {
        ComPtr<IMFActivate> activate;
        std::string name;
        bool hardware = false;
    };

    enum class InputPacking {
        NV12,
        I420,
        YV12,
        RGB32,
        Unsupported
    };

    enum class MfInputPreference {
        Auto,
        NV12,
        RGB32
    };

    enum class ExternalOutputFormat {
        AnnexB,
        Ivf
    };

    static std::string toLowerCopy(std::string value) {
        std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
        return value;
    }

    static std::string subtypeName(const GUID &subtype) {
        if (subtype == MFVideoFormat_NV12) return "NV12";
        if (subtype == MFVideoFormat_IYUV) return "IYUV";
        if (subtype == MFVideoFormat_YV12) return "YV12";
        if (subtype == MFVideoFormat_YUY2) return "YUY2";
        if (subtype == MFVideoFormat_UYVY) return "UYVY";
        if (subtype == MFVideoFormat_RGB32) return "RGB32";
        if (subtype == MFVideoFormat_ARGB32) return "ARGB32";
        if (subtype == MFVideoFormat_HEVC) return "HEVC";
        if (subtype == MFVideoFormat_AV1) return "AV1";
        char buffer[64];
        std::snprintf(buffer, sizeof(buffer), "{%08lx-%04x-%04x}",
                      static_cast<unsigned long>(subtype.Data1),
                      subtype.Data2,
                      subtype.Data3);
        return buffer;
    }

    // The output subtype the MF path asks its encoder for. H.264 was the only one
    // measured before; docs/mft-av1-hevc-probe-2026-11-01.md measured that this
    // driver registers hardware AV1 and HEVC MFTs accepting the packed geometry.
    // VP8/VP9 never reach this path (they require the FFmpeg child).
    static GUID mfOutputSubtypeForCodec(VideoCodec codec) {
        switch (codec) {
            case VideoCodec::H265: return MFVideoFormat_HEVC;
            case VideoCodec::AV1: return MFVideoFormat_AV1;
            default: return MFVideoFormat_H264;
        }
    }

    static int inputPriority(const GUID &subtype, bool preferRgb32) {
        if (preferRgb32) {
            if (subtype == MFVideoFormat_ARGB32 || subtype == MFVideoFormat_RGB32) return 0;
            if (subtype == MFVideoFormat_NV12) return 1;
            if (subtype == MFVideoFormat_IYUV) return 2;
            if (subtype == MFVideoFormat_YV12) return 3;
            return 100;
        }
        if (subtype == MFVideoFormat_NV12) return 0;
        if (subtype == MFVideoFormat_IYUV) return 1;
        if (subtype == MFVideoFormat_YV12) return 2;
        if (subtype == MFVideoFormat_ARGB32 || subtype == MFVideoFormat_RGB32) return 3;
        if (subtype == MFVideoFormat_YUY2 || subtype == MFVideoFormat_UYVY) return 4;
        return 100;
    }

    // The PARSER, separated from the environment read so it can be gated with a
    // string. Driving it through the process environment from a test is not
    // reliable on this build: the test binary links the static CRT (/MT) while Qt,
    // which provides qputenv, links the dynamic one, so a variable the test sets
    // does not reach this getenv. That was measured - the gate read Auto after
    // qputenv("GAME_CAPTURE_MF_INPUT","nv12") - and a gate that cannot set its own
    // input is exactly the vacuity this board has paid for repeatedly.
    static MfInputPreference mfInputPreferenceFromValue(const char *raw) {
        if (!raw || !*raw) {
            return MfInputPreference::Auto;
        }

        const std::string value = toLowerCopy(raw);
        if (value == "nv12") {
            return MfInputPreference::NV12;
        }
        if (value == "rgb" || value == "rgb32" || value == "argb" || value == "argb32") {
            return MfInputPreference::RGB32;
        }
        return MfInputPreference::Auto;
    }

    static MfInputPreference mfInputPreferenceOverride() {
        return mfInputPreferenceFromValue(std::getenv("GAME_CAPTURE_MF_INPUT"));
    }

    static const char *mfInputPreferenceName(MfInputPreference preference) {
        switch (preference) {
            case MfInputPreference::NV12:
                return "NV12";
            case MfInputPreference::RGB32:
                return "RGB32";
            case MfInputPreference::Auto:
            default:
                return "auto";
        }
    }

    static InputPacking inputPackingFromSubtype(const GUID &subtype) {
        if (subtype == MFVideoFormat_NV12) return InputPacking::NV12;
        if (subtype == MFVideoFormat_IYUV) return InputPacking::I420;
        if (subtype == MFVideoFormat_YV12) return InputPacking::YV12;
        if (subtype == MFVideoFormat_ARGB32 || subtype == MFVideoFormat_RGB32) return InputPacking::RGB32;
        return InputPacking::Unsupported;
    }

    bool shouldPreferRgbInput() const {
        // Delegates to the shared predicate so the rule has one definition and is
        // gated where the config is built, not here. `config_.prefersNv12Frames`
        // is the app's statement that the frames handed to this encoder are packed
        // NV12: asking for ARGB32 in that case negotiates a subtype
        // prepareInputBuffer refuses on every frame.
        //
        // What this deliberately does NOT do is fall back to the vendor rule when
        // the packing state is unknown. There is no "unknown" state - the field is
        // set by primaryVideoEncoderConfig, which every initialize() call site
        // uses for the primary encoder - so a missing signal would be a
        // construction bug, and guessing ARGB32 for it is the defect being fixed.
        return mfInputPrefersRgb32(usingHardware_, activeEncoderName(), config_.prefersNv12Frames);
    }

    DWORD sampleSizeForSubtype(const GUID &subtype) const {
        const DWORD width = static_cast<DWORD>(std::max(1, config_.width));
        const DWORD height = static_cast<DWORD>(std::max(1, config_.height));
        if (subtype == MFVideoFormat_NV12 || subtype == MFVideoFormat_IYUV || subtype == MFVideoFormat_YV12) {
            return width * height * 3 / 2;
        }
        if (subtype == MFVideoFormat_ARGB32 || subtype == MFVideoFormat_RGB32) {
            return width * height * 4;
        }
        return width * height * 3 / 2;
    }

    void setCommonFrameAttributes(IMFMediaType *type) {
        if (!type) {
            return;
        }
        MFSetAttributeSize(type, MF_MT_FRAME_SIZE, std::max(1, config_.width), std::max(1, config_.height));
        MFSetAttributeRatio(type, MF_MT_FRAME_RATE, std::max(1, config_.frameRate), 1);
        MFSetAttributeRatio(type, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    }

    void configureOutputType(IMFMediaType *type) {
        if (!type) {
            return;
        }
        type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        type->SetGUID(MF_MT_SUBTYPE, mfOutputSubtypeForCodec(config_.codec));
        setCommonFrameAttributes(type);
        type->SetUINT32(MF_MT_AVG_BITRATE, static_cast<UINT32>(std::max(1, config_.bitrate) * 1000));
        if (config_.codec == VideoCodec::H264) {
            // Match the Baseline RTP offer on hardware as well as software. Leaving
            // the hardware media type untouched allowed an MFT to emit Main.
            type->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Base);
        }
    }

    void configureInputType(IMFMediaType *type, const GUID &subtype) {
        if (!type) {
            return;
        }
        type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        type->SetGUID(MF_MT_SUBTYPE, subtype);
        setCommonFrameAttributes(type);
        type->SetUINT32(MF_MT_SAMPLE_SIZE, sampleSizeForSubtype(subtype));
        type->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE);
        type->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);

        LONG stride = 0;
        if (SUCCEEDED(MFGetStrideForBitmapInfoHeader(subtype.Data1, std::max(1, config_.width), &stride))) {
            type->SetUINT32(MF_MT_DEFAULT_STRIDE, static_cast<UINT32>(stride));
        }
    }

    bool chooseOutputType(ComPtr<IMFMediaType> &outType) {
        HRESULT hr = S_OK;
        const GUID expectedSubtype = mfOutputSubtypeForCodec(config_.codec);
        for (DWORD i = 0; i < 64; ++i) {
            ComPtr<IMFMediaType> available;
            hr = transform_->GetOutputAvailableType(0, i, &available);
            if (hr == MF_E_NO_MORE_TYPES) {
                break;
            }
            if (FAILED(hr) || !available) {
                continue;
            }

            GUID subtype = {};
            if (FAILED(available->GetGUID(MF_MT_SUBTYPE, &subtype)) || subtype != expectedSubtype) {
                continue;
            }

            ComPtr<IMFMediaType> candidate;
            if (FAILED(MFCreateMediaType(&candidate))) {
                continue;
            }
            available->CopyAllItems(candidate.Get());
            configureOutputType(candidate.Get());

            hr = transform_->SetOutputType(0, candidate.Get(), MFT_SET_TYPE_TEST_ONLY);
            if (SUCCEEDED(hr)) {
                outType = candidate;
                spdlog::info("[VideoEncoder] Using output type index {} subtype={}", i, subtypeName(subtype));
                return true;
            }
        }

        ComPtr<IMFMediaType> fallback;
        if (FAILED(MFCreateMediaType(&fallback))) {
            return false;
        }
        configureOutputType(fallback.Get());
        hr = transform_->SetOutputType(0, fallback.Get(), MFT_SET_TYPE_TEST_ONLY);
        if (FAILED(hr)) {
            spdlog::error("[VideoEncoder] No compatible {} output type (hr=0x{:08x})",
                          videoCodecName(config_.codec), static_cast<unsigned>(hr));
            return false;
        }
        outType = fallback;
        return true;
    }

    bool chooseInputType(ComPtr<IMFMediaType> &outType, GUID &outSubtype) {
        HRESULT hr = S_OK;
        int bestPriority = 999;
        const MfInputPreference inputPreference = mfInputPreferenceOverride();
        const bool preferRgb32 = inputPreference == MfInputPreference::RGB32 ||
                                 (inputPreference == MfInputPreference::Auto && shouldPreferRgbInput());
        if (inputPreference != MfInputPreference::Auto) {
            spdlog::info("[VideoEncoder] MF input preference override: {}",
                         mfInputPreferenceName(inputPreference));
        }

        for (DWORD i = 0; i < 64; ++i) {
            ComPtr<IMFMediaType> available;
            hr = transform_->GetInputAvailableType(0, i, &available);
            if (hr == MF_E_NO_MORE_TYPES) {
                break;
            }
            if (FAILED(hr)) {
                spdlog::warn("[VideoEncoder] GetInputAvailableType {} failed hr=0x{:08x}",
                             i, static_cast<unsigned>(hr));
                continue;
            }
            if (!available) {
                continue;
            }

            GUID subtype = {};
            if (FAILED(available->GetGUID(MF_MT_SUBTYPE, &subtype))) {
                continue;
            }

            ComPtr<IMFMediaType> candidate;
            if (FAILED(MFCreateMediaType(&candidate))) {
                continue;
            }
            available->CopyAllItems(candidate.Get());
            configureInputType(candidate.Get(), subtype);

            hr = transform_->SetInputType(0, candidate.Get(), MFT_SET_TYPE_TEST_ONLY);
            if (FAILED(hr)) {
                spdlog::warn("[VideoEncoder] Reject input type idx={} subtype={} hr=0x{:08x}",
                             i, subtypeName(subtype), static_cast<unsigned>(hr));
                continue;
            }

            const int priority = inputPriority(subtype, preferRgb32);
            spdlog::info("[VideoEncoder] Accept input type idx={} subtype={} priority={}",
                         i, subtypeName(subtype), priority);
            if (priority < bestPriority) {
                bestPriority = priority;
                outSubtype = subtype;
                outType = candidate;
            }
        }

        if (outType) {
            return true;
        }

        const std::array<GUID, 5> manualTypes = preferRgb32
            ? std::array<GUID, 5>{
                  MFVideoFormat_ARGB32,
                  MFVideoFormat_RGB32,
                  MFVideoFormat_NV12,
                  MFVideoFormat_IYUV,
                  MFVideoFormat_YV12}
            : std::array<GUID, 5>{
                  MFVideoFormat_NV12,
                  MFVideoFormat_IYUV,
                  MFVideoFormat_YV12,
                  MFVideoFormat_ARGB32,
                  MFVideoFormat_RGB32};

        for (const GUID &subtype : manualTypes) {
            ComPtr<IMFMediaType> candidate;
            if (FAILED(MFCreateMediaType(&candidate))) {
                continue;
            }
            configureInputType(candidate.Get(), subtype);
            hr = transform_->SetInputType(0, candidate.Get(), MFT_SET_TYPE_TEST_ONLY);
            if (SUCCEEDED(hr)) {
                outSubtype = subtype;
                outType = candidate;
                spdlog::info("[VideoEncoder] Manual input fallback accepted subtype={}", subtypeName(subtype));
                return true;
            }
            spdlog::warn("[VideoEncoder] Manual input fallback rejected subtype={} hr=0x{:08x}",
                         subtypeName(subtype), static_cast<unsigned>(hr));
        }

        return false;
    }

    bool setCodecApiUi4(const GUID &api, ULONG value, const char *label = nullptr) {
        if (!codecApi_) {
            return false;
        }
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_UI4;
        v.ulVal = value;
        const HRESULT hr = codecApi_->SetValue(&api, &v);
        VariantClear(&v);
        if (SUCCEEDED(hr)) {
            if (label) {
                spdlog::info("[VideoEncoder] {} {}", label, value / 1000);
            }
            return true;
        }
        return false;
    }

    void configureCodecApi() {
        if (codecApi_) {
            codecApi_->Release();
            codecApi_ = nullptr;
        }
        if (!transform_) {
            return;
        }

        ICodecAPI *codecApi = nullptr;
        HRESULT hr = transform_->QueryInterface(IID_PPV_ARGS(&codecApi));
        if (FAILED(hr) || !codecApi) {
            spdlog::warn("[VideoEncoder] Could not get ICodecAPI interface");
            return;
        }

        codecApi_ = codecApi;
        const ULONG gopSize = static_cast<ULONG>(config_.lowLatency
            ? std::max(1, std::min(config_.gopSize, config_.frameRate))
            : std::max(1, config_.gopSize));
        if (!setCodecApiUi4(CODECAPI_AVEncMPVGOPSize, gopSize)) {
            spdlog::warn("[VideoEncoder] Failed to set GOP size");
        }

        // The native path must request the same no-reordering contract as
        // FFmpeg. Older MFTs may expose only AVLowLatencyMode/Baseline.
        if (!setCodecApiUi4(CODECAPI_AVEncMPVDefaultBPictureCount,
                           static_cast<ULONG>(std::max(0, config_.bFrames)))) {
            spdlog::debug("[VideoEncoder] Explicit B-picture count unsupported");
        }

        VARIANT lowLatency;
        VariantInit(&lowLatency);
        lowLatency.vt = VT_BOOL;
        lowLatency.boolVal = config_.lowLatency ? VARIANT_TRUE : VARIANT_FALSE;
        hr = codecApi_->SetValue(&CODECAPI_AVLowLatencyMode, &lowLatency);
        VariantClear(&lowLatency);
        if (FAILED(hr)) {
            spdlog::debug("[VideoEncoder] AVLowLatencyMode unsupported hr=0x{:08x}", static_cast<unsigned>(hr));
        }

        // An average target alone leaves the Windows encoder in unconstrained
        // VBR. Select CBR explicitly so motion cannot spend an unbounded burst.
        if (!setCodecApiUi4(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR)) {
            spdlog::warn("[VideoEncoder] Encoder does not accept CBR rate control");
        }
        // A one-second reservoir accommodates keyframes; this is not a network
        // pacer and transport/audio overhead is additional to the video target.
        setCodecApiUi4(CODECAPI_AVEncCommonBufferSize,
                       static_cast<ULONG>(std::max(1, config_.bitrate) * 1000 / 8));
        if (!usingHardware_) {
            // Favor the game over exhaustive motion search. MF uses a numeric
            // complexity control, not x264 presets. Keep slice workers bounded
            // on high-core-count hosts, and leave capacity on smaller machines.
            const unsigned cores = std::max(1u, std::thread::hardware_concurrency());
            const ULONG workers = std::clamp(cores / 2, 1u, 4u);
            const bool speedSet = setCodecApiUi4(CODECAPI_AVEncCommonQualityVsSpeed, 0);
            const bool threadsSet = setCodecApiUi4(CODECAPI_AVEncNumWorkerThreads, workers);
            spdlog::info("[VideoEncoder] Software realtime complexity=0 accepted={} workers={} accepted={}",
                         speedSet, workers, threadsSet);
        }

        setCodecApiUi4(CODECAPI_AVEncCommonMeanBitRate, static_cast<ULONG>(std::max(1, config_.bitrate) * 1000));
        const int maxKbps = std::max(config_.maxBitrate, config_.bitrate);
        setCodecApiUi4(CODECAPI_AVEncCommonMaxBitRate, static_cast<ULONG>(std::max(1, maxKbps) * 1000));
    }

    bool configureTransform() {
        if (!transform_) {
            return false;
        }

        unlockAsyncMft();
        resolveD3D11Awareness();
        if (usingHardware_) {
            attachDxgiDeviceManager();
        }
        detectAsyncMode();
        configureCodecApi();

        ComPtr<IMFMediaType> outputType;
        if (!chooseOutputType(outputType)) {
            return false;
        }

        HRESULT hr = transform_->SetOutputType(0, outputType.Get(), 0);
        if (FAILED(hr)) {
            spdlog::error("[VideoEncoder] SetOutputType failed hr=0x{:08x}", static_cast<unsigned>(hr));
            return false;
        }
        spdlog::info("[VideoEncoder] Output type set successfully");

        ComPtr<IMFMediaType> inputType;
        GUID selectedSubtype = MFVideoFormat_NV12;
        if (!chooseInputType(inputType, selectedSubtype)) {
            spdlog::error("[VideoEncoder] No compatible input type found");
            return false;
        }

        hr = transform_->SetInputType(0, inputType.Get(), 0);
        if (FAILED(hr)) {
            spdlog::error("[VideoEncoder] SetInputType failed hr=0x{:08x}", static_cast<unsigned>(hr));
            return false;
        }

        inputSubtype_ = selectedSubtype;
        spdlog::info("[VideoEncoder] Input type set: {}", subtypeName(inputSubtype_));

        hr = transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        if (FAILED(hr)) {
            spdlog::warn("[VideoEncoder] BEGIN_STREAMING message failed hr=0x{:08x}", static_cast<unsigned>(hr));
        }
        hr = transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        if (FAILED(hr)) {
            spdlog::warn("[VideoEncoder] START_OF_STREAM message failed hr=0x{:08x}", static_cast<unsigned>(hr));
        }
        streamStarted_ = true;
        if (asyncMft_) {
            pumpAsyncEvents();
        }
        return true;
    }

    bool runWarmupProbe() {
        CapturedFrame probeFrame;
        probeFrame.width = std::max(1, config_.width);
        probeFrame.height = std::max(1, config_.height);
        probeFrame.timestamp = 0;
        // The format comes from versus::video::warmupProbeFrame, which is gated.
        // The probe is the only code that runs before the stream starts, so a
        // mismatch between the negotiated subtype and the frames this encoder will
        // actually be handed has to be caught here rather than silently once per
        // frame: that is exactly how a 0-bitrate run passed its health check.
        const ProbeFrameShape probeShape =
            warmupProbeFrame(probeFrame.width, probeFrame.height, config_, externalInputIsGray_);
        probeFrame.format = static_cast<CapturedFrame::Format>(probeShape.format);
        probeFrame.stride = probeShape.stride;
        probeFrame.data.assign(
            probeShape.bytes,
            probeFrame.format == CapturedFrame::Format::Gray ? 0xFF : 0x00);

        EncodedPacket probePacket;
        constexpr int kMaxProbeFrames = 18;
        const bool externalProbe = usingExternalFfmpeg_;
        // External startup is asynchronous. A full input queue can consume an
        // attempt immediately, so a frame count is not a startup deadline.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        for (int i = 0; externalProbe ? std::chrono::steady_clock::now() < deadline
                                    : i < kMaxProbeFrames; ++i) {
            const bool probeProduced =
                encode(probeFrame, probePacket, probeFrame.timestamp) &&
                !probePacket.data.empty();
            // Every probe frame carries timestamp 0, so a probe packet that
            // does not match this call's identity cannot be told from a later
            // one and is held rather than returned. Draining is what makes the
            // probe see it: with no drain the probe would wait out its whole
            // deadline while packets sat one call away.
            const std::vector<EncodedPacket> probeDrained = takePendingPackets();
            if (probeProduced || !probeDrained.empty()) {
                spdlog::info("[VideoEncoder] Warm-up probe produced encoded data on frame {}", i + 1);
                return true;
            }
            if (externalProbe) {
                if (!usingExternalFfmpeg_) {
                    break;  // A failed process was already retired by encode().
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        spdlog::warn("[VideoEncoder] Warm-up probe produced no encoded output");
        return false;
    }

    bool runWarmupProbeAndPrepareLivePipeline() {
        const bool previousWarmupState = externalWarmupInProgress_;
        externalWarmupInProgress_ = true;
        const bool probeSucceeded = runWarmupProbe();
        externalWarmupInProgress_ = previousWarmupState;
        if (!probeSucceeded) {
            return false;
        }
        if (!usingExternalFfmpeg_) {
            return true;
        }

        // A persistent FFmpeg process may still contain probe inputs or encoded
        // probe packets when the first packet arrives. Never expose those to the
        // live RTP path: replace the warmed process with a clean, identical one.
        spdlog::info("[FFmpegEncoder] Replacing warmed FFmpeg pipeline before live input");
        shutdownExternalFfmpegNvenc();
        if (!initializeExternalFfmpegNvenc()) {
            spdlog::warn("[FFmpegEncoder] Failed to start clean FFmpeg pipeline after warm-up");
            return false;
        }
        return true;
    }

    bool ensureComInitialized() {
        // COM apartments are per-thread on Windows: initialize once per thread with balanced
        // thread_local RAII teardown so worker threads never skip CoInitializeEx after an STA GUI
        // thread initialized first, and destroying an encoder cannot tear COM out from under siblings.
        struct ThreadComGuard {
            HRESULT hr = E_FAIL;
            bool initialized = false;
            ThreadComGuard() {
                hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                if (hr == RPC_E_CHANGED_MODE) {
                    hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                }
                initialized = SUCCEEDED(hr);
            }
            ~ThreadComGuard() {
                if (initialized) {
                    CoUninitialize();
                }
            }
        };
        thread_local ThreadComGuard guard;
        if (FAILED(guard.hr)) {
            spdlog::error("[VideoEncoder] CoInitializeEx failed hr=0x{:08x}", static_cast<unsigned>(guard.hr));
            return false;
        }
        comInitialized_ = true;
        return true;
    }

    void releaseCom() {
        // Nothing to release: the process owns the apartment for its whole life.
        comInitialized_ = false;
    }

    void shutdownMf() {
        dxgiDeviceManager_.Reset();
        d3dContext_.Reset();
        d3dDevice_.Reset();
        dxgiResetToken_ = 0;
        // Never MFShutdown: the process holds the runtime, so this object only drops its own state.
        mfStarted_ = false;
    }

    void unlockAsyncMft() {
        if (!transform_) {
            return;
        }
        ComPtr<IMFAttributes> attrs;
        HRESULT hr = transform_->GetAttributes(attrs.ReleaseAndGetAddressOf());
        if (FAILED(hr) || !attrs) {
            return;
        }

        UINT32 isAsync = 0;
        hr = attrs->GetUINT32(MF_TRANSFORM_ASYNC, &isAsync);
        if (FAILED(hr) || !isAsync) {
            return;
        }

        hr = attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
        const std::string encoderName = activeEncoderName();
        if (SUCCEEDED(hr)) {
            spdlog::info("[VideoEncoder] Enabled async unlock for '{}'", encoderName);
        } else {
            spdlog::warn("[VideoEncoder] Failed to unlock async transform '{}' hr=0x{:08x}",
                         encoderName,
                         static_cast<unsigned>(hr));
        }
    }

    bool ensureDxgiDeviceManager() {
        if (dxgiDeviceManager_) {
            return true;
        }

        // An adopted device is the one the zero-copy hand-off's textures live on:
        // a DXGI surface buffer is only usable by the device manager that holds
        // its device, so the encoder has to run on the packer's device rather than
        // on one of its own. Nothing else changes - same manager, same reset, same
        // attach - and the device is AddRef'd, never owned.
        if (adoptedDevice_) {
            HRESULT adoptedHr =
                MFCreateDXGIDeviceManager(&dxgiResetToken_, dxgiDeviceManager_.ReleaseAndGetAddressOf());
            if (FAILED(adoptedHr)) {
                spdlog::warn("[VideoEncoder] MFCreateDXGIDeviceManager failed hr=0x{:08x}",
                             static_cast<unsigned>(adoptedHr));
                dxgiResetToken_ = 0;
                return false;
            }
            adoptedHr = dxgiDeviceManager_->ResetDevice(adoptedDevice_.Get(), dxgiResetToken_);
            if (FAILED(adoptedHr)) {
                spdlog::warn("[VideoEncoder] ResetDevice(adopted) failed hr=0x{:08x}",
                             static_cast<unsigned>(adoptedHr));
                dxgiDeviceManager_.Reset();
                dxgiResetToken_ = 0;
                return false;
            }
            spdlog::info("[VideoEncoder] DXGI device manager ready on the packer's device");
            return true;
        }

        D3D_FEATURE_LEVEL featureLevels[] = {
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1,
            D3D_FEATURE_LEVEL_10_0
        };
        D3D_FEATURE_LEVEL createdFeature = D3D_FEATURE_LEVEL_11_0;
        const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;

        HRESULT hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            flags,
            featureLevels,
            ARRAYSIZE(featureLevels),
            D3D11_SDK_VERSION,
            d3dDevice_.ReleaseAndGetAddressOf(),
            &createdFeature,
            d3dContext_.ReleaseAndGetAddressOf());
        if (FAILED(hr)) {
            spdlog::warn("[VideoEncoder] D3D11CreateDevice(HARDWARE) failed hr=0x{:08x}", static_cast<unsigned>(hr));
            hr = D3D11CreateDevice(
                nullptr,
                D3D_DRIVER_TYPE_WARP,
                nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                featureLevels,
                ARRAYSIZE(featureLevels),
                D3D11_SDK_VERSION,
                d3dDevice_.ReleaseAndGetAddressOf(),
                &createdFeature,
                d3dContext_.ReleaseAndGetAddressOf());
        }
        if (FAILED(hr)) {
            spdlog::warn("[VideoEncoder] Failed to create D3D11 device for MFT hr=0x{:08x}", static_cast<unsigned>(hr));
            return false;
        }

        ComPtr<ID3D11Multithread> multithread;
        if (SUCCEEDED(d3dDevice_.As(&multithread)) && multithread != nullptr) {
            multithread->SetMultithreadProtected(TRUE);
        }

        hr = MFCreateDXGIDeviceManager(&dxgiResetToken_, dxgiDeviceManager_.ReleaseAndGetAddressOf());
        if (FAILED(hr)) {
            spdlog::warn("[VideoEncoder] MFCreateDXGIDeviceManager failed hr=0x{:08x}", static_cast<unsigned>(hr));
            dxgiDeviceManager_.Reset();
            d3dContext_.Reset();
            d3dDevice_.Reset();
            dxgiResetToken_ = 0;
            return false;
        }

        hr = dxgiDeviceManager_->ResetDevice(d3dDevice_.Get(), dxgiResetToken_);
        if (FAILED(hr)) {
            spdlog::warn("[VideoEncoder] IMFDXGIDeviceManager::ResetDevice failed hr=0x{:08x}", static_cast<unsigned>(hr));
            dxgiDeviceManager_.Reset();
            d3dContext_.Reset();
            d3dDevice_.Reset();
            dxgiResetToken_ = 0;
            return false;
        }

        spdlog::info("[VideoEncoder] DXGI device manager ready (D3D feature level=0x{:x})",
                     static_cast<unsigned>(createdFeature));
        return true;
    }

    // D3D11 awareness is the property the surface hand-off actually needs; the
    // enumeration's `hardware` flag is not it (OS extension MFTs can be listed as
    // hardware without it). Read once per transform.
    void resolveD3D11Awareness() {
        d3d11Aware_ = false;
        if (!transform_) {
            return;
        }
        ComPtr<IMFAttributes> attrs;
        if (FAILED(transform_->GetAttributes(attrs.ReleaseAndGetAddressOf())) || !attrs) {
            return;
        }
        UINT32 aware = 0;
        d3d11Aware_ = !g_testOnlyForceD3d11Unaware.load(std::memory_order_relaxed) &&
                      SUCCEEDED(attrs->GetUINT32(MF_SA_D3D11_AWARE, &aware)) && aware != 0;
    }

    void attachDxgiDeviceManager() {
        if (!transform_ || !usingHardware_) {
            return;
        }
        if (!ensureDxgiDeviceManager()) {
            // The packed path is keyed on a manager the transform accepted; without
            // one the surface must not be handed over at all.
            packedTextureRefused_ = true;
            return;
        }
        const HRESULT hr = transform_->ProcessMessage(
            MFT_MESSAGE_SET_D3D_MANAGER,
            reinterpret_cast<ULONG_PTR>(dxgiDeviceManager_.Get()));
        const std::string encoderName = activeEncoderName();
        if (SUCCEEDED(hr)) {
            spdlog::info("[VideoEncoder] Attached DXGI manager to '{}'", encoderName);
        } else {
            packedTextureRefused_ = true;
            spdlog::warn("[VideoEncoder] Failed to attach DXGI manager to '{}' hr=0x{:08x}; "
                         "packed zero-copy is disabled for this stream",
                         encoderName,
                         static_cast<unsigned>(hr));
        }
    }

    void detectAsyncMode() {
        asyncMft_ = false;
        pendingNeedInputEvents_ = 0;
        pendingHaveOutputEvents_ = 0;
        eventGenerator_.Reset();

        if (!transform_) {
            return;
        }
        ComPtr<IMFAttributes> attrs;
        HRESULT hr = transform_->GetAttributes(attrs.ReleaseAndGetAddressOf());
        if (FAILED(hr) || !attrs) {
            return;
        }

        UINT32 isAsync = 0;
        hr = attrs->GetUINT32(MF_TRANSFORM_ASYNC, &isAsync);
        if (FAILED(hr) || !isAsync) {
            return;
        }

        // Some hardware MFTs can stall or underfeed in async mode under real-time churn.
        // Keep Intel/QSV in synchronous mode, but allow NVIDIA MFTs to remain async to
        // avoid E_UNEXPECTED ProcessOutput timing violations.
        const std::string encoderName = activeEncoderName();
        const std::string encoderLower = toLowerCopy(encoderName);
        if (encoderLower.find("quick sync") != std::string::npos ||
            encoderLower.find("intel") != std::string::npos ||
            encoderLower.find("qsv") != std::string::npos) {
            spdlog::info("[VideoEncoder] Forcing synchronous MFT mode for '{}'", encoderName);
            return;
        }

        hr = transform_->QueryInterface(IID_PPV_ARGS(eventGenerator_.ReleaseAndGetAddressOf()));
        if (FAILED(hr) || !eventGenerator_) {
            spdlog::warn("[VideoEncoder] Async MFT detected but IMFMediaEventGenerator unavailable hr=0x{:08x}",
                         static_cast<unsigned>(hr));
            return;
        }

        asyncMft_ = true;
        spdlog::info("[VideoEncoder] Async MFT mode enabled for '{}'", encoderName);
    }

    // Drains the async MFT event queue. waitBudgetMs == 0 keeps the original
    // drain-only pump; a nonzero budget waits, boundedly, until this call has
    // accounted a METransformHaveOutput or the budget runs out. GetEvent's second
    // parameter is a flag word, not a timeout, so the bound lives in
    // detail::waitForBoundedEvent, which polls with MF_EVENT_FLAG_NO_WAIT.
    void pumpAsyncEvents(DWORD waitBudgetMs = 0) {
        if (!asyncMft_ || !eventGenerator_) {
            return;
        }

        const auto drainQueuedEvents = [this]() {
            bool accountedOutput = false;
            for (;;) {
                ComPtr<IMFMediaEvent> event;
                const HRESULT hr = eventGenerator_->GetEvent(MF_EVENT_FLAG_NO_WAIT, event.ReleaseAndGetAddressOf());
                if (hr == MF_E_NO_EVENTS_AVAILABLE) {
                    return accountedOutput;
                }
                if (FAILED(hr) || !event) {
                    return accountedOutput;
                }

                MediaEventType type = MEUnknown;
                event->GetType(&type);
                HRESULT status = S_OK;
                event->GetStatus(&status);
                if (FAILED(status)) {
                    spdlog::warn("[VideoEncoder] Async event status failure type={} hr=0x{:08x}",
                                 static_cast<unsigned>(type), static_cast<unsigned>(status));
                }

                if (type == METransformNeedInput) {
                    pendingNeedInputEvents_++;
                } else if (type == METransformHaveOutput) {
                    pendingHaveOutputEvents_++;
                    accountedOutput = true;
                } else if (type == MEError) {
                    spdlog::warn("[VideoEncoder] Async MFT error event hr=0x{:08x}", static_cast<unsigned>(status));
                }
            }
        };

        detail::waitForBoundedEvent(drainQueuedEvents, waitBudgetMs);
    }

    static void waitForAsyncMftShutdownCompletion(IMFShutdown *shutdown) {
        if (!shutdown) {
            return;
        }
        MFSHUTDOWN_STATUS status = MFSHUTDOWN_INITIATED;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
        while (shutdown->GetShutdownStatus(&status) == S_OK &&
               status != MFSHUTDOWN_COMPLETED &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (status != MFSHUTDOWN_COMPLETED) {
            spdlog::warn("[VideoEncoder] Async MFT shutdown did not report completion before release");
        }
    }

    // The NVIDIA async encoder can still have callbacks queued when the
    // first warm-up packet arrives. Finish its outstanding work before
    // releasing it. Discard these packets, never pair them with live input.
    bool drainNvidiaOutput() {
        MFT_OUTPUT_STREAM_INFO info{};
        if (FAILED(transform_->GetOutputStreamInfo(0, &info)) ||
            FAILED(transform_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0))) return false;
        const bool providesSamples = (info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
        while (std::chrono::steady_clock::now() < deadline) {
            if (pendingHaveOutputEvents_ > 0) {
                --pendingHaveOutputEvents_;
                MFT_OUTPUT_DATA_BUFFER data{};
                ComPtr<IMFSample> supplied;
                if (!providesSamples) {
                    ComPtr<IMFMediaBuffer> buffer;
                    if (FAILED(MFCreateSample(&supplied)) ||
                        FAILED(MFCreateMemoryBuffer(info.cbSize ? info.cbSize : 4 * 1024 * 1024, &buffer)) ||
                        FAILED(supplied->AddBuffer(buffer.Get()))) {
                        return false;
                    }
                    data.pSample = supplied.Get();
                }
                DWORD status = 0;
                const auto hr = transform_->ProcessOutput(0, 1, &data, &status);
                if (data.pSample && data.pSample != supplied.Get()) data.pSample->Release();
                if (data.pEvents) data.pEvents->Release();
                if (FAILED(hr) && hr != MF_E_TRANSFORM_NEED_MORE_INPUT) return false;
                continue;
            }
            ComPtr<IMFMediaEvent> event;
            const auto hr = eventGenerator_->GetEvent(MF_EVENT_FLAG_NO_WAIT, event.GetAddressOf());
            if (hr == MF_E_NO_EVENTS_AVAILABLE) {
                inputWaiter_.waitUntil(std::chrono::steady_clock::now() + std::chrono::milliseconds(1));
                continue;
            }
            MediaEventType type = MEUnknown;
            HRESULT eventStatus = S_OK;
            if (FAILED(hr) || !event || FAILED(event->GetType(&type)) ||
                FAILED(event->GetStatus(&eventStatus)) || FAILED(eventStatus) || type == MEError) {
                return false;
            }
            if (type == METransformDrainComplete) return true;
            if (type == METransformHaveOutput) ++pendingHaveOutputEvents_;
        }
        return false;
    }

    void resetCurrentTransform() {
        // Reset per-candidate zero-copy state so a candidate that refuses D3D11
        // or the DXGI device manager cannot poison subsequent MFT candidates.
        packedHandoffAwaitingConfirmation_ = false;
        packedTextureRefused_ = false;
        d3d11Aware_ = false;
        asyncInputFailures_ = 0;
        if (codecApi_) {
            codecApi_->Release();
            codecApi_ = nullptr;
        }
        const bool wasAsyncMft = asyncMft_;
        asyncMft_ = false;
        if (transform_) {
            if (streamStarted_) {
                transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
                if (wasAsyncMft && eventGenerator_ &&
                    matchesPreferredHardware(activeEncoderName(), HardwareEncoder::NVENC)) {
                    if (drainNvidiaOutput()) spdlog::debug("[VideoEncoder] NVIDIA MFT drained");
                    else spdlog::warn("[VideoEncoder] NVIDIA MFT drain incomplete, flushing remaining samples");
                }
                transform_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
                transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
            }
            if (wasAsyncMft) {
                // Async MFTs own an event queue and must be explicitly shut
                // down before the next activation. When activeActivation_ is
                // held, defer IMFShutdown::Shutdown() to shutdownCurrentActivation()
                // so IMFActivate::ShutdownObject() runs once without double-
                // shutting down AMD MFTs (which return E_FAIL on ShutdownObject
                // after an explicit Shutdown()).
                ComPtr<IMFShutdown> shutdown;
                const HRESULT queryHr = transform_.As(&shutdown);
                if (SUCCEEDED(queryHr) && shutdown) {
                    if (activeActivation_) {
                        pendingAsyncShutdown_ = shutdown;
                    } else {
                        const HRESULT shutdownHr = shutdown->Shutdown();
                        if (SUCCEEDED(shutdownHr)) {
                            waitForAsyncMftShutdownCompletion(shutdown.Get());
                        } else {
                            spdlog::warn("[VideoEncoder] IMFShutdown::Shutdown failed hr=0x{:08x}",
                                         static_cast<unsigned>(shutdownHr));
                        }
                    }
                } else {
                    spdlog::warn("[VideoEncoder] Async MFT did not expose required IMFShutdown hr=0x{:08x}",
                                 static_cast<unsigned>(queryHr));
                }
            }
            eventGenerator_.Reset();
            transform_.Reset();
        } else {
            eventGenerator_.Reset();
        }
        pendingNeedInputEvents_ = 0;
        pendingHaveOutputEvents_ = 0;
        mfPendingSourceTimestamps_.clear();
        streamStarted_ = false;
    }

    bool shutdownCurrentActivation() {
        ComPtr<IMFShutdown> asyncShutdown = std::move(pendingAsyncShutdown_);
        ComPtr<IMFActivate> activation = std::move(activeActivation_);
        if (!activation) {
            if (asyncShutdown) {
                MFSHUTDOWN_STATUS status = MFSHUTDOWN_INITIATED;
                if (asyncShutdown->GetShutdownStatus(&status) == MF_E_INVALIDREQUEST) {
                    if (SUCCEEDED(asyncShutdown->Shutdown())) {
                        waitForAsyncMftShutdownCompletion(asyncShutdown.Get());
                    }
                } else if (status != MFSHUTDOWN_COMPLETED) {
                    waitForAsyncMftShutdownCompletion(asyncShutdown.Get());
                }
            }
            return true;
        }
        return detail::shutdownMftActivation({
            [&]() {
                const HRESULT hr = activation->ShutdownObject();
                if (FAILED(hr)) {
                    spdlog::warn("[VideoEncoder] IMFActivate::ShutdownObject failed hr=0x{:08x}",
                                 static_cast<unsigned>(hr));
                    return false;
                }
                return true;
            },
            asyncShutdown != nullptr,
            [&]() {
                MFSHUTDOWN_STATUS status = MFSHUTDOWN_INITIATED;
                const HRESULT hr = asyncShutdown->GetShutdownStatus(&status);
                if (hr == MF_E_INVALIDREQUEST) {
                    return detail::AsyncShutdownQuery::NotInitiated;
                }
                if (FAILED(hr)) {
                    return detail::AsyncShutdownQuery::Unavailable;
                }
                return status == MFSHUTDOWN_COMPLETED
                    ? detail::AsyncShutdownQuery::Completed
                    : detail::AsyncShutdownQuery::Initiated;
            },
            [&]() {
                const HRESULT hr = asyncShutdown->Shutdown();
                if (FAILED(hr)) {
                    spdlog::warn("[VideoEncoder] IMFShutdown::Shutdown failed hr=0x{:08x}",
                                 static_cast<unsigned>(hr));
                    return false;
                }
                return true;
            },
            [&]() { waitForAsyncMftShutdownCompletion(asyncShutdown.Get()); },
        });
    }

    bool prepareInputBuffer(const CapturedFrame &input, std::vector<uint8_t> &out) {
        const int dstW = std::max(1, config_.width);
        const int dstH = std::max(1, config_.height);
        const InputPacking packing = inputPackingFromSubtype(inputSubtype_);

        if (input.format == CapturedFrame::Format::BGRA) {
            if (input.data.empty() ||
                input.width <= 0 ||
                input.height <= 0 ||
                input.stride < (input.width * 4)) {
                return false;
            }
            if (packing == InputPacking::NV12) {
                out.resize(static_cast<size_t>(dstW) * dstH * 3 / 2);
                convertBGRAtoNV12(input.data.data(), input.width, input.height, input.stride,
                                  out.data(), dstW, dstH);
                return true;
            }
            if (packing == InputPacking::I420 || packing == InputPacking::YV12) {
                out.resize(static_cast<size_t>(dstW) * dstH * 3 / 2);
                uint8_t *yPlane = out.data();
                uint8_t *uPlane = yPlane + (dstW * dstH);
                uint8_t *vPlane = uPlane + (dstW * dstH) / 4;
                if (packing == InputPacking::YV12) {
                    std::swap(uPlane, vPlane);
                }
                convertBGRAtoI420(input.data.data(), input.width, input.height, input.stride,
                                  yPlane, uPlane, vPlane, dstW, dstH);
                return true;
            }
            if (packing == InputPacking::RGB32) {
                out.resize(static_cast<size_t>(dstW) * dstH * 4);
                convertBGRAtoRGB32(input.data.data(), input.width, input.height, input.stride,
                                   out.data(), dstW, dstH);
                return true;
            }
        } else if (isNv12PassthroughInput(input, packing == InputPacking::NV12)) {
            // The fused packer's output arrives here already NV12, so the
            // conversion is skipped outright: `out` is not resized and not
            // touched, `encode()` memcpys it into the MF sample, and the input
            // subtype is NV12, so no plane is rewritten on the way through.
            //
            // The geometry guard is what makes this safe. This branch used to be
            // `input.format == NV12 && packing == NV12`, which passed the frame
            // through whatever its size: for the BGRA branch above,
            // convertBGRAtoNV12 begins with blitBgraAspectFit and reconciled a
            // mismatched source and destination by rescaling, but a passthrough
            // cannot. A capture geometry that disagrees with the encoder's
            // configured geometry would therefore put a wrongly sized buffer
            // into an MF sample that declares the CONFIGURED geometry - which a
            // decoder reads as a truncated or over-long frame, not as an error.
            // So it is refused, loudly, once per frame.
            if (!nv12PassthroughGeometryMatches(input, dstW, dstH)) {
                spdlog::error(
                    "[VideoEncoder] Refusing an NV12 passthrough: the frame is {}x{} and the encoder "
                    "is configured {}x{}. The fused pack and convert pass derives its output geometry "
                    "from the frame and cannot resample, so passing this through would hand the "
                    "encoder {} bytes for a frame it describes as {} bytes",
                    input.width,
                    input.height,
                    dstW,
                    dstH,
                    input.data.size(),
                    versus::video::nv12FrameBytes(dstW, dstH));
                return false;
            }
            // The measured left-hand side of the size invariant, for THIS branch.
            // The external FFmpeg path records its own at its enqueue site; until
            // this call existed the live Media Foundation path recorded nothing,
            // so `ingestFrames=` and `ingestSizeMismatches=` read 0 on every run
            // of the shipped backend and 0 meant "not measured" rather than "no
            // disagreement".
            if (ingestDiag_) {
                ingestDiag_->recordIngestBytes(input.data.size(), input.width, input.height);
            }
            out = input.data;
            return true;
        } else if (input.format == CapturedFrame::Format::I420 &&
                   (packing == InputPacking::I420 || packing == InputPacking::YV12)) {
            out = input.data;
            if (packing == InputPacking::YV12 && out.size() >= static_cast<size_t>(dstW) * dstH * 3 / 2) {
                const size_t planeSize = static_cast<size_t>(dstW) * dstH / 4;
                uint8_t *uPlane = out.data() + (static_cast<size_t>(dstW) * dstH);
                uint8_t *vPlane = uPlane + planeSize;
                for (size_t i = 0; i < planeSize; ++i) {
                    std::swap(uPlane[i], vPlane[i]);
                }
            }
            return true;
        }

        spdlog::error("[VideoEncoder] Unsupported input conversion path frameFormat={} subtype={}",
                      static_cast<int>(input.format), subtypeName(inputSubtype_));
        return false;
    }

    static bool matchesPreferredHardware(const std::string &encoderName, HardwareEncoder preferred) {
        const std::string lower = toLowerCopy(encoderName);
        switch (preferred) {
            case HardwareEncoder::NVENC:
                return lower.find("nvidia") != std::string::npos ||
                       lower.find("nvenc") != std::string::npos ||
                       lower.find("geforce") != std::string::npos;
            case HardwareEncoder::QuickSync:
                return lower.find("intel") != std::string::npos ||
                       lower.find("quick sync") != std::string::npos ||
                       lower.find("qsv") != std::string::npos;
            case HardwareEncoder::AMF:
                return lower.find("amd") != std::string::npos ||
                       lower.find("radeon") != std::string::npos ||
                       lower.find("amf") != std::string::npos;
            case HardwareEncoder::None:
            default:
                return false;
        }
    }

    static bool encoderNameLooksDx12Hardware(const std::string &encoderName) {
        const std::string lower = toLowerCopy(encoderName);
        return lower.find("avc dx") != std::string::npos;
    }

    static bool encoderNameLooksGenericHardware(const std::string &encoderName) {
        const std::string lower = toLowerCopy(encoderName);
        return lower == "h264 encoder mft" ||
               lower.find("hardware h264 encoder") != std::string::npos;
    }

    static bool encoderNameLooksWrongVendor(const std::string &encoderName, HardwareEncoder preferred) {
        const std::string lower = toLowerCopy(encoderName);
        const bool nvidia = lower.find("nvidia") != std::string::npos ||
                            lower.find("nvenc") != std::string::npos ||
                            lower.find("geforce") != std::string::npos;
        const bool intel = lower.find("intel") != std::string::npos ||
                           lower.find("quick sync") != std::string::npos ||
                           lower.find("qsv") != std::string::npos;
        const bool amd = lower.find("amd") != std::string::npos ||
                         lower.find("radeon") != std::string::npos ||
                         lower.find("amf") != std::string::npos;

        switch (preferred) {
            case HardwareEncoder::NVENC:
                return intel || amd;
            case HardwareEncoder::QuickSync:
                return nvidia || amd;
            case HardwareEncoder::AMF:
                return nvidia || intel;
            case HardwareEncoder::None:
            default:
                return false;
        }
    }

    static int hardwarePreferenceScore(const EncoderCandidate &candidate, HardwareEncoder preferred) {
        if (preferred == HardwareEncoder::None) {
            return 0;
        }
        if (matchesPreferredHardware(candidate.name, preferred)) {
            return 0;
        }
        if (encoderNameLooksDx12Hardware(candidate.name)) {
            return 1;
        }
        if (encoderNameLooksGenericHardware(candidate.name)) {
            return 2;
        }
        if (encoderNameLooksWrongVendor(candidate.name, preferred)) {
            return 4;
        }
        return 3;
    }

    static std::vector<EncoderCandidate> enumerateEncoders(DWORD flags, bool hardware,
                                                           const MFT_REGISTER_TYPE_INFO *inputType,
                                                           const MFT_REGISTER_TYPE_INFO *outputType) {
        IMFActivate **activates = nullptr;
        UINT32 count = 0;
        HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags,
                               const_cast<MFT_REGISTER_TYPE_INFO *>(inputType),
                               const_cast<MFT_REGISTER_TYPE_INFO *>(outputType),
                               &activates, &count);
        if (FAILED(hr) || count == 0) {
            return {};
        }

        std::vector<EncoderCandidate> encoders;
        encoders.reserve(count);
        for (UINT32 i = 0; i < count; ++i) {
            EncoderCandidate candidate;
            candidate.hardware = hardware;
            candidate.activate = activates[i];

            UINT32 nameLen = 0;
            if (SUCCEEDED(activates[i]->GetStringLength(MFT_FRIENDLY_NAME_Attribute, &nameLen)) && nameLen > 0) {
                std::wstring wideName(nameLen + 1, L'\0');
                if (SUCCEEDED(activates[i]->GetString(MFT_FRIENDLY_NAME_Attribute, wideName.data(), nameLen + 1, nullptr))) {
                    if (!wideName.empty() && wideName.back() == L'\0') {
                        wideName.pop_back();
                    }
                    candidate.name.assign(wideName.begin(), wideName.end());
                }
            }
            if (candidate.name.empty()) {
                candidate.name = hardware ? "Hardware H264 Encoder" : "Software H264 Encoder";
            }
            encoders.push_back(std::move(candidate));
        }

        for (UINT32 i = 0; i < count; ++i) {
            activates[i]->Release();
        }
        CoTaskMemFree(activates);
        return encoders;
    }

    std::vector<EncoderCandidate> orderedEncoderCandidates() {
        MFT_REGISTER_TYPE_INFO outputType = {MFMediaType_Video, mfOutputSubtypeForCodec(config_.codec)};

        // MFT_ENUM_FLAG_* categories are OR'd by MFTEnumEx. Including SYNCMFT or
        // ASYNCMFT here pulls software MFTs (such as Microsoft's synchronous
        // "H264 Encoder MFT" or "HEVCVideoExtensionEncoder") into hardwareEncoders,
        // mislabeling them as hardware and letting them preempt vendor hardware MFTs
        // like AMDh264Encoder. Hardware MFTs are enumerated by MFT_ENUM_FLAG_HARDWARE.
        const DWORD hardwareFlags = MFT_ENUM_FLAG_HARDWARE;
        const DWORD softwareFlags = MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER;

        std::vector<EncoderCandidate> hardwareEncoders = enumerateEncoders(hardwareFlags, true, nullptr, &outputType);
        std::vector<EncoderCandidate> softwareEncoders = enumerateEncoders(softwareFlags, false, nullptr, &outputType);

        spdlog::info("[VideoEncoder] Encoder candidates: hardware={}, software={}",
                     hardwareEncoders.size(), softwareEncoders.size());
        for (const auto &candidate : hardwareEncoders) {
            spdlog::info("[VideoEncoder] Hardware candidate: {}", candidate.name);
        }
        for (const auto &candidate : softwareEncoders) {
            spdlog::info("[VideoEncoder] Software candidate: {}", candidate.name);
        }

        const HardwareEncoder preferred = config_.preferredHardware;
        std::vector<EncoderCandidate> ordered;
        ordered.reserve(hardwareEncoders.size() + softwareEncoders.size());

        auto appendMatching = [&](const std::vector<EncoderCandidate> &src, auto predicate) {
            for (const auto &candidate : src) {
                if (predicate(candidate)) {
                    ordered.push_back(candidate);
                }
            }
        };

        if (!config_.explicitEncoderSelection &&
            preferred != HardwareEncoder::None) {
            // Auto is vendor-neutral: prefer vendor-named hardware MFTs over
            // generic DX12 or unbranded ones, then software (for H.264;
            // non-H.264 Auto runs a separate HardwareEncoder::None pass after
            // hardware FFmpeg child fallbacks so software MFTs like
            // HEVCVideoExtensionEncoder never preempt hardware *_amf/*_nvenc).
            std::stable_sort(hardwareEncoders.begin(), hardwareEncoders.end(),
                             [](const EncoderCandidate &left, const EncoderCandidate &right) {
                                 return detail::autoHardwareMftPriority(left.name) <
                                        detail::autoHardwareMftPriority(right.name);
                             });
            appendMatching(hardwareEncoders, [](const EncoderCandidate &) { return true; });
            if (config_.codec == VideoCodec::H264) {
                appendMatching(softwareEncoders, [](const EncoderCandidate &) { return true; });
            }
        } else if (preferred == HardwareEncoder::None) {
            // Explicit Software, and Auto's internal software fallback, must
            // never silently resolve back to hardware.
            appendMatching(softwareEncoders, [](const EncoderCandidate &) { return true; });
        } else {
            // Explicit vendor selections accept only a confirmed match.
            std::stable_sort(hardwareEncoders.begin(), hardwareEncoders.end(),
                             [&](const EncoderCandidate &left, const EncoderCandidate &right) {
                                 return hardwarePreferenceScore(left, preferred) <
                                        hardwarePreferenceScore(right, preferred);
                             });
            appendMatching(hardwareEncoders, [&](const EncoderCandidate &candidate) {
                return matchesPreferredHardware(candidate.name, preferred);
            });
        }

        return ordered;
    }

    const uint8_t *packedBgraForConversion(const uint8_t *bgra, int srcW, int srcH, int srcStride,
                                           int dstW, int dstH) {
        if (srcW == dstW && srcH == dstH && srcStride == dstW * 4) {
            return bgra;
        }
        conversionScratchBgra_.resize(static_cast<size_t>(dstW) * dstH * 4);
        blitBgraAspectFit(bgra, srcW, srcH, srcStride,
                          conversionScratchBgra_.data(), dstW, dstH, dstW * 4, config_);
        return conversionScratchBgra_.data();
    }

    // Limited-range BT.601. With 8-bit inputs, luma is in [16, 235] and
    // chroma in [16, 240]. Round the 2x2 RGB average before computing U and V.
    static uint8_t luma601(const uint8_t *p) {
        return static_cast<uint8_t>(((66 * p[2] + 129 * p[1] + 25 * p[0] + 128) >> 8) + 16);
    }

    template <bool interleaved>
    static void convertPackedBgra420(const uint8_t *pixels, int w, int h,
                                     uint8_t *yPlane, uint8_t *uPlane, uint8_t *vPlane) {
        const size_t stride = static_cast<size_t>(w) * 4;
        const size_t chromaStride = interleaved ? w : w / 2;
        int y = 0;
        for (; y + 1 < h; y += 2) {
            const auto *top = pixels + y * stride;
            const auto *bottom = top + stride;
            auto *yTop = yPlane + static_cast<size_t>(y) * w;
            auto *yBottom = yTop + w;
            auto *u = uPlane + (y / 2) * chromaStride;
            auto *v = vPlane + (y / 2) * chromaStride;
            int x = 0;
            for (; x + 1 < w; x += 2, top += 8, bottom += 8) {
                const int b = (top[0] + top[4] + bottom[0] + bottom[4] + 2) / 4;
                const int g = (top[1] + top[5] + bottom[1] + bottom[5] + 2) / 4;
                const int r = (top[2] + top[6] + bottom[2] + bottom[6] + 2) / 4;

                yTop[x] = luma601(top);
                yTop[x + 1] = luma601(top + 4);
                yBottom[x] = luma601(bottom);
                yBottom[x + 1] = luma601(bottom + 4);
                const int i = interleaved ? x : x / 2;
                u[i] = static_cast<uint8_t>(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
                v[i] = static_cast<uint8_t>(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
            }
            if (x < w) {
                yTop[x] = luma601(top);
                yBottom[x] = luma601(bottom);
            }
        }
        if (y < h) {
            const auto *row = pixels + y * stride;
            auto *dst = yPlane + static_cast<size_t>(y) * w;
            for (int x = 0; x < w; ++x) dst[x] = luma601(row + x * 4);
        }
    }

    void convertBGRAtoNV12(const uint8_t *bgra, int srcW, int srcH, int srcStride,
                           uint8_t *nv12, int dstW, int dstH) {
        const auto *pixels = packedBgraForConversion(bgra, srcW, srcH, srcStride, dstW, dstH);
        auto *uv = nv12 + dstW * dstH;
        if ((dstW & 1) || (dstH & 1)) {
            std::fill_n(uv, dstW * dstH / 2, static_cast<uint8_t>(128));
        }
        convertPackedBgra420<true>(pixels, dstW, dstH, nv12, uv, dstW > 1 ? uv + 1 : uv);
    }

  public:
    // Test-only entrance to the conversion above, for the parity oracle in
    // test_nv12_kernel.cpp. It calls the real convertBGRAtoNV12 rather than
    // repeating its arithmetic: an oracle that duplicated the coefficients could
    // be wrong in the same way as the kernel it is judging, which would make the
    // parity gate prove nothing. Impl is a private nested class and every other
    // conversion here is a member, so this adds one entry point rather than a
    // new surface on VideoEncoder.
    void testOnlyConvertBGRAtoNV12(const uint8_t* bgra, int srcW, int srcH, int srcStride,
                                   uint8_t* nv12, int dstW, int dstH) {
        convertBGRAtoNV12(bgra, srcW, srcH, srcStride, nv12, dstW, dstH);
    }

    // Test-only entrance to prepareExternalInputFrame, for the ingest gate in
    // test_nv12_passthrough.cpp. It exists because the branch is otherwise
    // unfalsifiable from a test: `packAlphaFrameForHq` is a VersusApp member,
    // `prepareExternalInputFrame` is a member of this private nested class, and
    // the four predicate tests can only pin the DECISION the branch makes, never
    // that the branch makes it. A future edit restoring the replaced
    // `input.format == NV12 && packing == NV12` leaves every predicate green
    // while disconnecting the geometry guard on a live path - and deleting that
    // guard is a heap over-read, not merely a wrong picture, because this
    // function sizes its copy from the CONFIGURED geometry while the predicate
    // only guarantees the FRAME's. So the branch gets an entrance of its own.
    //
    // No encoder is built and no child process is started: this sets the
    // configuration the caller names and calls the real frame preparation, the
    // same way testOnlyConvertBGRAtoNV12 calls the real conversion.
    bool testOnlyPrepareExternalInput(const CapturedFrame& input,
                                      int encoderWidth,
                                      int encoderHeight,
                                      std::vector<uint8_t>& out,
                                      std::size_t& ingestBytes) {
        config_.width = encoderWidth;
        config_.height = encoderHeight;
        ingestBytes = 0;
        ingestDiag_ = nullptr;
        if (!prepareExternalInputFrame(input)) {
            return false;
        }
        out = externalInputBuffer_;
        // The figure the enqueue site records for `ingestBytes=`, read from the
        // same buffer it would hand the pipe.
        ingestBytes = externalInputBuffer_.size();
        return true;
    }

    // Test-only entrance to the Media Foundation input-type preference, for the
    // gate in test_encoder_output_config.cpp. The pure rule
    // (versus::video::mfInputPrefersRgb32) is gated directly, but a rule that is
    // gated and a rule that is READ are different claims: `shouldPreferRgbInput`
    // is where the frame-format signal enters, and an edit that stopped passing
    // config_.prefersNv12Frames through - or that reinstated the vendor-only
    // answer here - would leave the pure rule's gate green while the defect
    // returned. So the call site gets an entrance of its own, with the same
    // three-layer shape as the other test-only bridges in this file.
    //
    // No encoder, device or transform is created: this sets the three inputs the
    // decision actually reads and asks the real function.
    bool testOnlyPrefersRgbInput(const std::string& encoderName,
                                 bool hardware,
                                 bool framesArePackedNv12) {
        setActiveEncoderName(encoderName);
        usingHardware_ = hardware;
        config_.prefersNv12Frames = framesArePackedNv12;
        return shouldPreferRgbInput();
    }

    // Test-only entrance to the warm-up probe frame's shape, for the gate in
    // test_encoder_output_config.cpp. It exists because the format the probe hands
    // the encoder is the MANDATORY half of the NV12 input-preference fix - without
    // it, correcting the preference alone fails the probe instead of the live
    // frames - and nothing else covers it: a mutation restoring the unconditional
    // BGRA probe leaves every other assertion in that suite green, which was
    // checked by building it.
    //
    // It forwards to the same versus::video::warmupProbeFrame the probe calls, so
    // there is no second copy of the choice to drift. No encoder, device or
    // transform is created.
    VideoEncoder::ProbeFrameShape testOnlyWarmupProbeFrame(int encoderWidth,
                                                           int encoderHeight,
                                                           bool framesArePackedNv12,
                                                           bool externalInputIsGray) {
        config_.width = encoderWidth;
        config_.height = encoderHeight;
        config_.prefersNv12Frames = framesArePackedNv12;
        return warmupProbeFrame(encoderWidth, encoderHeight, config_, externalInputIsGray);
    }

    // Test-only entrance to the environment override PARSER, so the gate can pin
    // what GAME_CAPTURE_MF_INPUT means without depending on the process environment
    // reaching this translation unit (see mfInputPreferenceFromValue). The
    // precedence claim - override read before the rule - is structural in
    // chooseInputType and unchanged by this.
    MfInputPreference testOnlyMfInputPreference(const char *raw) const {
        return mfInputPreferenceFromValue(raw);
    }

    void convertBGRAtoI420(const uint8_t *bgra, int srcW, int srcH, int srcStride,
                           uint8_t *yPlane, uint8_t *uPlane, uint8_t *vPlane,
                           int dstW, int dstH) {
        const auto *pixels = packedBgraForConversion(bgra, srcW, srcH, srcStride, dstW, dstH);

        if ((dstW & 1) || (dstH & 1)) {
            std::fill_n(uPlane, dstW * dstH / 4, static_cast<uint8_t>(128));
            std::fill_n(vPlane, dstW * dstH / 4, static_cast<uint8_t>(128));
        }
        convertPackedBgra420<false>(pixels, dstW, dstH, yPlane, uPlane, vPlane);
    }

    static void copyOpaqueBgra(const CapturedFrame &input, uint8_t *dst) {
        // Windows RGB32 is little-endian BGRA. Force opaque alpha on the copy
        // only: the same source may also feed the separate alpha encoder.
        const size_t rowBytes = static_cast<size_t>(input.width) * 4;
        for (int y = 0; y < input.height; ++y) {
            const auto *src = input.data.data() + static_cast<size_t>(y) * input.stride;
            for (size_t x = 0; x < rowBytes; x += 4) {
                uint32_t pixel;
                std::memcpy(&pixel, src + x, sizeof(pixel));
                pixel |= 0xff000000u;
                std::memcpy(dst + x, &pixel, sizeof(pixel));
            }
            dst += rowBytes;
        }
    }

    void convertBGRAtoRGB32(const uint8_t *bgra, int srcW, int srcH, int srcStride,
                            uint8_t *dst, int dstW, int dstH) {
        blitBgraAspectFit(bgra, srcW, srcH, srcStride, dst, dstW, dstH, dstW * 4, config_);
        // H.264/H.265 MF encoders do not carry alpha. Some hardware MFTs still
        // consult the RGB32 alpha byte during their internal color conversion,
        // so make the primary color stream explicitly opaque.
        for (int y = 0; y < dstH; ++y) {
            uint8_t *row = dst + static_cast<size_t>(y) * static_cast<size_t>(dstW) * 4;
            for (int x = 0; x < dstW; ++x) {
                row[static_cast<size_t>(x) * 4 + 3] = 255;
            }
        }
    }

    EncoderConfig config_{};
    ComPtr<IMFTransform> transform_;
    ComPtr<IMFActivate> activeActivation_;
    ComPtr<IMFShutdown> pendingAsyncShutdown_;
    ComPtr<ID3D11Device> d3dDevice_;
    ComPtr<ID3D11DeviceContext> d3dContext_;
    ComPtr<IMFDXGIDeviceManager> dxgiDeviceManager_;
    ComPtr<IMFMediaEventGenerator> eventGenerator_;
    ICodecAPI* codecApi_ = nullptr;
    GUID inputSubtype_ = MFVideoFormat_NV12;
    UINT dxgiResetToken_ = 0;
    bool comInitialized_ = false;
    bool asyncMft_ = false;
    bool mfStarted_ = false;
    bool initialized_ = false;
    std::atomic<bool> usingHardware_{false};
    bool streamStarted_ = false;
    bool usingExternalFfmpeg_ = false;
    bool externalWarmupInProgress_ = false;
    int handoverPrimingFrames_ = 0;
    bool handoverFirstLivePacket_ = false;
    bool handoverPrefixKeyframeSeen_ = false;
    bool externalForceKeyframeRequested_ = false;
    bool externalFirstPacketLogged_ = false;
    bool externalIvfHeaderParsed_ = false;
    bool externalInputIsNv12_ = true;
    bool externalInputIsGray_ = false;
    int pendingNeedInputEvents_ = 0;
    int pendingHaveOutputEvents_ = 0;
    int64_t frameCount_ = 0;
    int64_t lastInputTimestamp_ = 0;
    int64_t externalFramesSubmitted_ = 0;
    int64_t externalPacketCount_ = 0;
    ExternalOutputFormat externalOutputFormat_ = ExternalOutputFormat::AnnexB;
    bool externalUsingHardware_ = false;
    std::filesystem::path externalFfmpegPath_;
    std::vector<std::string> externalFfmpegArgs_;
    std::vector<uint8_t> externalInputBuffer_;
    std::vector<uint8_t> externalOutputBuffer_;
    std::vector<uint8_t> mfInputBuffer_;
    std::vector<uint8_t> conversionScratchBgra_;
    std::mutex externalIoMutex_;
    std::condition_variable externalIoCv_;
    std::deque<std::vector<uint8_t>> externalInputQueue_;
    std::deque<std::vector<uint8_t>> externalReusableInputBuffers_;
    // Sized for the larger of the two admission bounds; the effective bound for
    // hardware encoders (16) is enforced in enqueueExternalInputFrame so the
    // software start-up allowance below cannot loosen hardware stall detection.
    detail::BoundedSourceTimestampQueue externalPendingOutputPts_{64};
    // Packets the external path parsed but that do not belong to the frame the
    // current call submitted. Ordered as parsed, which is submission order.
    // Bounded so a caller that stops draining - or an encoder that runs far
    // ahead - cannot grow memory without limit; `externalHeldPacketDrops_`
    // counts what the bound discarded.
    std::deque<EncodedPacket> externalHeldPackets_;
    uint64_t externalHeldPacketDrops_ = 0;
    // The identity submitted by the most recent call the external child
    // accepted. On the Annex-B paths the frame a call submits is what closes the
    // PREVIOUS access unit, so this - not the submitted identity - is the
    // identity that call's packet can carry. INT64_MIN means no live frame has
    // been submitted yet, which the priming identities also use and the handover
    // prefix filter drops. Written only by the encode thread; reset where the
    // identity pipeline is reset.
    int64_t externalLastSubmittedIdentity_ = std::numeric_limits<int64_t>::min();
    std::deque<std::pair<LONGLONG, int64_t>> mfPendingSourceTimestamps_;
    std::thread externalWriterThread_;
    std::thread externalReaderThread_;
    std::thread externalStderrThread_;
    bool externalIoStopRequested_ = false;
    bool externalWriterFailed_ = false;
    bool externalReaderFailed_ = false;
    size_t externalPendingInputBytes_ = 0;
    int64_t externalFramesWritten_ = 0;
    std::atomic<EncodeFailureKind> lastEncodeFailureKind_{EncodeFailureKind::None};
    HANDLE externalStdInWrite_ = nullptr;
    HANDLE externalStdOutRead_ = nullptr;
    HANDLE externalStdErrRead_ = nullptr;
    HANDLE externalProcess_ = nullptr;
    HANDLE externalThread_ = nullptr;
    std::string externalEncoderName_;
    mutable std::mutex activeEncoderNameMutex_;
    std::string activeEncoderName_;
    std::atomic<VideoCodec> activeCodec_{VideoCodec::H264};
    // The app's ingest sink (see VideoEncoder::setPipelineDiag). Null until the
    // app hands one in, and every recording site checks.
    versus::diag::PipelineDiag *ingestDiag_ = nullptr;
    // The device the packed-texture hand-off runs on: the GPU packer's own, adopted
    // so a DXGI surface buffer over its NV12 output is usable by the transform. Null
    // on every path that keeps the encoder's private device.
    Microsoft::WRL::ComPtr<ID3D11Device> adoptedDevice_;
    // Set by a hand-off whose call produced no output, cleared by the next produced
    // packet. While set, nothing is handed over: see the ownership rule above.
    bool packedHandoffAwaitingConfirmation_ = false;
    // Packets the transform has produced over this object's life. The confirmation
    // above is a delta over this, because a produced output is the only evidence of
    // consumption this transform gives.
    unsigned long long producedPackets_ = 0;
    bool packedTextureRefused_ = false;
    // Read from MF_SA_D3D11_AWARE on the selected transform; the enumeration's
    // hardware flag cannot answer whether DXGI surfaces can be handed over.
    bool d3d11Aware_ = false;
    unsigned long long packedTextureHandoffs_ = 0;
    unsigned long long packedTextureHandoffRefusals_ = 0;
    unsigned long long packedHandoffUnconfirmed_ = 0;
    detail::FrameWaiter inputWaiter_;
    uint64_t asyncInputFailures_ = 0;
};

// Test-only seam for the hand-off's ownership rule: forces the next hand-off to
// report a bounded miss, so the recovery path (refuse the surface, pack the frame to
// host bytes, wait for a produced packet, resume) can be gated without a stalled
// transform. Declared in video_encoder.h beside the other testOnly* hooks and
// unreachable from any shipped call site.
void VideoEncoder::testOnlySimulateHandoffMiss(bool enable) {
    g_testOnlyHandoffMiss.store(enable, std::memory_order_relaxed);
}

void VideoEncoder::testOnlySimulateHandoffPrefetchedPacket(bool enable) {
    g_testOnlyHandoffPrefetchedPacket.store(enable, std::memory_order_relaxed);
}

void VideoEncoder::testOnlyForceInProcessMfFailure(bool enable) {
    g_testOnlyForceInProcessMfFailure.store(enable, std::memory_order_relaxed);
}

void VideoEncoder::testOnlyForceExternalVendorFailure(bool enable) {
    g_testOnlyForceExternalVendorFailure.store(enable, std::memory_order_relaxed);
}

void VideoEncoder::testOnlyForceD3d11Unaware(bool enable) {
    g_testOnlyForceD3d11Unaware.store(enable, std::memory_order_relaxed);
}

std::string VideoEncoder::testOnlyPackedZeroCopyReason(bool externalChild,
                                                       bool inProcessReady,
                                                       bool hardware,
                                                       bool aware,
                                                       bool adoptedDevice,
                                                       bool deviceManager,
                                                       bool attachFailed,
                                                       bool nv12Input) {
    return packedZeroCopyUnavailableReasonFor(externalChild, inProcessReady, hardware, aware,
                                              adoptedDevice, deviceManager, attachFailed,
                                              nv12Input);
}

#else
// Non-Windows stub
class VideoEncoder::Impl {
  public:
    bool initialize(const EncoderConfig &, bool = false) { return false; }
    bool primeHandover(const CapturedFrame &) { return false; }
    void shutdown() {}
    bool encode(const CapturedFrame &, EncodedPacket &, int64_t) { return false; }
    void adoptD3D11Device(ID3D11Device *) {}
    bool acceptsPackedTexture(int, int) const { return false; }
    std::string packedZeroCopyUnavailableReason() const {
        return "the in-process transform is not initialised";
    }
    bool packedSurfaceSourceAvailable() const { return false; }
    bool encodePackedTexture(ID3D11Texture2D *, int, int, int64_t, EncodedPacket &, int64_t) {
        return false;
    }
    bool packedTextureHandoffUnconfirmed() const { return false; }
    void setBitrate(int) {}
    void requestKeyframe() {}
    void setIngestDiag(versus::diag::PipelineDiag *) {}
    VideoCodec activeCodec() const { return VideoCodec::H264; }
    std::string activeCodecName() const { return "H.264"; }
    std::string activeEncoderName() const { return "unavailable"; }
    std::string activeInputFormatName() const { return "unavailable"; }
    bool isHardwareEncoder() const { return false; }
    EncodeFailureKind lastEncodeFailureKind() const { return EncodeFailureKind::Unsupported; }
    std::vector<EncodedPacket> takePendingPackets() { return {}; }
};
#endif

#endif

#if !defined(VERSUS_HAS_FFMPEG) && defined(_WIN32)
// Test-only oracle for the fused NV12 kernel's parity gate.
//
// It exists so a test can compare against the conversion that ships instead of
// against a second copy of the same coefficients: two implementations that
// repeat each other's arithmetic can be wrong in the same way. The body is a
// forwarding call to the conversion above; it computes nothing itself.
//
// VideoEncoder::Impl is a private nested class, so the bridge is a private
// static member of VideoEncoder, defined after Impl's last partial definition.
// Its instance is never initialised: convertBGRAtoNV12 reaches only the
// aspect-fit rule and its own scratch buffer, so no encoder has to exist for the
// oracle to answer.
//
// Guarded because convertBGRAtoNV12 is part of the Media Foundation backend: the
// FFmpeg backend hands its frames to libswscale and has no copy of this
// arithmetic to compare against. Building this bridge under that backend would
// fail at link, so the wrapper below is a no-op there and leaves its output
// untouched, which makes the parity test fail loudly instead.
void VideoEncoder::testOnlyConvertBGRAtoNV12(const uint8_t *bgra,
                                             int srcW,
                                             int srcH,
                                             std::size_t srcStride,
                                             uint8_t *nv12,
                                             int dstW,
                                             int dstH) {
    Impl impl;
    impl.testOnlyConvertBGRAtoNV12(bgra, srcW, srcH, static_cast<int>(srcStride),
                                   nv12, dstW, dstH);
}

// Test-only bridge to Impl::shouldPreferRgbInput, for the Media Foundation
// input-preference gate. Defined here - in the same guard as the oracle above,
// because it also needs Impl - and forwarding, so the gate asks the shipping
// decision rather than a copy of it.
//
// It exists because the pure rule (versus::video::mfInputPrefersRgb32) can be
// gated directly while the CALL SITE still ignores its frame-format argument: a
// build with `shouldPreferRgbInput` passing a constant false leaves every pure
// rule assertion green and restores the defect, on the H.264 path, for every
// packed run. That mutation was built and confirmed to escape the pure gate, so
// the call site gets an entrance of its own.
bool VideoEncoder::testOnlyPrefersRgbInput(const std::string &encoderName,
                                           bool hardware,
                                           bool framesArePackedNv12) {
    Impl impl;
    return impl.testOnlyPrefersRgbInput(encoderName, hardware, framesArePackedNv12);
}

// Test-only: warm-up probe shape; needs Impl, and the probe format is otherwise
// uncovered.
VideoEncoder::ProbeFrameShape VideoEncoder::testOnlyWarmupProbeFrame(int encoderWidth,
                                                                    int encoderHeight,
                                                                    bool framesArePackedNv12,
                                                                    bool externalInputIsGray) {
    Impl impl;
    return impl.testOnlyWarmupProbeFrame(encoderWidth, encoderHeight, framesArePackedNv12,
                                         externalInputIsGray);
}

int VideoEncoder::testOnlyMfInputPreference(const char *rawValue) {
    Impl impl;
    return static_cast<int>(impl.testOnlyMfInputPreference(rawValue));
}
#endif

bool VideoEncoder::testOnlyPrepareExternalInput(const CapturedFrame &input,
                                                int encoderWidth,
                                                int encoderHeight,
                                                std::vector<uint8_t> &out,
                                                std::size_t &ingestBytes) {
#if !defined(VERSUS_HAS_FFMPEG) && defined(_WIN32)
    Impl impl;
    return impl.testOnlyPrepareExternalInput(input, encoderWidth, encoderHeight, out, ingestBytes);
#else
    (void)input;
    (void)encoderWidth;
    (void)encoderHeight;
    (void)out;
    (void)ingestBytes;
    return false;
#endif
}

bool testOnlyPrepareExternalInputForIngest(const CapturedFrame &input,
                                           int encoderWidth,
                                           int encoderHeight,
                                           std::vector<uint8_t> &out,
                                           std::size_t &ingestBytes) {
    return VideoEncoder::testOnlyPrepareExternalInput(input, encoderWidth, encoderHeight, out, ingestBytes);
}

bool testOnlyPrefersRgbInputForPreference(const std::string &encoderName,
                                          bool hardware,
                                          bool framesArePackedNv12) {
#if !defined(VERSUS_HAS_FFMPEG) && defined(_WIN32)
    return VideoEncoder::testOnlyPrefersRgbInput(encoderName, hardware, framesArePackedNv12);
#else
    (void)encoderName;
    (void)hardware;
    (void)framesArePackedNv12;
    // Refusing rather than guessing: a green here would mean "no signal", not
    // "no preference", and the gate asserts both directions.
    return false;
#endif
}

// The warm-up probe's frame shape, through the real helper. Returns a default
// (BGRA, zero extent) off the Media Foundation backend, which the gate's
// non-BGRA assertions fail on rather than passing quietly.
VideoEncoder::ProbeFrameShape testOnlyWarmupProbeFrameForIngest(int encoderWidth,
                                                                int encoderHeight,
                                                                bool framesArePackedNv12,
                                                                bool externalInputIsGray) {
#if !defined(VERSUS_HAS_FFMPEG) && defined(_WIN32)
    return VideoEncoder::testOnlyWarmupProbeFrame(encoderWidth, encoderHeight, framesArePackedNv12,
                                                  externalInputIsGray);
#else
    (void)encoderWidth;
    (void)encoderHeight;
    (void)framesArePackedNv12;
    (void)externalInputIsGray;
    return VideoEncoder::ProbeFrameShape{};
#endif
}

int testOnlyMfInputPreferenceForIngest(const char *rawValue) {
    return VideoEncoder::testOnlyMfInputPreference(rawValue);
}

void testOnlyConvertBGRAtoNV12ForOracle(const uint8_t *bgra,
                                        int srcW,
                                        int srcH,
                                        std::size_t srcStride,
                                        uint8_t *nv12,
                                        int dstW,
                                        int dstH) {
#if !defined(VERSUS_HAS_FFMPEG) && defined(_WIN32)
    VideoEncoder::testOnlyConvertBGRAtoNV12(bgra, srcW, srcH, srcStride, nv12, dstW, dstH);
#else
    (void)bgra;
    (void)srcW;
    (void)srcH;
    (void)srcStride;
    (void)nv12;
    (void)dstW;
    (void)dstH;
#endif
}

VideoEncoder::VideoEncoder() : impl_(std::make_unique<Impl>()) {}
VideoEncoder::~VideoEncoder() { shutdown(); }

bool VideoEncoder::initialize(const EncoderConfig &config, const CapturedFrame *handoverFrame) {
    const bool prepareHandover = handoverFrame != nullptr;
    ++configurationRevision_;
    config_ = config;
    requestedConfig_ = config;
    fallbackReason_.clear();
    if (prepareHandover && (config.codec != VideoCodec::H264 || config.bFrames != 0 || !config.ffmpegOptions.empty() ||
        (config.preferredHardware != HardwareEncoder::NVENC && config.preferredHardware != HardwareEncoder::QuickSync))) {
        initialized_ = false;
        return false;
    }
    if (config_.codec == VideoCodec::VP9 && config_.requireEveryFrameKeyframe) {
        config_.gopSize = 1;
        config_.bFrames = 0;
        config_.lowLatency = true;
    }
    if (config_.explicitEncoderSelection &&
        config_.codec == VideoCodec::VP9 &&
        config_.preferredHardware != HardwareEncoder::None) {
        spdlog::error(
            "[VideoEncoder] Requested encoder mode {} cannot provide VP9; refusing software category fallback",
            requestedEncoderModeName(config_));
        initialized_ = false;
        return false;
    }

    auto initializeCandidate = [this, prepareHandover](const EncoderConfig &input) {
        EncoderConfig candidate = input;
        if (prepareHandover) candidate.forceFfmpegNvenc = true;
        impl_->shutdown();
        // Re-applied on every (re)initialisation: the DXGI device manager is built
        // inside initialize(), and the packed-texture hand-off only exists if it is
        // built on the device the packer's surface lives on.
        impl_->adoptD3D11Device(adoptedD3dDevice_);
        if (!impl_->initialize(candidate, prepareHandover)) {
            return false;
        }
        config_ = candidate;
        return true;
    };

    if (!config_.explicitEncoderSelection && config_.codec != VideoCodec::H264) {
        const EncoderConfig requested = config_;
#if !defined(VERSUS_HAS_FFMPEG) && defined(_WIN32)
        const auto candidates = detail::autoEncoderCandidateOrder(detectAdapterVendors());
#else
        const auto candidates = detail::autoEncoderCandidateOrder({});
#endif
        initialized_ = false;
        for (const HardwareEncoder candidateMode : candidates) {
            if (requested.codec == VideoCodec::VP9 && candidateMode != HardwareEncoder::None) {
                continue;
            }
            EncoderConfig candidate = requested;
            candidate.preferredHardware = candidateMode;
            if (initializeCandidate(candidate)) {
                initialized_ = true;
                break;
            }
        }
    } else {
        initialized_ = initializeCandidate(config_);
    }

    const EncoderConfig requestedConfig = config;
    if (detail::shouldRetryH264NvencWithFfmpeg(
            requestedConfig,
            impl_->activeEncoderName(),
            initialized_ && impl_->isHardwareEncoder())) {
        const std::string mediaFoundationEncoder = impl_->activeEncoderName();
        EncoderConfig ffmpegNvencConfig = requestedConfig;
        ffmpegNvencConfig.forceFfmpegNvenc = true;
        spdlog::warn(
            "[VideoEncoder] Requested NVENC resolved to unconfirmed encoder '{}'; trying FFmpeg h264_nvenc",
            mediaFoundationEncoder.empty() ? "unavailable" : mediaFoundationEncoder);

        if (initializeCandidate(ffmpegNvencConfig) &&
            impl_->isHardwareEncoder() &&
            !detail::shouldRetryH264NvencWithFfmpeg(
                ffmpegNvencConfig,
                impl_->activeEncoderName(),
                impl_->isHardwareEncoder())) {
            config_ = std::move(ffmpegNvencConfig);
            initialized_ = true;
            fallbackReason_ = "NVIDIA Media Foundation was unavailable; using FFmpeg NVENC.";
            spdlog::info(
                "[VideoEncoder] NVENC fallback active: {}",
                impl_->activeEncoderName());
        } else {
            spdlog::error(
                "[VideoEncoder] Explicit NVIDIA selection failed; FFmpeg h264_nvenc was unavailable or unhealthy");
            impl_->shutdown();
            config_ = requestedConfig;
            initialized_ = false;
        }
    }
    if (initialized_ && !encoderMatchesExplicitSelection(
                            requestedConfig,
                            impl_->activeEncoderName(),
                            impl_->isHardwareEncoder())) {
        spdlog::error(
            "[VideoEncoder] Requested encoder mode {} resolved to disallowed category '{}' via '{}'; rejecting",
            requestedEncoderModeName(requestedConfig),
            encoderCategoryName(impl_->activeEncoderName(), impl_->isHardwareEncoder()),
            impl_->activeEncoderName());
        impl_->shutdown();
        config_ = requestedConfig;
        initialized_ = false;
    }
    if (initialized_ && !requestedConfig.explicitEncoderSelection &&
        !impl_->isHardwareEncoder()) {
        fallbackReason_ = requestedConfig.codec == VideoCodec::VP9
            ? "No supported hardware VP9 path is available; Auto selected software."
            : "No healthy supported hardware encoder was available; Auto selected software.";
    }
    // The in-process route is the shipping default for these codecs, so a child
    // fallback is worth naming even when the child's encoder is hardware: the
    // operator should see WHY the route degraded, not only which encoder runs.
    // An explicitly requested child (strict vendor, or FFmpeg forced) is not a
    // degradation, so the wording must not claim the in-process route was lost.
    // The generic message above covers the software case less specifically, so
    // this is written after it.
    if (initialized_ &&
        !requestedConfig.explicitEncoderSelection && !requestedConfig.forceFfmpegNvenc &&
        (config_.codec == VideoCodec::H264 ||
         (config_.preferInProcessMf &&
          (config_.codec == VideoCodec::AV1 || config_.codec == VideoCodec::H265))) &&
        impl_->activeEncoderName().rfind("FFmpeg", 0) == 0) {
        fallbackReason_ =
            std::string("In-process ") + videoCodecName(config_.codec) +
            (impl_->isHardwareEncoder()
                 ? " encoder unavailable; using the FFmpeg hardware child."
                 : " encoder unavailable; using the FFmpeg software encoder - frame rate may be reduced.");
    }
    // The surface hand-off is capability, not route: an in-process MFT that cannot
    // take a DXGI surface still encodes (from host bytes), so this is a warning the
    // operator must see rather than a route change. The reason names the first
    // failing condition; the pack-gate stays the enforcement.
    if (initialized_ && config_.prefersNv12Frames &&
        impl_->activeEncoderName().rfind("FFmpeg", 0) != 0) {
        const std::string unavailable = impl_->packedZeroCopyUnavailableReason();
        if (!unavailable.empty()) {
            fallbackReason_ = "Zero-copy packed hand-off unavailable (" + unavailable +
                              "); packed frames use host copies.";
        }
    }
    // One always-on line per start when packing was requested, so a log-only
    // report can tell "active" from "never logged" without the pipeline-diag env
    // var. The inactive branch is the same diagnosis the panel reason carries.
    if (initialized_ && config_.prefersNv12Frames) {
        const std::string unavailable = impl_->packedZeroCopyUnavailableReason();
        if (unavailable.empty()) {
            spdlog::info("[VideoEncoder] Zero-copy packed hand-off available: {}",
                         impl_->activeEncoderName());
        } else if (impl_->packedSurfaceSourceAvailable()) {
            spdlog::warn(
                "[VideoEncoder] Zero-copy packed hand-off unavailable ({}); packed frames use host copies",
                unavailable);
        } else {
            spdlog::info(
                "[VideoEncoder] Zero-copy packed hand-off not in use ({}); packed frames use host bytes",
                unavailable);
        }
    }
    protectedPacketContractHealthy_.store(
        initialized_ && config_.requireEveryFrameKeyframe &&
            impl_->activeCodec() == VideoCodec::VP9 &&
            toLowerCopy(impl_->activeEncoderName()).find("libvpx-vp9") !=
                std::string::npos,
        std::memory_order_relaxed);
    if (initialized_ && config_.requireEveryFrameKeyframe &&
        !guaranteesEveryFrameKeyframe()) {
        spdlog::error(
            "[VideoEncoder] Protected VP9 initialization resolved to an incompatible live encoder codec={} encoder='{}'",
            impl_->activeCodecName(),
            impl_->activeEncoderName());
        impl_->shutdown();
        initialized_ = false;
    }
    if (initialized_ && prepareHandover && !impl_->primeHandover(*handoverFrame)) {
        spdlog::warn("[VideoEncoder] Real-frame handover preparation failed; discarding replacement");
        impl_->shutdown();
        initialized_ = false;
    }
    return initialized_;
}

void VideoEncoder::shutdown() {
    ++configurationRevision_;
    impl_->shutdown();
    initialized_ = false;
    fallbackReason_.clear();
    protectedPacketContractHealthy_.store(false, std::memory_order_relaxed);
}

bool VideoEncoder::encode(const CapturedFrame &frame, EncodedPacket &packet) {
    return encodeWithSourceTimestamp(frame, packet, frame.timestamp);
}

bool VideoEncoder::encodeWithSourceTimestamp(const CapturedFrame &frame,
                                             EncodedPacket &packet,
                                             int64_t sourceTimestamp) {
    if (!initialized_) {
        return false;
    }
    if (sourceTimestamp == std::numeric_limits<int64_t>::min()) {
        return false;
    }
    bool ok = impl_->encode(frame, packet, sourceTimestamp);
    if (ok && config_.requireEveryFrameKeyframe) {
        protectedPacketContractHealthy_.store(
            packet.codec == VideoCodec::VP9 && packet.isKeyframe,
            std::memory_order_relaxed);
    }
    if (ok && packetCallback_) {
        packetCallback_(packet);
    }
    return ok;
}

std::vector<EncodedPacket> VideoEncoder::takePendingPackets() {
    return impl_->takePendingPackets();
}

bool VideoEncoder::restartExternalIoWorkersForTesting() {
    if (!impl_) {
        return false;
    }
    return impl_->restartExternalIoWorkersForTesting();
}

void VideoEncoder::setBitrate(int kbps) {
    ++configurationRevision_;
    impl_->setBitrate(kbps);
    config_.bitrate = kbps;
}

void VideoEncoder::setPipelineDiag(versus::diag::PipelineDiag *diag) {
    pipelineDiag_ = diag;
    if (impl_) {
        impl_->setIngestDiag(diag);
    }
}

void VideoEncoder::swapPipeline(VideoEncoder &other) {
    using std::swap;
    swap(impl_, other.impl_);
    swap(config_, other.config_);
    swap(requestedConfig_, other.requestedConfig_);
    swap(initialized_, other.initialized_);
    swap(fallbackReason_, other.fallbackReason_);
    const bool healthy = protectedPacketContractHealthy_.load(std::memory_order_relaxed);
    protectedPacketContractHealthy_.store(
        other.protectedPacketContractHealthy_.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    other.protectedPacketContractHealthy_.store(healthy, std::memory_order_relaxed);
    // The sink belongs to the caller, not to the pipeline that just moved: the
    // Impl that arrived here was built on the other object and knows nothing
    // about this one's diag.
    impl_->setIngestDiag(pipelineDiag_);
    other.impl_->setIngestDiag(other.pipelineDiag_);
    ++configurationRevision_;
    ++other.configurationRevision_;
}

void VideoEncoder::requestKeyframe() {
    impl_->requestKeyframe();
}

bool VideoEncoder::guaranteesEveryFrameKeyframe() const {
    return detail::protectedVp9RuntimeContractHealthy(
        initialized_,
        config_.requireEveryFrameKeyframe,
        impl_->activeCodec(),
        impl_->activeEncoderName(),
        protectedPacketContractHealthy_.load(std::memory_order_relaxed));
}

VideoCodec VideoEncoder::activeCodec() const {
    return impl_->activeCodec();
}

std::string VideoEncoder::activeCodecName() const {
    return impl_->activeCodecName();
}

std::string VideoEncoder::activeEncoderName() const {
    return impl_->activeEncoderName();
}

std::string VideoEncoder::requestedEncoderMode() const {
    return requestedEncoderModeName(requestedConfig_);
}

std::string VideoEncoder::activeEncoderCategory() const {
    return encoderCategoryName(impl_->activeEncoderName(), impl_->isHardwareEncoder());
}

std::string VideoEncoder::encoderFallbackReason() const {
    return fallbackReason_;
}

std::string VideoEncoder::activeInputFormatName() const {
    return impl_->activeInputFormatName();
}

bool VideoEncoder::isHardwareEncoderActive() const {
    return impl_->isHardwareEncoder();
}

EncodeFailureKind VideoEncoder::lastEncodeFailureKind() const {
    return impl_->lastEncodeFailureKind();
}

void VideoEncoder::adoptD3D11Device(ID3D11Device *device) {
    // Kept on this object as well as handed to the pipeline: the pipeline is
    // rebuilt on every re-initialisation, and a texture hand-off is a property of
    // the process owning the GPU packer, not of one Impl.
    adoptedD3dDevice_ = device;
    impl_->adoptD3D11Device(device);
}

bool VideoEncoder::acceptsPackedNv12Texture(int wireWidth, int wireHeight) const {
    return impl_->acceptsPackedTexture(wireWidth, wireHeight);
}

bool VideoEncoder::zeroCopyActive() const {
    return initialized_ && config_.prefersNv12Frames &&
           impl_->activeEncoderName().rfind("FFmpeg", 0) != 0 &&
           impl_->packedZeroCopyUnavailableReason().empty();
}

unsigned long long VideoEncoder::packedTextureHandoffs() const {
    return impl_->packedTextureHandoffs();
}

unsigned long long VideoEncoder::packedTextureHandoffRefusals() const {
    return impl_->packedTextureHandoffRefusals();
}

bool VideoEncoder::packedTextureHandoffUnconfirmed() const {
    return impl_->packedTextureHandoffUnconfirmed();
}

bool VideoEncoder::encodePackedTextureWithSourceTimestamp(ID3D11Texture2D *packedNv12,
                                                         int wireWidth,
                                                         int wireHeight,
                                                         int64_t timestamp,
                                                         EncodedPacket &packet,
                                                         int64_t sourceTimestamp) {
    if (!initialized_) {
        return false;
    }
    if (sourceTimestamp == std::numeric_limits<int64_t>::min()) {
        return false;
    }
    const bool ok =
        impl_->encodePackedTexture(packedNv12, wireWidth, wireHeight, timestamp, packet, sourceTimestamp);
    if (ok && config_.requireEveryFrameKeyframe) {
        protectedPacketContractHealthy_.store(
            packet.codec == VideoCodec::VP9 && packet.isKeyframe,
            std::memory_order_relaxed);
    }
    // The callback, the keyframe contract and the initialisation guard are the
    // host-bytes path's, restated for this entry point so a caller can switch
    // between the two without discovering a difference.
    if (ok && packetCallback_) {
        packetCallback_(packet);
    }
    return ok;
}

std::string VideoEncoder::resolveFfmpegPath(const std::string &configuredPath) {
    return resolveFfmpegPathImpl(configuredPath).string();
}

FfmpegProbeInfo VideoEncoder::probeFfmpeg(const std::string &configuredPath) {
    return probeFfmpegImpl(configuredPath);
}

FfmpegProbeInfo VideoEncoder::completedFfmpegProbe(const std::string &configuredPath) {
    const std::string key = trimCopyForPath(configuredPath);
    // Independent of the mutex held by the slow process probe. Return the last
    // completed metadata for this configuration, never another path's result.
    std::unique_lock<std::mutex> lock(completedProbeMutex, std::try_to_lock);
    if (lock.owns_lock()) {
        for (const auto &entry : completedProbes) {
            if (entry.first == key) {
                return entry.second;
            }
        }
    }
    FfmpegProbeInfo info;
    info.userOverride = !key.empty();
    info.error = "FFmpeg probe result not yet available for this configuration";
    return info;
}

#if !defined(VERSUS_HAS_FFMPEG) && defined(_WIN32)
// The route predicate and the keyframe reader are both load-bearing for the
// in-process AV1/HEVC route and neither is reachable through a public API, so the
// gates read the same functions the shipping path calls.
bool testOnlyRequiresExternalFfmpeg(const EncoderConfig &config) {
    return detail::requiresExternalFfmpeg(config);
}

bool testOnlyAccessUnitIsKeyframe(VideoCodec codec, const std::vector<uint8_t> &accessUnit) {
    return detail::accessUnitIsKeyframe(codec, accessUnit);
}
#endif

}  // namespace versus::video




