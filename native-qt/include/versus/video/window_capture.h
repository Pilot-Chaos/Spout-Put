#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <QPixmap>

// The GPU handle a frame can carry instead of host bytes. Forward-declared
// rather than included: every capture backend includes this header, and none of
// them needs the D3D11 SDK. The shared_ptr's deleter is built wherever the type
// is complete (spout_capture.cpp), so no translation unit here has to be.
struct ID3D11Texture2D;

namespace versus::video {

class GpuAlphaPacker;
class WindowCaptureTestAccess;

struct WindowInfo {
    std::string id;
    std::string name;
    std::string executableName;
    uint32_t processId = 0;
    int width = 0;
    int height = 0;
};

const WindowInfo *findBestWindowMatch(const std::vector<WindowInfo> &windows, const std::string &filter);

struct CapturedFrame {
    std::vector<uint8_t> data;
    int width = 0;
    int height = 0;
    int stride = 0;
    int64_t timestamp = 0;
    // True when `timestamp` is a real stamp sharing std::chrono::steady_clock's
    // epoch, which is what makes `now - timestamp` a duration rather than an
    // epoch difference. Spout is steady (steadyTimestamp100ns) - true. WGC's
    // SystemRelativeTime and desktop duplication's LastPresentTime are both QPC
    // times, and MSVC's steady_clock is a QPC wrapper with no epoch adjustment -
    // true for a real stamp. Camera carries the Media Foundation sample
    // presentation time - false, except on the fallback that substitutes steady
    // time. A ZERO stamp is never true: desktop duplication reports zero when
    // only the pointer moved, and zero is not a time. Each backend sets this
    // explicitly for its own source; a consumer that sees false must leave the
    // age unset rather than report a plausible wrong number.
    bool timestampIsSteadyClock = false;
    // Steady-clock 100 ns stamp taken where the capture callback is entered.
    // `timestamp` is the publication time of the image and can predate the
    // callback by an arbitrary amount (a WGC compositor stamp is the extreme
    // case), so the callback-to-consume lag needs its own origin.
    int64_t captureEntryTimestamp = 0;
    enum class Format { BGRA, NV12, I420, Gray } format = Format::BGRA;
    // The frame's pixels on the packer's own device, when the capture source had
    // them there: `data` is then empty and this is the only copy. Set by the
    // Spout receiver's GPU route, read by the GPU packer, and it must be read
    // back with GpuAlphaPacker::readbackBgra() by any consumer that needs host
    // bytes (the alpha classifier while the convention is undecided, and the LQ
    // H.264 encoder, which is handed this frame without the pack).
    //
    // A shared_ptr and not a raw pointer: the receiver drops and reopens the
    // sender's shared texture whenever the sender changes, and this object is
    // value-copied through the frame queue, so a borrowed pointer would dangle.
    std::shared_ptr<ID3D11Texture2D> texture;
};

namespace detail {

class CaptureFramePacer {
  public:
    explicit CaptureFramePacer(int targetFps = 0);

    void reset(int targetFps);
    bool shouldAdmit(std::chrono::steady_clock::time_point now);

  private:
    std::chrono::steady_clock::duration interval_{};
    std::chrono::steady_clock::time_point lastRefill_{};
    double credits_ = 2.0;
    bool scheduled_ = false;
};

bool frameAdmissionAllowed(const std::function<bool()> &admissionCallback);

}  // namespace detail

class WindowCapture {
  public:
    using FrameCallback = std::function<void(CapturedFrame)>;
    using FrameAdmissionCallback = std::function<bool()>;
    using TextureRoutePredicate = std::function<bool()>;

    WindowCapture();
    ~WindowCapture();

    std::vector<WindowInfo> getWindows();
    WindowInfo *findWindowByName(const std::string &partialName);

    bool startCapture(const std::string &windowId,
                      int width,
                      int height,
                      int fps,
                      bool preserveAlpha = false);
    void stopCapture();
    bool isCapturing() const;
    bool isTargetMinimized() const;
    bool isTargetClosed() const;
    std::string lastError() const;
    bool usingCompatibilityCapture() const;
    void setFrameRate(int fps);

    void setFrameCallback(FrameCallback cb);
    void setFrameAdmissionCallback(FrameAdmissionCallback cb);
    // Shares `packer`'s D3D11 device so WGC / Desktop Duplication frames stay on
    // the GPU with zero staging readback or per-frame host allocations while
    // `useTextureRoute()` returns true. Must be called before startCapture();
    // `packer` must outlive WindowCapture (or be cleared before destruction).
    void setGpuPacker(GpuAlphaPacker *packer, TextureRoutePredicate useTextureRoute = {});
    uint64_t framesSkippedBeforeReadback() const;

    // Capture a static thumbnail of a window (does not require active capture)
    static QPixmap captureWindowThumbnail(const std::string &windowId, int maxWidth = 120, int maxHeight = 68);

  private:
    friend class WindowCaptureTestAccess;
    bool startCompatibilityCaptureForTesting(const std::string &windowId, int fps);

    struct Impl;
    std::unique_ptr<Impl> impl_;
    FrameCallback frameCallback_;
    FrameAdmissionCallback frameAdmissionCallback_;
    std::atomic<bool> capturing_{false};
};

}  // namespace versus::video
