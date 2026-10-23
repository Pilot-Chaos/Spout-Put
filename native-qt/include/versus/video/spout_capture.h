#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "versus/video/window_capture.h"

namespace versus::video {

class GpuAlphaPacker;

// A Spout sender that stops producing fresh frames is handled in two stages:
// the capture loop re-emits the last good frame, so the encoder keeps sending a
// frozen picture instead of nothing (or zeros), and the application ends the
// live stream after a bounded stall, so a receiver does not hold an orphaned
// avatar. The two stop windows differ because the states differ:
//
//   unreadable - reads or the sender's access mutex are failing. This is a
//                wedged sender (the OBS Spout Output case: the plugin leaves
//                `_SpoutAccessMutex` held and the sender "live" while sending
//                nothing). Nothing will recover by waiting, so the window is
//                short.
//   readable   - reads succeed but the sender produces no new frame: a paused
//                game, a model load, a hung application still publishing its
//                last frame. A long avatar/model load must not end the stream,
//                so this window is longer.
//
// Neither window reacts to frame rate. A sender that drops from 60 fps to 5 fps
// still delivers a fresh frame every 200 ms, which resets the clock, so no hold
// and no stop is triggered; the stream simply runs at the sender's rate.
struct SpoutStallPolicy {
    // Re-emit the last good frame once the sender has produced nothing for this
    // long. Kept above normal frame intervals and above a slow sender's gap, so
    // a 5 fps sender is never duplicated up to the capture rate.
    std::chrono::milliseconds holdLastFrameAfter{1000};
    std::chrono::milliseconds unreadableStopAfter{10000};
    std::chrono::milliseconds readableStopAfter{30000};
    // One stall log line at onset, then at most one per interval.
    std::chrono::milliseconds logInterval{5000};
};

inline constexpr SpoutStallPolicy kDefaultSpoutStallPolicy{};

enum class SpoutStallStop {
    None,
    Unreadable,
    Readable,
};

// The application's stop decision, as a pure function so it is testable without
// a sender. `freshAge` is the time since the last fresh sender frame; `readAge`
// is the time since the last successful read (a frame copy). Unreadable wins
// because a stuck access mutex also stops fresh frames.
SpoutStallStop spoutStallStopReason(std::chrono::milliseconds freshAge,
                                    std::chrono::milliseconds readAge,
                                    const SpoutStallPolicy &policy);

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

    // Must be called before startCapture(); the capture thread takes its own
    // copy. The stop windows are read by the application through stallPolicy().
    void setStallPolicy(const SpoutStallPolicy &policy);
    SpoutStallPolicy stallPolicy() const;

    // Time since the last fresh sender frame, and time since the last successful
    // read. Equal magnitudes mean the sender is unreadable; a small read age with
    // a large fresh age means a readable stall (paused/loading sender).
    std::chrono::milliseconds freshFrameAge() const;
    std::chrono::milliseconds successfulReadAge() const;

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
