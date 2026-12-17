#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "versus/video/window_capture.h"

namespace versus::video {

class GpuAlphaPacker;

class CameraCapture {
  public:
    using FrameCallback = std::function<void(CapturedFrame)>;
    using TextureRoutePredicate = std::function<bool()>;

    CameraCapture();
    ~CameraCapture();

    std::vector<WindowInfo> getCameras();

    bool startCapture(const std::string &deviceId, int width, int height, int fps);
    void stopCapture();
    bool isCapturing() const;
    double activeFps() const;
    std::string lastError() const;

    void setFrameCallback(FrameCallback cb);
    // Shares `packer`'s D3D11 device via MF_SOURCE_READER_D3D_MANAGER and
    // prefers native NV12 output so hardware-decoded frames stay on GPU and
    // software camera samples upload directly into pooled NV12 textures with
    // zero per-frame host allocations.
    void setGpuPacker(GpuAlphaPacker *packer, TextureRoutePredicate useTextureRoute = {});

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    FrameCallback frameCallback_;
};

}  // namespace versus::video
