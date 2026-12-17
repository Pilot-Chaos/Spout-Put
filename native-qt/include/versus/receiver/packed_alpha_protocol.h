#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>

// The packed-sbs alpha handshake.
//
// One ordinary WebRTC video track carries colour in its left half and an opacity mask in its right
// half, so any codec that decodes colour preserves transparency. The publisher announces the
// format over the existing data channel; the viewer acknowledges once it can render it. No SDP
// attribute, no second track, no signalling fallback.
//
// Two tokens, on purpose:
//
// - Spout Put emits and expects kSpoutPutPackedAlphaToken. The namespace matters twice over: a VDO.Ninja
//   browser peer treats the exact string "packed-sbs-v1" as "prepare the alpha renderer/shader", and any
//   browser-side check that anchors on the substring "packed-sbs" must not match us either. Our token
//   therefore shares no "packed" or "sbs" fragment with it - it is a different name for our layer, not a
//   variant of VDO.Ninja's.
// - kVdoPackedAlphaToken is VDO.Ninja's spelling and is still ACCEPTED on receive, both as an
//   announcement and as an acknowledgement, so a future VDO.Ninja publisher that speaks this layout is
//   not excluded. The receiver echoes whichever token arrived; a publisher that compares its own token
//   for equality would otherwise not count the acknowledgement.
//
// The capability hello is what makes the announcement safe to gate: the receiver asks for packed-sbs
// with encodePackedAlphaHello() once per data channel, and the publisher announces only to a peer that
// asked. A VDO.Ninja browser and a 0.2.82 receiver never send the hello, so neither is ever told to
// prepare an alpha renderer.
//
// Inside the v1 contract the token value is load-bearing: a peer compares it for exact equality and an
// unknown value does not grant readiness. Everything optional therefore lives inside the
// alpha_meta object, never as a new top-level field and never as a new token value, so an older
// peer that ignores unknown fields keeps working.
//
// Qt-free on purpose: the receiver process is Qt-free and this module is compiled into both the
// parent and the worker.

namespace versus::receiver {

// The token Spout Put puts on the wire for alpha_send/alpha_receive, and the value of its capability
// hello. Deliberately shares no "packed"/"sbs" fragment with VDO.Ninja's spelling, so neither an exact
// comparison nor a substring check on a VDO.Ninja client can mistake it for the token that turns on its
// alpha path.
inline constexpr const char *kSpoutPutPackedAlphaToken = "spoutput-alpha-layer-v1";

// VDO.Ninja's own spelling. Accepted on receive only - see the block comment above for why.
inline constexpr const char *kVdoPackedAlphaToken = "packed-sbs-v1";

// The receiver's capability hello value. It carries the same disjoint namespace as the announcement
// token: a peer that does not understand it ignores the message, exactly like any other unknown
// data-channel field.
inline constexpr const char *kSpoutPutPackedAlphaHelloToken = "spoutput-alpha-layer-v1";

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
    // Bumped on every announcement from the same announcer, and only then: it identifies one
    // announcement, not one configuration. Positive generations are enforced per connection; an
    // absent/zero generation is the legacy form and is accepted without replay filtering.
    int gen = 0;
};

// What a receiver may assume about an announcement.
//
// - A positive gen must be strictly greater than the last positive gen accepted on this connection.
//   A duplicate or stale positive gen is ignored: it does not replace the stored metadata and is not
//   acknowledged. A new peer/offer resets the expected generation. A missing/zero gen (legacy
//   senders such as Game Capture 0.2.68 and Spout Put 0.2.82) is accepted without that filter; once
//   a positive gen has been accepted, a zero-gen downgrade is ignored.
// - The acknowledgement echoes an accepted positive gen as top-level "alpha_gen"; legacy
//   acknowledgements omit the field and remain valid. The publisher still sends packed frames
//   without waiting for an acknowledgement, so OBS Browser Source and legacy receivers are unaffected.
// - The meta describes the configuration at the moment of the announcement and may be stale later
//   in the same connection: the publisher does not re-announce when only the encoder geometry
//   changes mid-transport. Treat alpha_meta as a hint, and take the authoritative size and codec
//   from the SDP and the decoded frames.
// - The v1 token alone is the contract: a receiver that ignores alpha_meta entirely is correct.

enum class PackedAlphaKind {
    None,
    // The receiver's capability hello: "I can take packed-sbs, announce it". Carries no mid.
    Hello,
    Send,
    Ack,
    Withdraw,
};

struct PackedAlphaMessage {
    PackedAlphaKind kind = PackedAlphaKind::None;
    std::string mid;       // the negotiated video MID this message is about (empty for Hello)
    // The token the message actually carried: our namespace or VDO.Ninja's. An acknowledgement must
    // echo it, so a VDO.Ninja publisher that compares its own spelling still counts the ack.
    std::string token;
    // Send: the announcement's meta.gen. Ack: the accepted generation echoed by the receiver; 0 when
    // the peer is legacy or omitted the field.
    int gen = 0;
    PackedAlphaMeta meta;  // Send only
};

// {"alpha_hello":"spoutput-alpha-layer-v1"} - the receiver's capability hello. Sent once per data
// channel; the publisher announces packed-sbs only to a peer that sent it.
[[nodiscard]] std::string encodePackedAlphaHello();

// {"alpha_send":"spoutput-alpha-layer-v1","alpha_mid":"<mid>","alpha_meta":{...}}
[[nodiscard]] std::string encodePackedAlphaSend(std::string_view mid, const PackedAlphaMeta &meta);

// {"alpha_receive":"<token>","alpha_mid":"<mid>"} - token defaults to Spout Put's namespace; pass the
// token of the announcement being acknowledged to keep a VDO.Ninja publisher's wording intact.
// A positive generation is echoed as top-level "alpha_gen"; gen=0 omits it for legacy peers.
[[nodiscard]] std::string encodePackedAlphaAck(
    std::string_view mid, std::string_view token = kSpoutPutPackedAlphaToken, int gen = 0);

// {"alpha_receive":"","alpha_mid":"<mid>"} — the documented withdrawal spelling. Nothing sends it
// today: the receiver has no producer and the Spout Put sender only logs it. When a peer acts on
// it, it means "stop packed video" and never authorises ordinary video on that track.
[[nodiscard]] std::string encodePackedAlphaWithdraw(std::string_view mid);

// Parses one data-channel message: a capability hello, an announcement, an acknowledgement or a
// withdrawal. Returns nullopt for anything that is not well formed, for an unknown token, and for a
// message whose alpha_mid does not equal expectedMid when one is supplied (a hello carries no mid and
// is not mid-checked). Unknown fields, at the top level and inside alpha_meta, are ignored.
[[nodiscard]] std::optional<PackedAlphaMessage> parsePackedAlpha(std::string_view text,
                                                                 std::string_view expectedMid = {});

// Owns the announcement sequence: each announce() bumps meta.gen and returns the token to send.
// The receiver enforces positive generations per connection and echoes the accepted gen in the ack;
// zero-gen legacy peers remain accepted.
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
// owns whatever protection its threading needs. A key is normally "uuid:session". The generation
// parameter is part of the map's key comparison; the current caller passes a constant, so in
// practice this is announce-once-per-key until a real per-transport generation is supplied.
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
