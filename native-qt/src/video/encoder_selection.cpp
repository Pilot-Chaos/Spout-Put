#include "versus/video/encoder_selection.h"

#include <algorithm>
#include <cctype>

namespace versus::video::detail {

std::vector<HardwareEncoder> autoEncoderCandidateOrder(const AdapterVendors &v) {
    if (!v.nvidia && !v.intel && !v.amd) {
        return {HardwareEncoder::NVENC, HardwareEncoder::QuickSync,
                HardwareEncoder::AMF, HardwareEncoder::None};
    }
    std::vector<HardwareEncoder> order;
    if (v.nvidia) order.push_back(HardwareEncoder::NVENC);
    if (v.intel) order.push_back(HardwareEncoder::QuickSync);
    if (v.amd) order.push_back(HardwareEncoder::AMF);
    order.push_back(HardwareEncoder::None);
    return order;
}

std::vector<HardwareEncoder> autoH264HardwareChildOrder(const AdapterVendors &v) {
    std::vector<HardwareEncoder> order;
    if (v.nvidia) order.push_back(HardwareEncoder::NVENC);
    if (v.intel) order.push_back(HardwareEncoder::QuickSync);
    if (v.amd) order.push_back(HardwareEncoder::AMF);
    return order;
}

bool requiresExternalFfmpeg(const EncoderConfig &config) {
    if (config.forceFfmpegNvenc) {
        return true;
    }
    // Explicit AMD and QuickSync take the FFmpeg child: AMD's AMF is exposed by FFmpeg on a host
    // that registers no native AMD MFT (the same category, not a fallback), and QSV has its own
    // child encoder. Auto keeps the in-process route first for AV1/HEVC.
    const bool explicitVendor =
        config.explicitEncoderSelection &&
        (config.preferredHardware == HardwareEncoder::QuickSync ||
         config.preferredHardware == HardwareEncoder::AMF);
    if (config.codec == VideoCodec::H264) {
        return explicitVendor;
    }
    if (config.codec == VideoCodec::AV1 || config.codec == VideoCodec::H265) {
        return !config.preferInProcessMf || explicitVendor;
    }
    return true;  // VP8/VP9 stay on the external FFmpeg child
}

bool allowsH264SoftwareChildFallback(const EncoderConfig &config) {
    return config.codec == VideoCodec::H264 &&
           !config.explicitEncoderSelection &&
           !config.forceFfmpegNvenc;
}

bool allowsExternalChildFallback(const EncoderConfig &config) {
    if (config.forceFfmpegNvenc) {
        return false;
    }
    if (config.explicitEncoderSelection &&
        (config.preferredHardware == HardwareEncoder::QuickSync ||
         config.preferredHardware == HardwareEncoder::AMF)) {
        return false;
    }
    if (config.codec == VideoCodec::H264) {
        return allowsH264SoftwareChildFallback(config);
    }
    return true;
}

std::vector<std::string> amfEncoderArgs(VideoCodec codec) {
    std::vector<std::string> args{"-usage", "lowlatency", "-quality", "balanced",
                                  "-rc", "cbr", "-enforce_hrd", "1", "-async_depth", "1"};
    if (codec == VideoCodec::H264) {
        args.insert(args.end(), {"-bf", "0", "-forced_idr", "1", "-aud", "1",
                                 "-header_spacing", "1"});
    } else if (codec == VideoCodec::H265) {
        args.insert(args.end(), {"-forced_idr", "1", "-aud", "1",
                                 "-header_insertion_mode", "idr"});
    } else if (codec == VideoCodec::AV1) {
        // FFmpeg's av1_amf exposes header_insertion_mode values: none, gop, frame
        // (AMF_VIDEO_ENCODER_AV1_HEADER_INSERTION_MODE_KEY_FRAME_ALIGNED).
        // It does not expose "idr" or "-aud".
        args.insert(args.end(), {"-bf", "0", "-forced_idr", "1",
                                 "-header_insertion_mode", "frame"});
    }
    return args;
}

int autoHardwareMftPriority(const std::string &encoderName) {
    std::string lower = encoderName;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    if (lower.find("nvidia") != std::string::npos ||
        lower.find("nvenc") != std::string::npos ||
        lower.find("geforce") != std::string::npos ||
        lower.find("amd") != std::string::npos ||
        lower.find("radeon") != std::string::npos ||
        lower.find("amf") != std::string::npos ||
        lower.find("intel") != std::string::npos ||
        lower.find("quick sync") != std::string::npos ||
        lower.find("qsv") != std::string::npos) {
        return 0;
    }
    if (lower.find("dx12") != std::string::npos ||
        lower.find("avc dx") != std::string::npos ||
        lower.find("hevc dx") != std::string::npos) {
        return 1;
    }
    return 2;
}

bool shutdownMftActivation(const MftActivationShutdownOps &ops) {
    if (!ops.shutdownObject || !ops.shutdownObject()) {
        return false;
    }
    if (ops.hasAsyncShutdown) {
        const AsyncShutdownQuery status = ops.queryShutdownStatus
            ? ops.queryShutdownStatus()
            : AsyncShutdownQuery::Unavailable;
        if (status == AsyncShutdownQuery::NotInitiated) {
            if (ops.shutdownDirect && ops.shutdownDirect() && ops.waitForShutdownCompletion) {
                ops.waitForShutdownCompletion();
            }
        } else if (status == AsyncShutdownQuery::Initiated) {
            if (ops.waitForShutdownCompletion) {
                ops.waitForShutdownCompletion();
            }
        }
    }
    return true;
}

}  // namespace versus::video::detail
