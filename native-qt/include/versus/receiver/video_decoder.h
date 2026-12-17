#pragma once

#include <dxgiformat.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

// Hardware video decoding for the receiver worker.
//
// Two backends and no third: Media Foundation when the machine has a D3D11-aware decoder MFT, and
// FFmpeg D3D11VA otherwise. A software decoder is deliberately absent — the whole receive path keeps
// frames on the GPU, and a CPU decoder would copy every frame twice per stream.
//
// A decoded frame is a texture the caller borrows, never copies: `DecodedFrame::texture` lives on
// the decode device and `arraySlice` is the texture-array element (D3D11VA decodes into an array
// texture). `owner` holds the reference that keeps it alive, so the caller can release the frame
// when the shader has finished with it.

struct ID3D11Device;
struct ID3D11Texture2D;

namespace versus::receiver {

enum class VideoCodec {
    H264,
    H265,
    AV1,
};

const char *videoCodecName(VideoCodec codec);

enum class DecoderBackend {
    Auto,             // Media Foundation when available, FFmpeg D3D11VA otherwise
    MediaFoundation,  // exactly this one, or a named failure
    Ffmpeg,
};

const char *decoderBackendName(DecoderBackend backend);

struct DecodedFrame {
    ID3D11Texture2D *texture = nullptr;
    int arraySlice = 0;
    int width = 0;
    int height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    std::int64_t ptsUs = 0;
    // Keeps the texture (and the decoder frame it came from) alive; opaque to the caller.
    std::shared_ptr<void> owner;
};

struct DecoderCapabilities {
    bool mfAvailable = false;
    std::string mfReason;  // why not, when false: named, e.g. "no D3D11-aware H.264 decoder MFT"
    bool ffmpegAvailable = false;
    std::string ffmpegReason;
};

class VideoDecoder {
  public:
    virtual ~VideoDecoder() = default;

    // width/height are the display size from the stream; the decoder sizes its pool from them.
    virtual bool init(ID3D11Device *device, VideoCodec codec, int width, int height) = 0;
    // One access unit, Annex B for H.264/H.265 and OBUs for AV1.
    virtual bool decode(const std::uint8_t *data, std::size_t size, std::int64_t ptsUs) = 0;
    // The next decoded frame, or nullopt when the decoder needs more input.
    virtual std::optional<DecodedFrame> take() = 0;
    virtual DecoderBackend backend() const = 0;
    // Why the last init/decode attempt failed, in words the worker can log and a support report can
    // keep. Empty after a success.
    virtual std::string lastError() const = 0;
};

// The Media Foundation policy, as a pure predicate so it is testable without a GPU: only a decoder
// MFT that is D3D11-aware may be used, and a software MFT is rejected with a named reason.
bool mfMftIsAcceptable(bool d3d11Aware, std::string *reason);

// Probe seams. The tests drive selection with fakes, so the order and the named reasons are testable
// on a machine with no decoder at all.
using BackendProbe = std::function<bool(VideoCodec, std::string *reason)>;

DecoderCapabilities probeDecoders(VideoCodec codec, const BackendProbe &mfProbe,
                                  const BackendProbe &ffmpegProbe);
// The real probes: MF enumerates decoder MFTs, FFmpeg loads the staged bundle.
DecoderCapabilities probeDecoders(VideoCodec codec);
bool mfDecoderAvailable(VideoCodec codec, std::string *reason);
bool ffmpegDecoderAvailable(VideoCodec codec, std::string *reason);

// Auto is MF, then FFmpeg exactly once, then a named failure; an explicit backend never falls back.
std::optional<DecoderBackend> selectBackend(const DecoderCapabilities &capabilities,
                                            DecoderBackend preferred, std::string *reason);

// Null on failure, with `reason` naming the backend that was refused and why.
std::unique_ptr<VideoDecoder> makeDecoder(ID3D11Device *device, VideoCodec codec,
                                          DecoderBackend preferred = DecoderBackend::Auto,
                                          std::string *reason = nullptr);

// The backends themselves, also used directly by diagnostics and the tests.
std::unique_ptr<VideoDecoder> makeMfDecoder();
std::unique_ptr<VideoDecoder> makeFfmpegDecoder();

}  // namespace versus::receiver
