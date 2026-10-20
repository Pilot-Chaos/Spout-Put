#pragma once

#include <cstddef>
#include <string>

namespace versus::app {

// VDO.Ninja viewers routinely send resolution hints while establishing a
// receive-only view. They must never mutate the shared publisher, but replying
// with a control rejection makes hosted VDO.Ninja show a misleading director
// error. Explicit control surfaces still receive authorization feedback.
inline bool shouldReportUnauthorizedResolutionControl(
    bool roomDirector,
    bool suppliedControlToken) {
    return roomDirector || suppliedControlToken;
}

// Compare without an early exit so a wrong token cannot be recovered from the
// number of compared bytes. Length equality is still observable, which is
// acceptable: the token length is not the secret.
inline bool constantTimeEquals(const std::string &lhs, const std::string &rhs) {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    unsigned char difference = 0;
    for (std::size_t index = 0; index < lhs.size(); ++index) {
        difference |= static_cast<unsigned char>(lhs[index] ^ rhs[index]);
    }
    return difference == 0;
}

// Shared control is authorized by the configured token and by nothing else. The
// VDO.Ninja director flag arrives over the peer's own data channel, so a peer
// controls it: asserting it must never grant control. An empty configured token
// therefore denies rather than allows, so no public value (a stream id, which
// every viewer knows) can stand in for a secret.
inline bool isRemoteControlAuthorized(bool remoteControlEnabled,
                                      const std::string &suppliedToken,
                                      const std::string &configuredToken) {
    if (!remoteControlEnabled || configuredToken.empty()) {
        return false;
    }
    return constantTimeEquals(suppliedToken, configuredToken);
}

}  // namespace versus::app
