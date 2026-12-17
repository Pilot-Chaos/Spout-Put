#include "versus/receiver/video_decoder.h"

#include <algorithm>
#include <utility>

namespace versus::receiver {

const char *videoCodecName(VideoCodec codec)
{
    switch (codec) {
    case VideoCodec::H264: return "H.264";
    case VideoCodec::H265: return "HEVC";
    case VideoCodec::AV1: return "AV1";
    }
    return "unknown";
}

const char *decoderBackendName(DecoderBackend backend)
{
    switch (backend) {
    case DecoderBackend::Auto: return "auto";
    case DecoderBackend::MediaFoundation: return "Media Foundation";
    case DecoderBackend::Ffmpeg: return "FFmpeg D3D11VA";
    }
    return "unknown";
}

DecoderCapabilities probeDecoders(VideoCodec codec, const BackendProbe &mfProbe,
                                  const BackendProbe &ffmpegProbe)
{
    DecoderCapabilities capabilities;
    if (mfProbe) {
        capabilities.mfAvailable = mfProbe(codec, &capabilities.mfReason);
    }
    if (ffmpegProbe) {
        capabilities.ffmpegAvailable = ffmpegProbe(codec, &capabilities.ffmpegReason);
    }
    return capabilities;
}

DecoderCapabilities probeDecoders(VideoCodec codec)
{
    return probeDecoders(codec, mfDecoderAvailable, ffmpegDecoderAvailable);
}

std::optional<DecoderBackend> selectBackend(const DecoderCapabilities &capabilities,
                                            DecoderBackend preferred, std::string *reason)
{
    const auto refuse = [reason](std::string text) {
        if (reason != nullptr) {
            *reason = std::move(text);
        }
        return std::optional<DecoderBackend>{};
    };

    if (preferred == DecoderBackend::MediaFoundation) {
        if (capabilities.mfAvailable) {
            return DecoderBackend::MediaFoundation;
        }
        return refuse(capabilities.mfReason.empty() ? "no D3D11-aware decoder MFT available"
                                                    : capabilities.mfReason);
    }
    if (preferred == DecoderBackend::Ffmpeg) {
        if (capabilities.ffmpegAvailable) {
            return DecoderBackend::Ffmpeg;
        }
        return refuse(capabilities.ffmpegReason.empty() ? "FFmpeg D3D11VA is not available"
                                                        : capabilities.ffmpegReason);
    }

    // Auto: Media Foundation first, then FFmpeg exactly once. One fallback, named both ways, so a
    // support report can say which backend refused and why rather than "decoder unavailable".
    if (capabilities.mfAvailable) {
        if (reason != nullptr) {
            reason->clear();
        }
        return DecoderBackend::MediaFoundation;
    }
    if (capabilities.ffmpegAvailable) {
        if (reason != nullptr) {
            *reason = capabilities.mfReason.empty() ? "Media Foundation unavailable"
                                                    : capabilities.mfReason;
        }
        return DecoderBackend::Ffmpeg;
    }

    std::string combined = "no hardware decoder for this codec: ";
    combined += capabilities.mfReason.empty() ? "Media Foundation unavailable"
                                              : capabilities.mfReason;
    combined += "; ";
    combined += capabilities.ffmpegReason.empty() ? "FFmpeg unavailable"
                                                  : capabilities.ffmpegReason;
    return refuse(std::move(combined));
}

std::unique_ptr<VideoDecoder> makeDecoder(ID3D11Device *device, VideoCodec codec,
                                          DecoderBackend preferred, std::string *reason,
                                          DecoderBackend *chosen)
{
    if (device == nullptr) {
        if (reason != nullptr) {
            *reason = "no D3D11 device to decode on";
        }
        return nullptr;
    }

    std::string selectionReason;
    const auto backend = selectBackend(probeDecoders(codec), preferred, &selectionReason);
    if (reason != nullptr) {
        *reason = selectionReason;
    }
    if (!backend.has_value()) {
        return nullptr;
    }
    if (chosen != nullptr) {
        *chosen = *backend;
    }
    switch (*backend) {
    case DecoderBackend::MediaFoundation: return makeMfDecoder();
    case DecoderBackend::Ffmpeg: return makeFfmpegDecoder();
    case DecoderBackend::Auto: break;
    }
    return nullptr;
}

}  // namespace versus::receiver
