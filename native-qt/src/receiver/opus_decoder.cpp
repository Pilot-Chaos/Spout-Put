#include "versus/receiver/opus_decoder.h"

#include <opus.h>

#include <utility>

// Receive-side Opus decoder (receiver Task F3).
//
// libopus is used directly, the mirror of versus::audio::OpusEncoder: opus_decoder_create for the
// negotiated rate/channels, opus_decode_float into interleaved float frames, and the same call with a
// null payload for packet-loss concealment. Nothing here is encoder-specific and nothing here needs
// Qt, so ReceiverWorker (a Qt-free process) can own one decoder per stream.

namespace versus::receiver {

namespace {

constexpr std::size_t kMaxPacketBytes = 3825;  // 3 x 1275: Opus's maximum packet size
// Concealment before any packet has been decoded has no duration to copy: 10 ms is the VDO.Ninja
// packet length.
constexpr int kDefaultConcealFrames = 480;

bool isSupportedSampleRate(int sampleRate)
{
    return sampleRate == 8000 || sampleRate == 12000 || sampleRate == 16000 ||
           sampleRate == 24000 || sampleRate == 48000;
}

std::string unsupportedRateMessage(int sampleRate)
{
    return "unsupported Opus sample rate " + std::to_string(sampleRate) +
           ": use 8000, 12000, 16000, 24000 or 48000";
}

std::string unsupportedChannelsMessage(int channels)
{
    return "unsupported Opus channel count " + std::to_string(channels) + ": use 1 or 2";
}

}  // namespace

struct OpusDecoder::Impl {
    ::OpusDecoder *decoder = nullptr;
    int sampleRate = 0;
    int channels = 0;
    // Sized to frames() * channels() after every successful call; the vector keeps its capacity, so
    // the per-packet resize does not allocate on the audio path.
    std::vector<float> samples;
    // Duration of the last frame libopus produced. Concealment asks for exactly that many frames, so
    // a lost 10 ms packet is replaced by 10 ms and not by the 120 ms maximum.
    int lastFrames = 0;
    int frames = 0;
    std::uint64_t packetsDecoded = 0;
    std::uint64_t lossesConcealed = 0;
    std::string error;

    void reset()
    {
        if (decoder != nullptr) {
            opus_decoder_destroy(decoder);
            decoder = nullptr;
        }
        sampleRate = 0;
        channels = 0;
        samples.clear();
        samples.shrink_to_fit();
        lastFrames = 0;
        frames = 0;
        packetsDecoded = 0;
        lossesConcealed = 0;
        error.clear();
    }
};

OpusDecoder::OpusDecoder() : impl_(std::make_unique<Impl>()) {}

OpusDecoder::~OpusDecoder()
{
    shutdown();
}

bool OpusDecoder::initialize(int sampleRate, int channels)
{
    shutdown();

    if (!isSupportedSampleRate(sampleRate)) {
        impl_->error = unsupportedRateMessage(sampleRate);
        return false;
    }
    if (channels != 1 && channels != 2) {
        impl_->error = unsupportedChannelsMessage(channels);
        return false;
    }

    int status = OPUS_OK;
    ::OpusDecoder *decoder = opus_decoder_create(sampleRate, channels, &status);
    if (decoder == nullptr || status != OPUS_OK) {
        impl_->error = std::string("opus_decoder_create failed: ") + opus_strerror(status);
        if (decoder != nullptr) {
            opus_decoder_destroy(decoder);
        }
        return false;
    }

    impl_->decoder = decoder;
    impl_->sampleRate = sampleRate;
    impl_->channels = channels;
    impl_->samples.assign(static_cast<std::size_t>(kMaxFrameSamples) *
                              static_cast<std::size_t>(channels),
                          0.0f);
    impl_->samples.clear();
    impl_->lastFrames = 0;
    impl_->frames = 0;
    impl_->error.clear();
    return true;
}

void OpusDecoder::shutdown()
{
    impl_->reset();
}

int OpusDecoder::decode(const std::uint8_t *packet, std::size_t size, bool fec, bool lost)
{
    if (impl_->decoder == nullptr) {
        impl_->error = "OpusDecoder is not initialized";
        impl_->frames = 0;
        return -1;
    }

    // A null or empty packet, or the explicit `lost` flag, is a missing frame: libopus conceals it
    // from the previous packet instead of failing, which is what a jitter buffer wants after a gap.
    const bool conceal = lost || packet == nullptr || size == 0;
    if (!conceal && size > kMaxPacketBytes) {
        impl_->error = "Opus packet is too large (" + std::to_string(size) +
                       " bytes; the maximum is " + std::to_string(kMaxPacketBytes) + ")";
        impl_->samples.clear();
        impl_->frames = 0;
        return -1;
    }

    // Concealment replaces one frame of the last decoded duration; the 120 ms maximum would turn a
    // lost 10 ms packet into a 120 ms gap filler. An FEC decode is the same case in a different
    // direction: `fec = true` asks libopus to reconstruct the *missing* frame carried by this packet's
    // redundancy, and libopus fills the whole requested frame size doing it - with the maximum it
    // returned 5760 frames for a 10 ms loss (measured), so the lost packet's own length must be the
    // request here too.
    const int requestedFrames =
        (conceal || fec) ? (impl_->lastFrames > 0 ? impl_->lastFrames : kDefaultConcealFrames)
                         : kMaxFrameSamples;
    impl_->samples.resize(static_cast<std::size_t>(requestedFrames) *
                          static_cast<std::size_t>(impl_->channels));

    const int frames = opus_decode_float(impl_->decoder, conceal ? nullptr : packet,
                                         conceal ? 0 : static_cast<opus_int32>(size),
                                         impl_->samples.data(), requestedFrames, fec ? 1 : 0);
    if (frames < 0) {
        impl_->error = std::string("opus_decode_float failed: ") + opus_strerror(frames);
        impl_->samples.clear();
        impl_->frames = 0;
        return -1;
    }

    // Expose exactly the frames libopus filled, so a consumer can hand samples() straight to the
    // renderer without a second length.
    impl_->samples.resize(static_cast<std::size_t>(frames) *
                          static_cast<std::size_t>(impl_->channels));
    impl_->lastFrames = frames;
    impl_->error.clear();
    impl_->frames = frames;
    if (conceal) {
        ++impl_->lossesConcealed;
    } else {
        ++impl_->packetsDecoded;
    }
    return frames;
}

int OpusDecoder::concealLoss()
{
    return decode(nullptr, 0, false, true);
}

const std::vector<float> &OpusDecoder::samples() const
{
    return impl_->samples;
}

int OpusDecoder::frames() const
{
    return impl_->frames;
}

int OpusDecoder::sampleRate() const
{
    return impl_->sampleRate;
}

int OpusDecoder::channels() const
{
    return impl_->channels;
}

bool OpusDecoder::isInitialized() const
{
    return impl_->decoder != nullptr;
}

std::uint64_t OpusDecoder::packetsDecoded() const
{
    return impl_->packetsDecoded;
}

std::uint64_t OpusDecoder::lossesConcealed() const
{
    return impl_->lossesConcealed;
}

const std::string &OpusDecoder::error() const
{
    return impl_->error;
}

}  // namespace versus::receiver
