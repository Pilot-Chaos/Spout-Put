#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>

// The packed-sbs-v1 alpha handshake.
//
// One ordinary WebRTC video track carries colour in its left half and an opacity mask in its right
// half, so any codec that decodes colour preserves transparency. The publisher announces the
// format over the existing data channel; the viewer acknowledges once it can render it. No SDP
// attribute, no second track, no signalling fallback.
//
// The token value is load-bearing: a peer compares "packed-sbs-v1" for exact equality and an
// unknown value does not grant readiness. Everything optional therefore lives inside the
// alpha_meta object, never as a new top-level field and never as a new token value, so an older
// peer that ignores unknown fields keeps working.
//
// Qt-free on purpose: the receiver process is Qt-free and this module is compiled into both the
// parent and the worker.

namespace versus::receiver {

// Optional, forward-compatible detail. Every member is advisory: a peer that does not understand
// one ignores it, and a peer that receives none at all still has the v1 contract.
//
// Wire shape — this is the one normative spelling, flat, matching the plan and the encoder. The
// emitted alpha_meta object uses exactly these member names:
//
//   "v", "layout", "mask", "alpha", "zero", "carrier",
//   "displayW", "displayH", "packedW", "packedH", "fps",
//   "codec", "srcApp", "srcVersion", "bufferHintMs", "gen"
//
// "v" and "gen" are always present. Every other member is omitted when it is unset (an empty
// string or a zero integer), so a peer can rely on "absent" meaning "not stated" instead of
// guessing whether zero is a real dimension. A receiver must not invent nested objects such as
// display/packed: this flat list is the whole contract.
struct PackedAlphaMeta {
    int v = 1;
    std::string layout;    // "sbs-h": colour left, mask right
    std::string mask;      // "lum": mask is a neutral grayscale copy of alpha
    std::string alpha;     // "straight": the colour half is unassociated
    std::string zero;      // "black": a fully transparent pixel has black colour
    std::string carrier;   // "2w": the coded frame is twice the display width
    int displayW = 0;
    int displayH = 0;
    int packedW = 0;
    int packedH = 0;
    int fps = 0;
    std::string codec;
    std::string srcApp;
    std::string srcVersion;
    int bufferHintMs = 0;
    // Bumped on every announcement, and only then: it identifies one announcement, not one
    // configuration. A viewer must not reuse an acknowledgement across generations, which is what
    // makes a replacement transport safe.
    int gen = 0;
};

// What a receiver may assume about an announcement.
//
// - gen identifies the announcement. A new connection produces a new announcement with a higher
//   gen; an acknowledgement naming an old gen, or an old alpha_mid, grants nothing.
// - The meta describes the configuration at the moment of the announcement and may be stale later
//   in the same connection: the publisher does not re-announce when only the encoder geometry
//   changes mid-transport. Treat alpha_meta as a hint, and take the authoritative size and codec
//   from the SDP and the decoded frames.
// - The v1 token alone is the contract: a receiver that ignores alpha_meta entirely is correct.

enum class PackedAlphaKind {
    None,
    Send,
    Ack,
    Withdraw,
};

struct PackedAlphaMessage {
    PackedAlphaKind kind = PackedAlphaKind::None;
    std::string mid;       // the negotiated video MID this message is about
    PackedAlphaMeta meta;  // Send only
};

// {"alpha_send":"packed-sbs-v1","alpha_mid":"<mid>","alpha_meta":{...}}
[[nodiscard]] std::string encodePackedAlphaSend(std::string_view mid, const PackedAlphaMeta &meta);

// {"alpha_receive":"packed-sbs-v1","alpha_mid":"<mid>"}
[[nodiscard]] std::string encodePackedAlphaAck(std::string_view mid);

// {"alpha_receive":"","alpha_mid":"<mid>"} — preparation failed or the renderer is going away.
// This stops packed video; it never authorises ordinary video on that track.
[[nodiscard]] std::string encodePackedAlphaWithdraw(std::string_view mid);

// Parses one data-channel message. Returns nullopt for anything that is not a well-formed
// announcement or acknowledgement, and for a message whose alpha_mid does not equal expectedMid
// when one is supplied. Unknown fields, at the top level and inside alpha_meta, are ignored.
[[nodiscard]] std::optional<PackedAlphaMessage> parsePackedAlpha(std::string_view text,
                                                                 std::string_view expectedMid = {});

// Owns the announcement sequence: each announce() bumps meta.gen so a receiver can tell a fresh
// announcement from a replayed one, and returns the token to send.
class PackedAlphaAnnouncer {
  public:
    void setMeta(const PackedAlphaMeta &meta);
    [[nodiscard]] const PackedAlphaMeta &meta() const;
    [[nodiscard]] std::string announce(std::string_view mid);
    [[nodiscard]] int generation() const;

  private:
    PackedAlphaMeta meta_;
    // The announcement counter is not part of the metadata: the app rebuilds the metadata for every
    // announce, so keeping gen inside it would reset the counter to whatever the caller's fresh
    // struct carried and every retry would look like generation 1.
    int generation_ = 0;
};

// Pure bookkeeping for "announce once per connection", with no sockets, locks or Qt: the caller
// owns whatever protection its threading needs. A key is normally "uuid:session" and the generation
// is the transport generation the announcement belongs to.
class PackedAlphaAnnounceTracker {
  public:
    // True when this key has not announced this generation yet.
    [[nodiscard]] bool shouldAnnounce(const std::string &key, std::uint64_t generation) const;
    void markAnnounced(const std::string &key, std::uint64_t generation);
    // Forget a key: on channel close, on peer removal, and after a failed send so the next open or
    // retry can announce again.
    void forget(const std::string &key);
    [[nodiscard]] std::size_t trackedCount() const;

  private:
    std::map<std::string, std::uint64_t> announced_;
};

// The negotiated video MID of the first m=video section in an SDP, or nullopt when the SDP has no
// video section or that section carries no a=mid. The publisher announces exactly this string, and
// a receiver compares its own against it, so neither may derive it from a track id.
[[nodiscard]] std::optional<std::string> findVideoMid(std::string_view sdp);

}  // namespace versus::receiver
