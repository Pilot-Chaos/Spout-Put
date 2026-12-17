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

std::unique_ptr<VideoDecoder> makeInitializedDecoder(ID3D11Device *device, VideoCodec codec,
                                                      int width, int height,
                                                      DecoderBackend preferred,
                                                      std::string *reason, DecoderBackend *chosen,
                                                      const DecoderMaker &maker)
{
    const auto setReason = [reason](std::string text) {
        if (reason != nullptr) {
            *reason = std::move(text);
        }
    };
    if (device == nullptr) {
        setReason("no D3D11 device to decode on");
        return nullptr;
    }
    if (width < 0 || height < 0) {
        setReason("invalid decode size " + std::to_string(width) + "x" + std::to_string(height));
        return nullptr;
    }

    const DecoderMaker build =
        maker ? maker
              : DecoderMaker([](ID3D11Device *dev, VideoCodec c, DecoderBackend p, std::string *r,
                                DecoderBackend *ch) { return makeDecoder(dev, c, p, r, ch); });

    std::string selectionReason;
    // Held locally so a card that never initialises does not leave a backend name behind for the
    // caller to report as if it had been chosen (review t2 #24).
    DecoderBackend primaryChosen = DecoderBackend::Auto;
    auto decoder = build(device, codec, preferred, &selectionReason, &primaryChosen);
    if (!decoder) {
        setReason(selectionReason);
        return nullptr;
    }
    if (decoder->init(device, codec, width, height)) {
        if (chosen != nullptr) {
            *chosen = primaryChosen == DecoderBackend::Auto ? decoder->backend() : primaryChosen;
        }
        setReason(selectionReason);
        return decoder;
    }

    const std::string primaryError = decoder->lastError();
    const DecoderBackend primary =
        primaryChosen != DecoderBackend::Auto ? primaryChosen : decoder->backend();
    if (preferred != DecoderBackend::Auto || primary != DecoderBackend::MediaFoundation) {
        setReason("the " + std::string(decoderBackendName(primary)) +
                  " decoder did not initialise: " + primaryError);
        return nullptr;
    }

    // Media Foundation enumerated a D3D11-aware MFT but its init() refused: try FFmpeg D3D11VA once,
    // exactly the fallback Auto promises, before failing the card (review t1 H4).
    std::string fallbackReason;
    DecoderBackend fallbackChosen = DecoderBackend::Auto;
    auto fallback = build(device, codec, DecoderBackend::Ffmpeg, &fallbackReason, &fallbackChosen);
    if (fallback && fallback->init(device, codec, width, height)) {
        if (chosen != nullptr) {
            *chosen = fallbackChosen == DecoderBackend::Auto ? DecoderBackend::Ffmpeg : fallbackChosen;
        }
        setReason("Media Foundation init failed (" + primaryError + "); " +
                  (fallbackReason.empty() ? std::string("using FFmpeg D3D11VA") : fallbackReason));
        return fallback;
    }
    const std::string fallbackError =
        fallback ? fallback->lastError()
                 : (fallbackReason.empty() ? std::string("no FFmpeg decoder available")
                                           : fallbackReason);
    setReason("the Media Foundation decoder did not initialise (" + primaryError +
              ") and the FFmpeg fallback did not initialise (" + fallbackError + ")");
    return nullptr;
}

}  // namespace versus::receiver
