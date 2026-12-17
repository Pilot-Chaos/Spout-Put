#pragma once

#include <string>

#include <QString>

// Per-card receive settings, persisted as one DPAPI-protected JSON blob per card.
//
// The blob is encrypted because a card holds the VDO.Ninja link and its room password; the rest of
// the card's state (spout name, audio device, alpha controls) is not secret but travels with it, in
// one value that can be written or dropped atomically.
namespace versus::receiver {

struct ReceiveCardSettings {
    std::string streamId;
    std::string label;
    std::string spoutName;
    std::string audioDeviceId;
    int volume = 100;
    bool mute = false;
    // 0 means "inherit the global buffer"; the effective value is max(global, per-card) and the
    // allowed range is 0-250 ms.
    int bufferMs = 0;
    // Where the alpha split sits between the two halves of the packed frame, as a fraction: 0.5 is
    // the centre, and the shader only tolerates the narrow band the spec allows.
    double splitFraction = 0.500;
    // Straight from the shader's `limited_range` uniform: on unless a stream proves otherwise.
    bool limitedRange = true;
    double alphaGain = 1.0;
    // Normalised lift, -1.0 to 1.0.
    double alphaLift = 0.0;
    // The publisher packs SBS (2W x H) but never sends the packed-sbs-v1 announcement: the shipped
    // 0.2.82 sender is this case. Explicit and per card, because guessing from the aspect ratio would
    // halve a genuine 2:1 opaque source. Off is the safe default: an unannounced stream stays opaque.
    bool senderPacksSbs = false;
    // Nothing activates on launch unless its own toggle is on. Default off.
    bool autoStart = false;
};

class ReceiveSettings {
  public:
    // Eight cards are the working ceiling; sixteen are allowed, with a warning that each one costs a
    // process, a decoder and a Spout sender.
    static constexpr int kDefaultCardCount = 8;
    static constexpr int kMaxCardCount = 16;

    [[nodiscard]] int cardCount() const;
    void setCardCount(int count);
    [[nodiscard]] bool isAboveRecommended() const { return cardCount() > kDefaultCardCount; }
    [[nodiscard]] QString maxWarningText() const;

    // A card that was never saved, or whose blob cannot be decrypted, comes back as defaults rather
    // than throwing: a settings file from another Windows account is not an error worth a crash.
    [[nodiscard]] ReceiveCardSettings card(int index) const;
    void setCard(int index, const ReceiveCardSettings &settings);
    void clear();

    // The buffer every card shares, in milliseconds: 0 means "no global floor" and the per-card value
    // (or nothing) applies. Persisted once for the page, next to the card count. The default matches
    // the audio renderer's 30 ms playout cushion by choice; the two settings stay independent.
    [[nodiscard]] int globalBufferMs() const;
    void setGlobalBufferMs(int ms);
    static constexpr int kDefaultGlobalBufferMs = 30;

    // max(global, perCard), with 0 meaning "inherit" on either side, clamped to the 0-250 ms range.
    [[nodiscard]] static int effectiveBufferMs(int globalMs, int perCardMs);

    // The ranges the UI and the store agree on.
    static constexpr int kMaxBufferMs = 250;
    static constexpr double kMinSplitFraction = 0.40;
    static constexpr double kMaxSplitFraction = 0.60;
    static constexpr double kMinAlphaLift = -1.0;
    static constexpr double kMaxAlphaLift = 1.0;

  private:
    [[nodiscard]] static QString cardKey(int index);
};

}  // namespace versus::receiver
