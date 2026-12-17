#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace versus::signaling {

struct RoomConfig {
    std::string room;
    std::string password;
    std::string streamId;
    std::string label;
    std::string salt = "vdo.ninja";
    // The caller already knows whether this link disables the password (parseReceiveUrl sets it),
    // and joinRoom must not turn that back into "encrypted" just because a password string exists.
    bool encryptionDisabled = false;
    bool broadcast = true;
};

struct PeerInfo {
    std::string uuid;
    std::string streamId;
    std::string label;
    bool isPublisher = false;
};

struct SignalOffer {
    std::string uuid;
    std::string sdp;
    std::string session;
    std::string streamId;
};

struct SignalAnswer {
    std::string uuid;
    std::string sdp;
    std::string session;
    std::string streamId;
};

struct SignalCandidate {
    std::string uuid;
    std::string candidate;
    std::string mid;
    int mlineIndex = 0;
    std::string session;
    std::string type;
};

struct ParsedSignalMessage {
    std::string uuid;
    std::string session;
    std::string streamId;
    bool hasOffer = false;
    SignalOffer offer;
    bool hasAnswer = false;
    SignalAnswer answer;
    std::vector<SignalCandidate> candidates;
    bool hasOfferRequest = false;
    bool hasIceRestartRequest = false;
    bool hasPeerCleanup = false;
    bool hasAlert = false;
    std::string alertMessage;
    bool hasListing = false;
    std::vector<PeerInfo> listing;
};

// The stream id an outbound "play" must carry: the plain id with the six hex characters that the
// service appends whenever a password is active, i.e. sha256(encodeURIComponent(password) + salt)
// truncated to six. An empty password is the service default password, not "no salt";
// encryptionDisabled is the &password=false case, which appends nothing.
[[nodiscard]] std::string viewerPlayStreamId(std::string_view plainStreamId,
                                             std::string_view password, std::string_view salt,
                                             bool encryptionDisabled = false);

// The exact "play" request. Exposed so the wire string can be asserted without a live socket.
[[nodiscard]] std::string buildPlayMessage(std::string_view playStreamId);

// The streamID an answer names: the caller's own, else the session's, else empty. Empty means the
// answer carries no streamID key at all - a viewer answering an offer has nothing of its own to name,
// and hashing an empty id fabricated a 6-hex value that identified nothing (review 02#11).
[[nodiscard]] std::string answerStreamId(std::string_view requested,
                                         std::string_view sessionStreamId);

class VdoSignaling {
  public:
    using ConnectedCallback = std::function<void()>;
    using DisconnectedCallback = std::function<void()>;
    using ErrorCallback = std::function<void(const std::string &)>;
    using AlertCallback = std::function<void(const std::string &)>;
    using OfferCallback = std::function<void(const SignalOffer &)>;
    using AnswerCallback = std::function<void(const SignalAnswer &)>;
    using CandidateCallback = std::function<void(const SignalCandidate &)>;
    using OfferRequestCallback = std::function<void(const std::string &uuid, const std::string &session, const std::string &streamId)>;
    using IceRestartRequestCallback = std::function<void(const std::string &uuid, const std::string &session, const std::string &streamId)>;
    using PeerCleanupCallback = std::function<void(const std::string &uuid, const std::string &session)>;
    using ListingCallback = std::function<void(const std::vector<PeerInfo> &)>;

    VdoSignaling();
    ~VdoSignaling();

    // Cancellation is polled while waiting; it must be safe on the caller thread. `server` is
    // mandatory: the caller that knows the link owns the default handshake host (the viewer
    // substitutes wss://wss.vdo.ninja:443 for a link with no wss=).
    bool connect(const std::string &server,
                 const std::function<bool()> &shouldCancel = {});
    void disconnect();
    bool isConnected() const;

    bool joinRoom(const RoomConfig &config);
    void leaveRoom();

    bool publish(const std::string &streamId, const std::string &label);
    void unpublish();

    // Viewer role. Additive: the publisher contract above is untouched.
    //
    // requestStream sends one "play" for the plain stream id, salted with the current password and
    // salt. Repeating it while that play id is already pending is a no-op, because a duplicate play
    // makes the service hand the publisher a second offer for the same viewer; a changed password or
    // salt changes the play id, so the repeat is not suppressed. stopStream only forgets the target:
    // the service has no "stop watching" message, so the caller closes the peer.
    bool requestStream(const std::string &plainStreamId);
    void stopStream();
    // The play id last sent, or empty. This is the salted id, not the plain one, so it can be
    // compared against what a room listing reports.
    [[nodiscard]] std::string pendingViewerStreamId() const;
    // The play id requestStream would send right now, without sending it and without needing a
    // connection. The viewer setup logs it; the tests use it to prove the salt/password wiring.
    [[nodiscard]] std::string plannedPlayStreamId(std::string_view plainStreamId) const;
    // The room id joinRoom would announce right now: the sanitized room hashed with the current
    // password and salt. Exposed so a test can prove the disabled-password handling the parser
    // applies is the same one the join uses.
    [[nodiscard]] std::string plannedRoomId() const;

    bool sendOffer(const SignalOffer &offer);
    bool sendAnswer(const SignalAnswer &answer);
    bool sendCandidate(const SignalCandidate &candidate);
    bool tryParseSignalPayload(const std::string &payload, ParsedSignalMessage &parsed) const;
    void setCandidateType(const std::string &type);

    void setPassword(const std::string &password);
    // The salt a link names, without joining a room first: the salted ids depend on it, so a viewer
    // that pasted `&salt=example.org` must set it before its first play. Setting either credential
    // forgets the pending play id, because that id was derived from the old pair.
    void setSalt(const std::string &salt);
    void disableEncryption();

    std::string getViewUrl() const;
    std::string getStreamId() const;
    std::string getRoomId() const;
    // The id VDO.Ninja will accept: trimmed, every character outside [A-Za-z0-9_] replaced by '_',
    // truncated to 64. Publish, the play request and the parser all sanitize through this one rule;
    // exposed because the UI and the share links must show and send the same id.
    static std::string sanitizeStreamId(const std::string &streamId);
    // The streamID every outbound offer/answer carries: the sanitized id, falling back to the session's
    // stream id when the message names none, then hashed with the current credentials.
    std::string wireStreamIdFor(const std::string &streamId) const;

    void onConnected(ConnectedCallback cb);
    void onDisconnected(DisconnectedCallback cb);
    void onError(ErrorCallback cb);
    void onAlert(AlertCallback cb);
    void onOffer(OfferCallback cb);
    void onAnswer(AnswerCallback cb);
    void onCandidate(CandidateCallback cb);
    void onOfferRequest(OfferRequestCallback cb);
    void onIceRestartRequest(IceRestartRequestCallback cb);
    void onPeerCleanup(PeerCleanupCallback cb);
    void onListing(ListingCallback cb);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace versus::signaling
