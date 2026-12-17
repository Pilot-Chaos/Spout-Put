#pragma once

#include "versus/app/versus_app.h"
#include "versus/audio/window_audio_capture_core.h"
#include "versus/video/camera_capture.h"
#include "versus/video/spout_capture.h"
#include "versus/video/window_capture.h"

#include <vector>

namespace versus::ui {

// Lightweight source enumerator shared by all SendTab instances and LocalControlServer
// in the GUI process. Avoids instantiating a full VersusApp (encoders, WebRTC, signaling)
// just to list windows, cameras, Spout2 senders, or audio inputs.
class SourceEnumerator : private app::ProcessMediaRuntime {
  public:
    std::vector<video::WindowInfo> listWindows() { return windowCapture_.getWindows(); }
    std::vector<video::WindowInfo> listSpoutSenders() { return spoutCapture_.getSenders(); }
    std::vector<video::WindowInfo> listCameras() { return cameraCapture_.getCameras(); }
    std::vector<audio::AudioDeviceInfo> listAudioInputDevices() { return audioCapture_.GetInputDevices(); }

  private:
    video::WindowCapture windowCapture_;
    video::SpoutCapture spoutCapture_;
    video::CameraCapture cameraCapture_;
    audio::WindowAudioCaptureCore audioCapture_;
};

}  // namespace versus::ui
