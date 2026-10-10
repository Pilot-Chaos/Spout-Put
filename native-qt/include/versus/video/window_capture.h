#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <QPixmap>

namespace versus::video {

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
};

namespace detail {

class CaptureFramePacer {
  public:
    explicit CaptureFramePacer(int targetFps = 0);

    void reset(int targetFps);
    bool shouldAdmit(std::chrono::steady_clock::time_point now);

  private:
    std::chrono::steady_clock::duration interval_{};
    std::chrono::steady_clock::time_point nextDue_{};
    bool scheduled_ = false;
};

bool frameAdmissionAllowed(const std::function<bool()> &admissionCallback);

}  // namespace detail

class WindowCapture {
  public:
    using FrameCallback = std::function<void(CapturedFrame)>;
    using FrameAdmissionCallback = std::function<bool()>;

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
    void setFrameRate(int fps);

    void setFrameCallback(FrameCallback cb);
    void setFrameAdmissionCallback(FrameAdmissionCallback cb);
    uint64_t framesSkippedBeforeReadback() const;

    // Capture a static thumbnail of a window (does not require active capture)
    static QPixmap captureWindowThumbnail(const std::string &windowId, int maxWidth = 120, int maxHeight = 68);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    FrameCallback frameCallback_;
    FrameAdmissionCallback frameAdmissionCallback_;
    std::atomic<bool> capturing_{false};
};

}  // namespace versus::video
