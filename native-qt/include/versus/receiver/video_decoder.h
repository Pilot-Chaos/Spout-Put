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
// The COM interface behind the MF decoder's transform; declared here so the test seam below needs no
// Media Foundation header in every consumer.
struct IMFTransform;

namespace versus::receiver {

// Bound on access units a decoder may retain after refusing them (EAGAIN / MF_E_NOTACCEPTING). A
// decoder that never frees capacity must cost frames, not memory: when the queue is full the oldest
// retained unit is dropped to make room for the new one. 8 units is ~0.13 s at 60 fps.
inline constexpr std::size_t kMaxRetainedInputs = 8;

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
    // Coded texture size: what the hardware decoder rounded the picture up to (384x256 for a 320x180
    // HEVC stream, 1920x1088 for 1080 rows of H.264). This is the size to copy FROM.
    int width = 0;
    int height = 0;
    // Visible picture size: the stream's own dimensions, i.e. the coded size minus the codec's
    // conformance crop. This is the size to present. It equals width/height when nothing is padded.
    // Callers must use these for geometry and must not infer them from the texture.
    int visibleWidth = 0;
    int visibleHeight = 0;
    // Crop origin inside the coded frame, in pixels. Zero unless the stream's SPS carries a non-centred
    // conformance window, which MF exposes as MF_MT_MINIMUM_DISPLAY_APERTURE offsets.
    int cropLeft = 0;
    int cropTop = 0;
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

// The frame-pool format a decoder must allocate for a stream of this bit depth: 8-bit uses NV12,
// deeper (10/12-bit) P010. Declared before the interface because poolFormat() reports it.
enum class PoolFormat : int { Nv12, P010 };
[[nodiscard]] PoolFormat poolFormatForBitDepth(int bitDepth);

class VideoDecoder {
  public:
    virtual ~VideoDecoder() = default;

    // width/height are the stream size hint; the decoder sizes its initial pool from them. Zero or
    // negative means unknown (the first access unit carries the real size): a decoder must treat
    // that as "use its default pool" rather than build an invalid zero-sized media type.
    virtual bool init(ID3D11Device *device, VideoCodec codec, int width, int height) = 0;
    // One access unit, Annex B for H.264/H.265 and OBUs for AV1.
    virtual bool decode(const std::uint8_t *data, std::size_t size, std::int64_t ptsUs) = 0;
    // Access units the decoder is holding because it refused them (AVERROR(EAGAIN) /
    // MF_E_NOTACCEPTING). decode() returns true while this is non-zero: the unit was retained, never
    // dropped, and take() retries it as soon as the decoder frees capacity. Zero means every unit
    // offered so far was accepted.
    [[nodiscard]] virtual std::size_t retainedInputs() const { return 0; }

    // The frame pool the decoder is actually using. It follows the stream's bit depth, which is only
    // known once the first packet has been parsed, so it can differ from the value at init().
    [[nodiscard]] virtual PoolFormat poolFormat() const { return PoolFormat::Nv12; }

    // Test seam: make the next N input offers be refused as if the decoder were full. A real
    // hardware decoder on a fast host accepts everything, so the retention path cannot otherwise be
    // driven; the refusal is the same one AVERROR(EAGAIN) produces.
    virtual void refuseInputForTesting(int /*times*/) {}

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

// Null on failure, with `reason` naming the backend that was refused and why. `chosen` receives the
// backend actually selected, so the worker's stats can name it instead of guessing from "Auto".
std::unique_ptr<VideoDecoder> makeDecoder(ID3D11Device *device, VideoCodec codec,
                                          DecoderBackend preferred = DecoderBackend::Auto,
                                          std::string *reason = nullptr,
                                          DecoderBackend *chosen = nullptr);

// The decoder factory shape, injectable so the init-fallback policy below can be tested without a
// GPU. Empty means makeDecoder().
using DecoderMaker = std::function<std::unique_ptr<VideoDecoder>(
    ID3D11Device *device, VideoCodec codec, DecoderBackend preferred, std::string *reason,
    DecoderBackend *chosen)>;

// Builds and initialises one decoder. `width`/`height` are the stream size hint: zero means unknown
// and is passed through (both backends accept it); a negative value is refused before any decoder is
// built. Auto is Media Foundation first, then FFmpeg; when the selected backend enumerates but its
// init() fails (a common driver/MFT outcome), Auto tries FFmpeg once and reports both errors in
// `reason` when that fails too. An explicit backend never falls back. Returns an initialised decoder,
// or null with `reason` naming what refused.
std::unique_ptr<VideoDecoder> makeInitializedDecoder(ID3D11Device *device, VideoCodec codec,
                                                      int width, int height,
                                                      DecoderBackend preferred = DecoderBackend::Auto,
                                                      std::string *reason = nullptr,
                                                      DecoderBackend *chosen = nullptr,
                                                      const DecoderMaker &maker = {});

// The backends themselves, also used directly by diagnostics and the tests.
std::unique_ptr<VideoDecoder> makeMfDecoder();
std::unique_ptr<VideoDecoder> makeFfmpegDecoder();

// Test seam: a Media Foundation decoder driving a supplied transform, with no MFT enumeration, no
// D3D11 device manager and no hardware dependency. The output-type choice, the
// MF_E_TRANSFORM_STREAM_CHANGE retry and the failure bookkeeping are the same production code; only
// the transform is injected, so a host with no hardware MFT can still prove those paths. The
// returned decoder takes its own reference.
std::unique_ptr<VideoDecoder> makeMfDecoderWithTransform(::IMFTransform *transform,
                                                        VideoCodec codec);

}  // namespace versus::receiver