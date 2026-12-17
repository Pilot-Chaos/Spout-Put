#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// Receive-side Opus decoder (receiver Task F3).
//
// VDO.Ninja publishes Opus at 48 kHz; a browser answer can also negotiate multiopus/48000/6 or L16,
// which ReceiverWorker resolves before it gets here. This wrapper is deliberately Qt-free and owns
// nothing but libopus state, so the worker (which has no Qt on PATH) and the unit test share it.
//
// It is the mirror of versus::audio::OpusEncoder: one decoder per stream, RTP payloads in,
// interleaved float frames out, ready for versus::receiver::AudioRenderer. VDO.Ninja publishes stereo
// 48 kHz Opus, so that is the documented default; mono, and the other Opus rates, are accepted because
// they cost nothing and the SDP decides.
namespace versus::receiver {

class OpusDecoder {
  public:
    // The longest Opus frame is 120 ms (5760 frames at 48 kHz). Output buffers are sized once.
    static constexpr int kMaxFrameSamples = 5760;

    OpusDecoder();
    ~OpusDecoder();

    OpusDecoder(const OpusDecoder &) = delete;
    OpusDecoder &operator=(const OpusDecoder &) = delete;

    // 48000/2 is the VDO.Ninja case. Returns false and sets error() for an unsupported rate
    // (only 8000, 12000, 16000, 24000 and 48000 are legal) or channel count (1 or 2), and when
    // libopus itself refuses the configuration. A failed call leaves the object uninitialized;
    // initialize() after shutdown() is supported.
    bool initialize(int sampleRate = 48000, int channels = 2);
    void shutdown();

    // Decodes one Opus packet. `fec` asks libopus to recover the previous frame from in-band FEC
    // carried by this packet (use it on the packet after a loss). `lost` (or a null/empty packet)
    // requests packet-loss concealment for one missing frame instead of a decode.
    // Returns the number of frames decoded, or -1 with error() set. Frames are written to samples().
    int decode(const std::uint8_t *packet, std::size_t size, bool fec = false, bool lost = false);

    // Packet-loss concealment for exactly one missing frame; the same path as decode(nullptr, 0, false, true).
    int concealLoss();

    // Interleaved float frames from the last successful call: frames() * channels() values.
    [[nodiscard]] const std::vector<float> &samples() const;
    [[nodiscard]] int frames() const;
    [[nodiscard]] int sampleRate() const;
    [[nodiscard]] int channels() const;
    [[nodiscard]] bool isInitialized() const;
    [[nodiscard]] std::uint64_t packetsDecoded() const;
    [[nodiscard]] std::uint64_t lossesConcealed() const;
    // Empty after a successful call; a named reason after a rejected configuration or a decode
    // failure. Never a bare libopus code, so a log line can carry it straight to the user.
    [[nodiscard]] const std::string &error() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace versus::receiver
