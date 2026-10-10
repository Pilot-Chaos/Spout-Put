#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "versus/video/window_capture.h"

namespace versus::video {

class GpuAlphaPacker;

class SpoutCapture {
  public:
    using FrameCallback = std::function<void(CapturedFrame)>;

    SpoutCapture();
    ~SpoutCapture();

    std::vector<WindowInfo> getSenders();

    bool startCapture(const std::string &senderName, int width, int height, int fps);
    void stopCapture();
    bool isCapturing() const;
    void setFrameRate(int fps);

    void setFrameCallback(FrameCallback cb);

    // Receive through `packer`'s own D3D11 device, so a sender frame can be
    // taken as a GPU texture (CapturedFrame::texture) with no host round trip:
    // the sender's shared texture is copied GPU to GPU into a texture this
    // receiver owns, while the sender's access mutex is held.
    //
    // `textureRouteAllowed` is asked once per frame, on the capture thread, and
    // the texture route is taken only while it returns true. It exists because
    // that route publishes no host bytes: it is correct only while every
    // consumer of the frame can read the texture, which is the packed path. When
    // it returns false the same capture receives with ReceiveImage into
    // `frame.data`, the route every build before this one used.
    //
    // Call before startCapture(). The packer must outlive this capture, which
    // takes its contextMutex() and creates textures on its device. `packer` may
    // be null, which disables the texture route for good.
    void setGpuPacker(GpuAlphaPacker *packer, std::function<bool()> textureRouteAllowed);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    FrameCallback frameCallback_;
    std::atomic<bool> capturing_{false};
};

}  // namespace versus::video
