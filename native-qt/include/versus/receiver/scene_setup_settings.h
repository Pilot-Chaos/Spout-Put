#pragma once

#include "versus/receiver/scene_setup_client.h"

namespace versus::receiver {

// Persists Scene Setup settings under sceneSetup/* in the app's QSettings store.
// OBS custom password and Streamlabs API token travel together in one DPAPI-protected blob
// (same helper ReceiveSettings uses), never plaintext on disk.
class SceneSetupSettings {
  public:
    [[nodiscard]] SceneSetupConfig load() const;
    void save(const SceneSetupConfig &config) const;
    void clear() const;
};

}  // namespace versus::receiver
