#include "versus/video/camera_capture.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <future>
#include <limits>
#include <mutex>
#include <sstream>
#include <thread>
#include <utility>

#include <spdlog/spdlog.h>

#ifdef _WIN32
#include "versus/video/com_apartment.h"
#include "versus/video/gpu_alpha_packer.h"
#include <windows.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mfreadwrite.h>
#include <wrl/client.h>
#include <wrl/implements.h>
#endif

namespace versus::video {

#ifdef _WIN32

namespace {

using Microsoft::WRL::ComPtr;

std::string hresultText(HRESULT hr) {
    std::ostringstream stream;
    stream << "0x" << std::hex << std::uppercase << static_cast<uint32_t>(hr);
    return stream.str();
}

bool isLikelyCameraBusyError(HRESULT hr) {
    return hr == MF_E_HW_MFT_FAILED_START_STREAMING ||
           hr == MF_E_VIDEO_RECORDING_DEVICE_PREEMPTED ||
           hr == MF_E_VIDEO_DEVICE_LOCKED ||
           hr == HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION) ||
           hr == HRESULT_FROM_WIN32(ERROR_BUSY);
}

std::string cameraReadError(HRESULT hr, bool starting) {
    const std::string code = hresultText(hr);
    if (isLikelyCameraBusyError(hr)) {
        return (starting
                    ? "Could not start the selected camera"
                    : "Camera capture stopped") +
            std::string(" (") + code +
            "). The camera may already be in use by another app. Close the other app or choose a different camera, then try again.";
    }
    return (starting
                ? "Could not get a first frame from the selected camera"
                : "Camera frame capture failed") +
        std::string(" (") + code +
        "). Check that the camera is connected, allowed in Windows privacy settings, and not in use by another app.";
}

std::string wideToUtf8(const wchar_t *value) {
    if (!value || !*value) {
        return {};
    }
    const int required = WideCharToMultiByte(CP_UTF8, 0, value, -1, nullptr, 0, nullptr, nullptr);
    if (required <= 1) {
        return {};
    }
    std::string result(static_cast<size_t>(required), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value, -1, result.data(), required, nullptr, nullptr);
    result.resize(static_cast<size_t>(required - 1));
    return result;
}

std::wstring utf8ToWide(const std::string &value) {
    if (value.empty()) {
        return {};
    }
    const int required = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (required <= 0) {
        return {};
    }
    std::wstring result(static_cast<size_t>(required), L'\0');
    MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), result.data(), required);
    return result;
}

class ScopedMediaFoundation {
  public:
    ScopedMediaFoundation() {
        static const HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
        result_ = hr;
        started_ = SUCCEEDED(hr);
    }

    ~ScopedMediaFoundation() = default;  // never MFShutdown: the process owns the runtime

    bool started() const { return started_; }
    HRESULT result() const { return result_; }

  private:
    bool started_ = false;
    HRESULT result_ = E_FAIL;
};

struct NativeMediaTypeChoice {
    ComPtr<IMFMediaType> type;
    GUID subtype = GUID_NULL;
    UINT32 width = 0;
    UINT32 height = 0;
    UINT32 fpsNumerator = 0;
    UINT32 fpsDenominator = 1;
    int64_t score = std::numeric_limits<int64_t>::max();
};

struct SourceReaderSampleEvent {
    HRESULT status = E_FAIL;
    DWORD streamIndex = 0;
    DWORD flags = 0;
    LONGLONG timestamp = 0;
    ComPtr<IMFSample> sample;
};

enum class SourceReaderWaitResult {
    Sample,
    Timeout,
    Cancelled
};

class SourceReaderCallback final
    : public Microsoft::WRL::RuntimeClass<
          Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
          IMFSourceReaderCallback> {
  public:
    STDMETHODIMP OnReadSample(HRESULT status,
                              DWORD streamIndex,
                              DWORD flags,
                              LONGLONG timestamp,
                              IMFSample *sample) override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (cancelled_) {
                return S_OK;
            }
            SourceReaderSampleEvent event;
            event.status = status;
            event.streamIndex = streamIndex;
            event.flags = flags;
            event.timestamp = timestamp;
            event.sample = sample;
            events_.push_back(std::move(event));
        }
        condition_.notify_all();
        return S_OK;
    }

    STDMETHODIMP OnEvent(DWORD, IMFMediaEvent *) override {
        return S_OK;
    }

    STDMETHODIMP OnFlush(DWORD) override {
        condition_.notify_all();
        return S_OK;
    }

    SourceReaderWaitResult waitForSample(SourceReaderSampleEvent &event,
                                         std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (!condition_.wait_for(lock, timeout, [this]() {
                return cancelled_ || !events_.empty();
            })) {
            return SourceReaderWaitResult::Timeout;
        }
        if (cancelled_) {
            return SourceReaderWaitResult::Cancelled;
        }
        event = std::move(events_.front());
        events_.pop_front();
        return SourceReaderWaitResult::Sample;
    }

    void cancel() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            cancelled_ = true;
            events_.clear();
        }
        condition_.notify_all();
    }

  private:
    std::mutex mutex_;
    std::condition_variable condition_;
    std::deque<SourceReaderSampleEvent> events_;
    bool cancelled_ = false;
};

int subtypePenalty(const GUID &subtype, bool preferNv12) {
    if (preferNv12) {
        if (IsEqualGUID(subtype, MFVideoFormat_NV12)) {
            return 0;
        }
        if (IsEqualGUID(subtype, MFVideoFormat_YUY2) ||
            IsEqualGUID(subtype, MFVideoFormat_UYVY)) {
            return 10;
        }
        if (IsEqualGUID(subtype, MFVideoFormat_MJPG)) {
            return 15;
        }
        if (IsEqualGUID(subtype, MFVideoFormat_RGB32) ||
            IsEqualGUID(subtype, MFVideoFormat_ARGB32)) {
            return 20;
        }
        if (IsEqualGUID(subtype, MFVideoFormat_I420) ||
            IsEqualGUID(subtype, MFVideoFormat_IYUV) ||
            IsEqualGUID(subtype, MFVideoFormat_YV12)) {
            return 30;
        }
        return 100;
    }
    if (IsEqualGUID(subtype, MFVideoFormat_RGB32) ||
        IsEqualGUID(subtype, MFVideoFormat_ARGB32)) {
        return 0;
    }
    if (IsEqualGUID(subtype, MFVideoFormat_NV12)) {
        return 10;
    }
    if (IsEqualGUID(subtype, MFVideoFormat_YUY2) ||
        IsEqualGUID(subtype, MFVideoFormat_UYVY)) {
        return 20;
    }
    if (IsEqualGUID(subtype, MFVideoFormat_MJPG)) {
        return 30;
    }
    if (IsEqualGUID(subtype, MFVideoFormat_I420) ||
        IsEqualGUID(subtype, MFVideoFormat_IYUV) ||
        IsEqualGUID(subtype, MFVideoFormat_YV12)) {
        return 40;
    }
    return 100;
}

int64_t mediaTypeScore(UINT32 width,
                       UINT32 height,
                       UINT32 fpsNumerator,
                       UINT32 fpsDenominator,
                       int requestedWidth,
                       int requestedHeight,
                       int requestedFps,
                       const GUID &subtype,
                       bool preferNv12) {
    const int safeWidth = std::max(1, requestedWidth);
    const int safeHeight = std::max(1, requestedHeight);
    const double actualFps = fpsDenominator > 0
        ? static_cast<double>(fpsNumerator) / static_cast<double>(fpsDenominator)
        : 0.0;
    const double targetFps = static_cast<double>(std::max(1, requestedFps));

    const int64_t widthDelta = std::llabs(static_cast<int64_t>(width) - safeWidth);
    const int64_t heightDelta = std::llabs(static_cast<int64_t>(height) - safeHeight);
    const double requestedAspect = static_cast<double>(safeWidth) / static_cast<double>(safeHeight);
    const double actualAspect = height > 0
        ? static_cast<double>(width) / static_cast<double>(height)
        : requestedAspect;
    const int64_t aspectPenalty = static_cast<int64_t>(
        std::llround(std::abs(actualAspect - requestedAspect) * 2000.0));
    const int64_t fpsPenalty = static_cast<int64_t>(
        std::llround(std::abs(actualFps - targetFps) * 40.0));
    const int64_t belowTargetFpsPenalty = actualFps + 0.5 < targetFps
        ? static_cast<int64_t>(std::llround((targetFps - actualFps) * 20.0))
        : 0;

    return (widthDelta * 3) +
           (heightDelta * 3) +
           aspectPenalty +
           fpsPenalty +
           belowTargetFpsPenalty +
           subtypePenalty(subtype, preferNv12);
}

std::vector<NativeMediaTypeChoice> enumerateNativeTypes(IMFSourceReader *reader,
                                                         int requestedWidth,
                                                         int requestedHeight,
                                                         int requestedFps,
                                                         bool preferNv12) {
    std::vector<NativeMediaTypeChoice> choices;
    if (!reader) {
        return choices;
    }

    for (DWORD index = 0;; ++index) {
        ComPtr<IMFMediaType> type;
        const HRESULT hr = reader->GetNativeMediaType(
            MF_SOURCE_READER_FIRST_VIDEO_STREAM, index, type.GetAddressOf());
        if (hr == MF_E_NO_MORE_TYPES) {
            break;
        }
        if (FAILED(hr) || !type) {
            continue;
        }

        GUID majorType = GUID_NULL;
        GUID subtype = GUID_NULL;
        UINT32 width = 0;
        UINT32 height = 0;
        UINT32 fpsNumerator = 0;
        UINT32 fpsDenominator = 1;
        if (FAILED(type->GetGUID(MF_MT_MAJOR_TYPE, &majorType)) ||
            !IsEqualGUID(majorType, MFMediaType_Video) ||
            FAILED(type->GetGUID(MF_MT_SUBTYPE, &subtype)) ||
            FAILED(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &width, &height)) ||
            width == 0 ||
            height == 0) {
            continue;
        }
        if (FAILED(MFGetAttributeRatio(
                type.Get(), MF_MT_FRAME_RATE, &fpsNumerator, &fpsDenominator)) ||
            fpsNumerator == 0 ||
            fpsDenominator == 0) {
            fpsNumerator = 30;
            fpsDenominator = 1;
        }

        NativeMediaTypeChoice choice;
        choice.type = type;
        choice.subtype = subtype;
        choice.width = width;
        choice.height = height;
        choice.fpsNumerator = fpsNumerator;
        choice.fpsDenominator = fpsDenominator;
        choice.score = mediaTypeScore(
            width,
            height,
            fpsNumerator,
            fpsDenominator,
            requestedWidth,
            requestedHeight,
            requestedFps,
            subtype,
            preferNv12);
        choices.push_back(std::move(choice));
    }

    std::stable_sort(choices.begin(), choices.end(), [](const auto &left, const auto &right) {
        return left.score < right.score;
    });
    return choices;
}

HRESULT configureOutputSubtype(IMFSourceReader *reader,
                               const NativeMediaTypeChoice &choice,
                               const GUID &targetSubtype,
                               ComPtr<IMFMediaType> &actualOutputType) {
    if (!reader || !choice.type) {
        return E_INVALIDARG;
    }

    HRESULT hr = reader->SetCurrentMediaType(
        MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, choice.type.Get());
    if (FAILED(hr)) {
        return hr;
    }

    ComPtr<IMFMediaType> outputType;
    hr = MFCreateMediaType(outputType.GetAddressOf());
    if (FAILED(hr)) {
        return hr;
    }
    const bool isRgb32 = IsEqualGUID(targetSubtype, MFVideoFormat_RGB32);
    if (FAILED(hr = outputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) ||
        FAILED(hr = outputType->SetGUID(MF_MT_SUBTYPE, targetSubtype)) ||
        FAILED(hr = MFSetAttributeSize(
            outputType.Get(), MF_MT_FRAME_SIZE, choice.width, choice.height)) ||
        FAILED(hr = MFSetAttributeRatio(
            outputType.Get(),
            MF_MT_FRAME_RATE,
            choice.fpsNumerator,
            choice.fpsDenominator)) ||
        FAILED(hr = MFSetAttributeRatio(
            outputType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1)) ||
        FAILED(hr = outputType->SetUINT32(
            MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive)) ||
        FAILED(hr = outputType->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE)) ||
        FAILED(hr = outputType->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE))) {
        return hr;
    }
    if (isRgb32) {
        if (FAILED(hr = outputType->SetUINT32(
                MF_MT_DEFAULT_STRIDE, static_cast<UINT32>(choice.width * 4)))) {
            return hr;
        }
    }

    hr = reader->SetCurrentMediaType(
        MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, outputType.Get());
    if (FAILED(hr)) {
        return hr;
    }

    actualOutputType.Reset();
    return reader->GetCurrentMediaType(
        MF_SOURCE_READER_FIRST_VIDEO_STREAM, actualOutputType.GetAddressOf());
}

int64_t steadyTimestamp100ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
               .count() /
           100;
}

}  // namespace

class CameraCapture::Impl {
  public:
    ~Impl() {
        stopCapture();
    }

    std::vector<WindowInfo> enumerateCameras() {
        std::vector<WindowInfo> cameras;
        ScopedComApartment apartment;
        if (!apartment.usable()) {
            setLastError("COM initialization failed (" + hresultText(apartment.result()) + ")");
            return cameras;
        }
        ScopedMediaFoundation mediaFoundation;
        if (!mediaFoundation.started()) {
            setLastError("Media Foundation startup failed (" +
                         hresultText(mediaFoundation.result()) + ")");
            return cameras;
        }

        ComPtr<IMFAttributes> attributes;
        HRESULT hr = MFCreateAttributes(attributes.GetAddressOf(), 1);
        if (SUCCEEDED(hr)) {
            hr = attributes->SetGUID(
                MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
        }
        if (FAILED(hr)) {
            setLastError("Camera enumeration setup failed (" + hresultText(hr) + ")");
            return cameras;
        }

        IMFActivate **devices = nullptr;
        UINT32 deviceCount = 0;
        hr = MFEnumDeviceSources(attributes.Get(), &devices, &deviceCount);
        if (FAILED(hr)) {
            setLastError("Camera enumeration failed (" + hresultText(hr) + ")");
            return cameras;
        }

        cameras.reserve(deviceCount);
        for (UINT32 index = 0; index < deviceCount; ++index) {
            IMFActivate *device = devices[index];
            if (!device) {
                continue;
            }

            wchar_t *friendlyName = nullptr;
            wchar_t *symbolicLink = nullptr;
            UINT32 friendlyNameLength = 0;
            UINT32 symbolicLinkLength = 0;
            const HRESULT nameHr = device->GetAllocatedString(
                MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME,
                &friendlyName,
                &friendlyNameLength);
            const HRESULT linkHr = device->GetAllocatedString(
                MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
                &symbolicLink,
                &symbolicLinkLength);

            if (SUCCEEDED(nameHr) && SUCCEEDED(linkHr) && symbolicLink && *symbolicLink) {
                WindowInfo info;
                info.id = wideToUtf8(symbolicLink);
                info.name = wideToUtf8(friendlyName);
                if (info.name.empty()) {
                    info.name = "Camera";
                }
                info.executableName = "Video input device";
                cameras.push_back(std::move(info));
            }

            CoTaskMemFree(friendlyName);
            CoTaskMemFree(symbolicLink);
        }

        for (UINT32 index = 0; index < deviceCount; ++index) {
            if (devices[index]) {
                devices[index]->Release();
            }
        }
        CoTaskMemFree(devices);

        std::stable_sort(cameras.begin(), cameras.end(), [](const auto &left, const auto &right) {
            return left.name < right.name;
        });
        setLastError({});
        return cameras;
    }

    bool startCapture(const std::string &deviceId,
                      int requestedWidth,
                      int requestedHeight,
                      int requestedFps,
                      FrameCallback callback) {
        stopCapture();
        if (deviceId.empty()) {
            setLastError("No camera was selected");
            return false;
        }

        std::promise<bool> initializedPromise;
        auto initializedFuture = initializedPromise.get_future();
        captureThread_ = std::thread(
            [this,
             deviceId,
             requestedWidth,
             requestedHeight,
             requestedFps,
             callback = std::move(callback),
             initializedPromise = std::move(initializedPromise)]() mutable {
                captureLoop(
                    deviceId,
                    requestedWidth,
                    requestedHeight,
                    requestedFps,
                    std::move(callback),
                    std::move(initializedPromise));
            });

        constexpr auto kInitializationTimeout = std::chrono::seconds(10);
        if (initializedFuture.wait_for(kInitializationTimeout) != std::future_status::ready) {
            setLastError(
                "Camera startup did not complete within 10 seconds. The source may be inactive, disconnected, or blocked by its driver. Start the camera source or choose a different camera, then try again.");
            stopCapture();
            return false;
        }

        bool initialized = false;
        try {
            initialized = initializedFuture.get();
        } catch (const std::future_error &error) {
            setLastError(
                std::string("Camera startup did not complete: ") + error.what());
        }
        if (!initialized && captureThread_.joinable()) {
            captureThread_.join();
        }
        return initialized;
    }

    void stopCapture() {
        capturing_.store(false, std::memory_order_release);

        ComPtr<SourceReaderCallback> callback;
        {
            std::lock_guard<std::mutex> lock(activeSourceMutex_);
            callback = activeCallback_;
        }
        if (callback) {
            callback->cancel();
        }
        // The capture thread owns the source reader. It flushes and shuts the
        // source down on its own way out; flushing the same reader from here as
        // well races that thread inside Media Foundation, and the join below then
        // never returns. Cancel is the only cross-thread wake-up it needs.

        if (captureThread_.joinable()) {
            if (captureThread_.get_id() == std::this_thread::get_id()) {
                captureThread_.detach();
            } else {
                captureThread_.join();
            }
        }

        std::lock_guard<std::mutex> lock(activeSourceMutex_);
        activeReader_.Reset();
        activeSource_.Reset();
        activeCallback_.Reset();
        activeFps_.store(0.0, std::memory_order_release);
    }

    bool isCapturing() const {
        return capturing_.load(std::memory_order_acquire);
    }

    double activeFps() const {
        return activeFps_.load(std::memory_order_acquire);
    }

    std::string lastError() const {
        std::lock_guard<std::mutex> lock(errorMutex_);
        return lastError_;
    }

    void setGpuPacker(GpuAlphaPacker *packer, TextureRoutePredicate predicate) {
        std::lock_guard<std::mutex> lock(gpuPackerMutex_);
        gpuPacker_ = packer;
        textureRoutePredicate_ = std::move(predicate);
    }

  private:
    void setLastError(std::string error) {
        std::lock_guard<std::mutex> lock(errorMutex_);
        lastError_ = std::move(error);
    }

    void resetGpuPools() {
        for (auto &slot : texturePool_) {
            slot.reset();
        }
        uploadStaging_.Reset();
        poolWidth_ = 0;
        poolHeight_ = 0;
        poolFormat_ = DXGI_FORMAT_UNKNOWN;
        uploadWidth_ = 0;
        uploadHeight_ = 0;
    }

    std::shared_ptr<ID3D11Texture2D> createGpuTexture(ID3D11Device *device,
                                                      UINT width,
                                                      UINT height,
                                                      DXGI_FORMAT format) {
        if (!device || width == 0 || height == 0) {
            return {};
        }
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ID3D11Texture2D *raw = nullptr;
        if (FAILED(device->CreateTexture2D(&desc, nullptr, &raw)) || !raw) {
            return {};
        }
        return std::shared_ptr<ID3D11Texture2D>(raw, [](ID3D11Texture2D *p) {
            if (p) {
                p->Release();
            }
        });
    }

    std::shared_ptr<ID3D11Texture2D> acquirePooledTexture(ID3D11Device *device,
                                                          UINT width,
                                                          UINT height,
                                                          DXGI_FORMAT format) {
        if (poolWidth_ != width || poolHeight_ != height || poolFormat_ != format) {
            for (auto &slot : texturePool_) {
                slot.reset();
            }
            poolWidth_ = width;
            poolHeight_ = height;
            poolFormat_ = format;
        }
        for (auto &slot : texturePool_) {
            if (!slot) {
                slot = createGpuTexture(device, width, height, format);
                return slot;
            }
            if (slot.use_count() == 1) {
                return slot;
            }
        }
        return createGpuTexture(device, width, height, format);
    }

    bool ensureNv12UploadStaging(ID3D11Device *device, UINT width, UINT height) {
        if (!device || width == 0 || height == 0) {
            return false;
        }
        if (uploadStaging_ && uploadWidth_ == width && uploadHeight_ == height) {
            return true;
        }
        uploadStaging_.Reset();
        uploadWidth_ = 0;
        uploadHeight_ = 0;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_NV12;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device->CreateTexture2D(&desc, nullptr, uploadStaging_.GetAddressOf())) ||
            !uploadStaging_) {
            return false;
        }
        uploadWidth_ = width;
        uploadHeight_ = height;
        return true;
    }

    bool tryCopyDxgiBufferToFrame(IMFSample *sample,
                                  GpuAlphaPacker *packer,
                                  int width,
                                  int height,
                                  int64_t timestamp,
                                  CapturedFrame &frame) {
        if (!sample || !packer || !packer->device() || !packer->immediateContext()) {
            return false;
        }
        ComPtr<IMFMediaBuffer> buffer0;
        if (FAILED(sample->GetBufferByIndex(0, buffer0.GetAddressOf())) || !buffer0) {
            return false;
        }
        ComPtr<IMFDXGIBuffer> dxgiBuffer;
        if (FAILED(buffer0.As(&dxgiBuffer)) || !dxgiBuffer) {
            return false;
        }
        ComPtr<ID3D11Texture2D> srcTexture;
        UINT subresourceIndex = 0;
        if (FAILED(dxgiBuffer->GetResource(IID_PPV_ARGS(srcTexture.GetAddressOf()))) ||
            !srcTexture ||
            FAILED(dxgiBuffer->GetSubresourceIndex(&subresourceIndex))) {
            return false;
        }
        ComPtr<ID3D11Device> srcDevice;
        srcTexture->GetDevice(srcDevice.GetAddressOf());
        if (srcDevice.Get() != packer->device()) {
            return false;
        }
        D3D11_TEXTURE2D_DESC srcDesc{};
        srcTexture->GetDesc(&srcDesc);
        const bool isNv12 = srcDesc.Format == DXGI_FORMAT_NV12;
        const bool isBgra = GpuAlphaPacker::acceptsSourceTextureFormat(srcDesc.Format);
        if (!isNv12 && !isBgra) {
            return false;
        }
        const int outW = isNv12 ? (width & ~1) : width;
        const int outH = isNv12 ? (height & ~1) : height;
        if (outW <= 0 || outH <= 0 ||
            srcDesc.Width < static_cast<UINT>(outW) ||
            srcDesc.Height < static_cast<UINT>(outH)) {
            return false;
        }
        auto dst = acquirePooledTexture(
            packer->device(),
            static_cast<UINT>(outW),
            static_cast<UINT>(outH),
            srcDesc.Format);
        if (!dst) {
            return false;
        }
        {
            std::lock_guard<std::mutex> ctxLock(packer->contextMutex());
            if (subresourceIndex == 0 &&
                srcDesc.Width == static_cast<UINT>(outW) &&
                srcDesc.Height == static_cast<UINT>(outH)) {
                packer->immediateContext()->CopyResource(dst.get(), srcTexture.Get());
            } else {
                D3D11_BOX box{};
                box.left = 0;
                box.top = 0;
                box.front = 0;
                box.right = static_cast<UINT>(outW);
                box.bottom = static_cast<UINT>(outH);
                box.back = 1;
                packer->immediateContext()->CopySubresourceRegion(
                    dst.get(), 0, 0, 0, 0, srcTexture.Get(), subresourceIndex, &box);
            }
        }
        frame = CapturedFrame{};
        frame.width = outW;
        frame.height = outH;
        frame.stride = isNv12 ? outW : outW * 4;
        frame.timestamp = timestamp > 0 ? timestamp : steadyTimestamp100ns();
        frame.timestampIsSteadyClock = timestamp <= 0;
        frame.format = isNv12 ? CapturedFrame::Format::NV12 : CapturedFrame::Format::BGRA;
        frame.texture = std::move(dst);
        return true;
    }

    bool tryUploadCpuNv12ToGpuFrame(IMFMediaBuffer *buffer,
                                    GpuAlphaPacker *packer,
                                    int width,
                                    int height,
                                    LONG defaultStride,
                                    int64_t timestamp,
                                    CapturedFrame &frame) {
        if (!buffer || !packer || !packer->device() || !packer->immediateContext()) {
            return false;
        }
        const int outW = width & ~1;
        const int outH = height & ~1;
        if (outW <= 0 || outH <= 0) {
            return false;
        }
        if (!ensureNv12UploadStaging(
                packer->device(), static_cast<UINT>(outW), static_cast<UINT>(outH))) {
            return false;
        }
        auto dst = acquirePooledTexture(
            packer->device(),
            static_cast<UINT>(outW),
            static_cast<UINT>(outH),
            DXGI_FORMAT_NV12);
        if (!dst) {
            return false;
        }

        const BYTE *srcLuma = nullptr;
        const BYTE *srcChroma = nullptr;
        LONG srcStride = 0;
        ComPtr<IMF2DBuffer> buffer2d;
        bool locked2d = false;
        bool locked1d = false;
        if (SUCCEEDED(buffer->QueryInterface(IID_PPV_ARGS(buffer2d.GetAddressOf()))) && buffer2d) {
            BYTE *topScanline = nullptr;
            if (SUCCEEDED(buffer2d->Lock2D(&topScanline, &srcStride)) &&
                topScanline && srcStride >= outW) {
                locked2d = true;
                srcLuma = topScanline;
                srcChroma = topScanline + static_cast<ptrdiff_t>(srcStride) * height;
            } else if (topScanline) {
                buffer2d->Unlock2D();
            }
        }
        if (!locked2d) {
            BYTE *data = nullptr;
            DWORD maxLen = 0;
            DWORD curLen = 0;
            if (FAILED(buffer->Lock(&data, &maxLen, &curLen)) || !data) {
                return false;
            }
            locked1d = true;
            srcStride = defaultStride > 0 ? defaultStride : width;
            const size_t required =
                static_cast<size_t>(srcStride) * static_cast<size_t>(height + outH / 2);
            if (srcStride < outW || curLen < required) {
                buffer->Unlock();
                return false;
            }
            srcLuma = data;
            srcChroma = data + static_cast<size_t>(srcStride) * static_cast<size_t>(height);
        }

        bool uploaded = false;
        {
            std::lock_guard<std::mutex> ctxLock(packer->contextMutex());
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (SUCCEEDED(packer->immediateContext()->Map(
                    uploadStaging_.Get(), 0, D3D11_MAP_WRITE, 0, &mapped)) &&
                mapped.pData &&
                mapped.RowPitch >= static_cast<UINT>(outW)) {
                auto *dstBytes = static_cast<uint8_t *>(mapped.pData);
                for (int y = 0; y < outH; ++y) {
                    std::memcpy(dstBytes + static_cast<size_t>(y) * mapped.RowPitch,
                                srcLuma + static_cast<ptrdiff_t>(y) * srcStride,
                                static_cast<size_t>(outW));
                }
                auto *dstChroma = dstBytes + static_cast<size_t>(outH) * mapped.RowPitch;
                for (int y = 0; y < outH / 2; ++y) {
                    std::memcpy(dstChroma + static_cast<size_t>(y) * mapped.RowPitch,
                                srcChroma + static_cast<ptrdiff_t>(y) * srcStride,
                                static_cast<size_t>(outW));
                }
                packer->immediateContext()->Unmap(uploadStaging_.Get(), 0);
                packer->immediateContext()->CopyResource(dst.get(), uploadStaging_.Get());
                uploaded = true;
            }
        }

        if (locked2d) {
            buffer2d->Unlock2D();
        } else if (locked1d) {
            buffer->Unlock();
        }
        if (!uploaded) {
            return false;
        }
        frame = CapturedFrame{};
        frame.width = outW;
        frame.height = outH;
        frame.stride = outW;
        frame.timestamp = timestamp > 0 ? timestamp : steadyTimestamp100ns();
        frame.timestampIsSteadyClock = timestamp <= 0;
        frame.format = CapturedFrame::Format::NV12;
        frame.texture = std::move(dst);
        return true;
    }

    bool copySampleToFrame(IMFSample *sample,
                           GpuAlphaPacker *packer,
                           bool useTextureRoute,
                           bool activeIsNv12,
                           int width,
                           int height,
                           LONG defaultStride,
                           int64_t timestamp,
                           CapturedFrame &frame,
                           bool &loggedRoute) {
        if (!sample || width <= 0 || height <= 0) {
            return false;
        }

        if (useTextureRoute && packer) {
            if (tryCopyDxgiBufferToFrame(sample, packer, width, height, timestamp, frame)) {
                if (!loggedRoute) {
                    loggedRoute = true;
                    spdlog::info("[CameraCapture] Using zero-copy GPU DXGI texture route ({}x{}, format={})",
                                 frame.width,
                                 frame.height,
                                 frame.format == CapturedFrame::Format::NV12 ? "NV12" : "BGRA");
                }
                return true;
            }
        }

        ComPtr<IMFMediaBuffer> buffer;
        HRESULT hr = sample->ConvertToContiguousBuffer(buffer.GetAddressOf());
        if (FAILED(hr) || !buffer) {
            return false;
        }

        if (useTextureRoute && packer && activeIsNv12) {
            if (tryUploadCpuNv12ToGpuFrame(
                    buffer.Get(), packer, width, height, defaultStride, timestamp, frame)) {
                if (!loggedRoute) {
                    loggedRoute = true;
                    spdlog::info("[CameraCapture] Using pooled GPU NV12 upload route ({}x{}, zero per-frame host alloc)",
                                 frame.width,
                                 frame.height);
                }
                return true;
            }
        }

        if (activeIsNv12) {
            const int outW = width & ~1;
            const int outH = height & ~1;
            if (outW <= 0 || outH <= 0) {
                return false;
            }
            // Convert host-fallback NV12 samples to BGRA so any downstream
            // encoder config (regardless of negotiated input subtype or target
            // resolution) can encode the fallback frame without refusing NV12
            // passthrough.
            frame = CapturedFrame{};
            frame.width = outW;
            frame.height = outH;
            frame.stride = outW * 4;
            frame.timestamp = timestamp > 0 ? timestamp : steadyTimestamp100ns();
            frame.timestampIsSteadyClock = timestamp <= 0;
            frame.format = CapturedFrame::Format::BGRA;
            frame.data.resize(static_cast<size_t>(frame.stride) * static_cast<size_t>(outH));

            auto convertNv12PlanesToBgra = [&](const BYTE *yBase,
                                               const BYTE *uvBase,
                                               LONG srcStride) {
                for (int y = 0; y < outH; ++y) {
                    const BYTE *yRow = yBase + static_cast<ptrdiff_t>(y) * srcStride;
                    const BYTE *uvRow = uvBase + static_cast<ptrdiff_t>(y / 2) * srcStride;
                    uint8_t *dstRow =
                        frame.data.data() + static_cast<size_t>(y) * static_cast<size_t>(frame.stride);
                    for (int x = 0; x < outW; ++x) {
                        const int c = static_cast<int>(yRow[x]) - 16;
                        const int uvIdx = (x & ~1);
                        const int d = static_cast<int>(uvRow[uvIdx]) - 128;
                        const int e = static_cast<int>(uvRow[uvIdx + 1]) - 128;
                        const int r = (298 * c + 409 * e + 128) >> 8;
                        const int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
                        const int b = (298 * c + 516 * d + 128) >> 8;
                        uint8_t *px = dstRow + static_cast<size_t>(x) * 4u;
                        px[0] = static_cast<uint8_t>(std::clamp(b, 0, 255));
                        px[1] = static_cast<uint8_t>(std::clamp(g, 0, 255));
                        px[2] = static_cast<uint8_t>(std::clamp(r, 0, 255));
                        px[3] = 255;
                    }
                }
            };

            BYTE *topScanline = nullptr;
            LONG sourceStride = 0;
            ComPtr<IMF2DBuffer> buffer2d;
            if (SUCCEEDED(buffer.As(&buffer2d)) && buffer2d &&
                SUCCEEDED(buffer2d->Lock2D(&topScanline, &sourceStride))) {
                const bool valid = topScanline && sourceStride >= outW;
                if (valid) {
                    const BYTE *srcUv = topScanline + static_cast<ptrdiff_t>(sourceStride) * height;
                    convertNv12PlanesToBgra(topScanline, srcUv, sourceStride);
                }
                buffer2d->Unlock2D();
                return valid;
            }

            BYTE *data = nullptr;
            DWORD maximumLength = 0;
            DWORD currentLength = 0;
            hr = buffer->Lock(&data, &maximumLength, &currentLength);
            if (FAILED(hr) || !data) {
                return false;
            }
            sourceStride = defaultStride > 0 ? defaultStride : width;
            const size_t required =
                static_cast<size_t>(sourceStride) * static_cast<size_t>(height + outH / 2);
            const bool valid = sourceStride >= outW && currentLength >= required;
            if (valid) {
                const BYTE *srcUv = data + static_cast<size_t>(sourceStride) * height;
                convertNv12PlanesToBgra(data, srcUv, sourceStride);
            }
            buffer->Unlock();
            return valid;
        }

        frame = CapturedFrame{};
        frame.width = width;
        frame.height = height;
        frame.stride = width * 4;
        frame.timestamp = timestamp > 0 ? timestamp : steadyTimestamp100ns();
        // Only the fallback above is steady clock; a Media Foundation sample
        // time is not, so an age computed from it would be an epoch difference.
        frame.timestampIsSteadyClock = timestamp <= 0;
        frame.format = CapturedFrame::Format::BGRA;
        frame.data.resize(
            static_cast<size_t>(frame.stride) * static_cast<size_t>(frame.height));

        BYTE *topScanline = nullptr;
        LONG sourceStride = 0;
        ComPtr<IMF2DBuffer> buffer2d;
        if (SUCCEEDED(buffer.As(&buffer2d)) && buffer2d &&
            SUCCEEDED(buffer2d->Lock2D(&topScanline, &sourceStride))) {
            const bool validStride = topScanline &&
                std::llabs(static_cast<int64_t>(sourceStride)) >= frame.stride;
            if (validStride) {
                for (int y = 0; y < frame.height; ++y) {
                    const BYTE *sourceRow =
                        topScanline + static_cast<ptrdiff_t>(y) * sourceStride;
                    BYTE *destinationRow =
                        frame.data.data() + static_cast<size_t>(y) * frame.stride;
                    std::memcpy(destinationRow, sourceRow, static_cast<size_t>(frame.stride));
                }
            }
            buffer2d->Unlock2D();
            if (!validStride) {
                return false;
            }
        } else {
            BYTE *data = nullptr;
            DWORD maximumLength = 0;
            DWORD currentLength = 0;
            hr = buffer->Lock(&data, &maximumLength, &currentLength);
            if (FAILED(hr) || !data) {
                return false;
            }

            sourceStride = defaultStride != 0 ? defaultStride : frame.stride;
            const size_t absoluteStride = static_cast<size_t>(
                std::llabs(static_cast<int64_t>(sourceStride)));
            const size_t requiredLength =
                absoluteStride * static_cast<size_t>(std::max(0, frame.height - 1)) +
                static_cast<size_t>(frame.stride);
            const bool validBuffer =
                absoluteStride >= static_cast<size_t>(frame.stride) &&
                currentLength >= requiredLength;
            if (validBuffer) {
                const BYTE *topRow = sourceStride >= 0
                    ? data
                    : data + absoluteStride * static_cast<size_t>(frame.height - 1);
                for (int y = 0; y < frame.height; ++y) {
                    const BYTE *sourceRow =
                        topRow + static_cast<ptrdiff_t>(y) * sourceStride;
                    BYTE *destinationRow =
                        frame.data.data() + static_cast<size_t>(y) * frame.stride;
                    std::memcpy(destinationRow, sourceRow, static_cast<size_t>(frame.stride));
                }
            }
            buffer->Unlock();
            if (!validBuffer) {
                return false;
            }
        }

        for (size_t pixel = 3; pixel < frame.data.size(); pixel += 4) {
            frame.data[pixel] = 255;
        }
        return true;
    }

    void captureLoop(const std::string &deviceId,
                     int requestedWidth,
                     int requestedHeight,
                     int requestedFps,
                     FrameCallback callback,
                     std::promise<bool> initializedPromise) {
        bool initializationReported = false;
        auto reportInitialization = [&](bool success) {
            if (!initializationReported) {
                initializedPromise.set_value(success);
                initializationReported = true;
            }
        };
        auto failInitialization = [&](const std::string &message) {
            setLastError(message);
            spdlog::warn("[CameraCapture] {}", message);
            reportInitialization(false);
        };

        ScopedComApartment apartment;
        if (!apartment.usable()) {
            failInitialization(
                "COM initialization failed (" + hresultText(apartment.result()) + ")");
            return;
        }
        ScopedMediaFoundation mediaFoundation;
        if (!mediaFoundation.started()) {
            failInitialization(
                "Media Foundation startup failed (" +
                hresultText(mediaFoundation.result()) + ")");
            return;
        }

        const std::wstring deviceIdWide = utf8ToWide(deviceId);
        if (deviceIdWide.empty()) {
            failInitialization("The selected camera identifier is invalid");
            return;
        }

        ComPtr<IMFAttributes> sourceAttributes;
        HRESULT hr = MFCreateAttributes(sourceAttributes.GetAddressOf(), 2);
        if (SUCCEEDED(hr)) {
            hr = sourceAttributes->SetGUID(
                MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
        }
        if (SUCCEEDED(hr)) {
            hr = sourceAttributes->SetString(
                MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
                deviceIdWide.c_str());
        }
        if (FAILED(hr)) {
            failInitialization("Camera source setup failed (" + hresultText(hr) + ")");
            return;
        }

        ComPtr<IMFMediaSource> source;
        hr = MFCreateDeviceSource(sourceAttributes.Get(), source.GetAddressOf());
        if (FAILED(hr) || !source) {
            failInitialization(
                "Could not open the selected camera (" + hresultText(hr) +
                "). Check Windows camera privacy settings and whether another app owns the device.");
            return;
        }

        ComPtr<SourceReaderCallback> sampleCallback =
            Microsoft::WRL::Make<SourceReaderCallback>();
        if (!sampleCallback) {
            source->Shutdown();
            failInitialization("Could not allocate the camera reader callback");
            return;
        }

        GpuAlphaPacker *packer = nullptr;
        TextureRoutePredicate texturePredicate;
        {
            std::lock_guard<std::mutex> lock(gpuPackerMutex_);
            packer = gpuPacker_;
            texturePredicate = textureRoutePredicate_;
        }
        const bool wantGpuPath = packer != nullptr && packer->available() &&
            packer->device() != nullptr && packer->immediateContext() != nullptr &&
            (!texturePredicate || texturePredicate());

        ComPtr<IMFDXGIDeviceManager> dxgiManager;
        if (wantGpuPath) {
            packer->ensureMultithreadProtected();
            UINT resetToken = 0;
            if (SUCCEEDED(MFCreateDXGIDeviceManager(&resetToken, dxgiManager.GetAddressOf())) &&
                dxgiManager) {
                if (FAILED(dxgiManager->ResetDevice(packer->device(), resetToken))) {
                    dxgiManager.Reset();
                }
            }
        }

        auto buildReaderAttributes = [&](bool attachD3dManager, ComPtr<IMFAttributes> &out) -> HRESULT {
            HRESULT attrHr = MFCreateAttributes(out.ReleaseAndGetAddressOf(), attachD3dManager ? 5 : 4);
            if (SUCCEEDED(attrHr)) {
                attrHr = out->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
            }
            if (SUCCEEDED(attrHr)) {
                attrHr = out->SetUINT32(MF_SOURCE_READER_DISCONNECT_MEDIASOURCE_ON_SHUTDOWN, TRUE);
            }
            if (SUCCEEDED(attrHr)) {
                attrHr = out->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, sampleCallback.Get());
            }
            if (SUCCEEDED(attrHr) && attachD3dManager && dxgiManager) {
                attrHr = out->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, dxgiManager.Get());
            }
            return attrHr;
        };

        ComPtr<IMFAttributes> readerAttributes;
        hr = buildReaderAttributes(dxgiManager != nullptr, readerAttributes);
        if (FAILED(hr)) {
            source->Shutdown();
            failInitialization("Camera reader setup failed (" + hresultText(hr) + ")");
            return;
        }

        ComPtr<IMFSourceReader> reader;
        hr = MFCreateSourceReaderFromMediaSource(
            source.Get(), readerAttributes.Get(), reader.GetAddressOf());
        if ((FAILED(hr) || !reader) && dxgiManager != nullptr) {
            spdlog::warn("[CameraCapture] SourceReader with D3D manager failed ({}); retrying without D3D manager",
                         hresultText(hr));
            dxgiManager.Reset();
            if (SUCCEEDED(buildReaderAttributes(false, readerAttributes))) {
                hr = MFCreateSourceReaderFromMediaSource(
                    source.Get(), readerAttributes.Get(), reader.GetAddressOf());
            }
        }
        if (FAILED(hr) || !reader) {
            source->Shutdown();
            failInitialization("Could not create a camera reader (" + hresultText(hr) + ")");
            return;
        }

        reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
        hr = reader->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
        if (FAILED(hr)) {
            source->Shutdown();
            failInitialization("The camera has no readable video stream (" + hresultText(hr) + ")");
            return;
        }

        const auto choices = enumerateNativeTypes(
            reader.Get(),
            std::max(1, requestedWidth),
            std::max(1, requestedHeight),
            std::max(1, requestedFps),
            wantGpuPath);
        if (choices.empty()) {
            source->Shutdown();
            failInitialization("The camera reported no supported video formats");
            return;
        }

        ComPtr<IMFMediaType> outputType;
        const NativeMediaTypeChoice *selectedChoice = nullptr;
        HRESULT lastTypeError = MF_E_INVALIDMEDIATYPE;
        bool activeIsNv12 = false;
        if (wantGpuPath) {
            for (const auto &choice : choices) {
                outputType.Reset();
                lastTypeError = configureOutputSubtype(
                    reader.Get(), choice, MFVideoFormat_NV12, outputType);
                if (SUCCEEDED(lastTypeError) && outputType) {
                    selectedChoice = &choice;
                    activeIsNv12 = true;
                    break;
                }
            }
        }
        if (!selectedChoice || !outputType) {
            for (const auto &choice : choices) {
                outputType.Reset();
                lastTypeError = configureOutputSubtype(
                    reader.Get(), choice, MFVideoFormat_RGB32, outputType);
                if (SUCCEEDED(lastTypeError) && outputType) {
                    selectedChoice = &choice;
                    activeIsNv12 = false;
                    break;
                }
            }
        }
        if (!selectedChoice || !outputType) {
            source->Shutdown();
            failInitialization(
                "The camera could not provide a supported video format (" +
                hresultText(lastTypeError) + ")");
            return;
        }

        GUID activeSubtype = GUID_NULL;
        if (SUCCEEDED(outputType->GetGUID(MF_MT_SUBTYPE, &activeSubtype))) {
            activeIsNv12 = IsEqualGUID(activeSubtype, MFVideoFormat_NV12);
        }
        UINT32 activeWidth = selectedChoice->width;
        UINT32 activeHeight = selectedChoice->height;
        MFGetAttributeSize(
            outputType.Get(), MF_MT_FRAME_SIZE, &activeWidth, &activeHeight);
        UINT32 storedStride = activeIsNv12 ? activeWidth : activeWidth * 4;
        outputType->GetUINT32(MF_MT_DEFAULT_STRIDE, &storedStride);
        LONG activeStride = static_cast<LONG>(storedStride);
        bool loggedRoute = false;

        {
            std::lock_guard<std::mutex> lock(activeSourceMutex_);
            activeSource_ = source;
            activeReader_ = reader;
            activeCallback_ = sampleCallback;
        }
        setLastError({});
        capturing_.store(true, std::memory_order_release);

        const double activeFps = selectedChoice->fpsDenominator > 0
            ? static_cast<double>(selectedChoice->fpsNumerator) /
                static_cast<double>(selectedChoice->fpsDenominator)
            : 0.0;
        activeFps_.store(activeFps, std::memory_order_release);
        spdlog::info(
            "[CameraCapture] Opening {}x{} at {:.2f} fps; waiting for first frame",
            activeWidth,
            activeHeight,
            activeFps);

        const auto firstFrameDeadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(8);
        hr = reader->ReadSample(
            MF_SOURCE_READER_FIRST_VIDEO_STREAM,
            0,
            nullptr,
            nullptr,
            nullptr,
            nullptr);
        if (FAILED(hr)) {
            failInitialization(cameraReadError(hr, true));
            capturing_.store(false, std::memory_order_release);
        }

        while (capturing_.load(std::memory_order_acquire)) {
            SourceReaderSampleEvent event;
            const SourceReaderWaitResult waitResult =
                sampleCallback->waitForSample(event, std::chrono::milliseconds(200));
            if (waitResult == SourceReaderWaitResult::Cancelled) {
                break;
            }
            if (waitResult == SourceReaderWaitResult::Timeout) {
                if (!initializationReported &&
                    std::chrono::steady_clock::now() >= firstFrameDeadline) {
                    failInitialization(
                        "The camera did not deliver a frame within 8 seconds. It may be installed but inactive, disconnected, or already in use by another app. Start the camera source, close the other app, or choose a different camera, then try again.");
                    break;
                }
                continue;
            }

            hr = event.status;
            if (FAILED(hr)) {
                if (capturing_.load(std::memory_order_acquire)) {
                    const std::string message =
                        cameraReadError(hr, !initializationReported);
                    if (!initializationReported) {
                        failInitialization(message);
                    } else {
                        setLastError(message);
                        spdlog::warn("[CameraCapture] {}", message);
                    }
                }
                break;
            }
            if ((event.flags & MF_SOURCE_READERF_ENDOFSTREAM) != 0) {
                if (capturing_.load(std::memory_order_acquire)) {
                    const std::string message = initializationReported
                        ? "The camera video stream ended"
                        : "The selected camera ended its video stream before delivering a frame";
                    if (!initializationReported) {
                        failInitialization(message);
                    } else {
                        setLastError(message);
                        spdlog::warn("[CameraCapture] {}", message);
                    }
                }
                break;
            }
            if ((event.flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) != 0) {
                ComPtr<IMFMediaType> changedType;
                if (SUCCEEDED(reader->GetCurrentMediaType(
                        MF_SOURCE_READER_FIRST_VIDEO_STREAM,
                        changedType.GetAddressOf())) &&
                    changedType) {
                    GUID changedSubtype = GUID_NULL;
                    if (SUCCEEDED(changedType->GetGUID(MF_MT_SUBTYPE, &changedSubtype))) {
                        activeIsNv12 = IsEqualGUID(changedSubtype, MFVideoFormat_NV12);
                    }
                    MFGetAttributeSize(
                        changedType.Get(), MF_MT_FRAME_SIZE, &activeWidth, &activeHeight);
                    storedStride = activeIsNv12 ? activeWidth : activeWidth * 4;
                    changedType->GetUINT32(MF_MT_DEFAULT_STRIDE, &storedStride);
                    activeStride = static_cast<LONG>(storedStride);
                    UINT32 changedNum = 0;
                    UINT32 changedDen = 1;
                    if (SUCCEEDED(MFGetAttributeRatio(
                            changedType.Get(), MF_MT_FRAME_RATE, &changedNum, &changedDen)) &&
                        changedNum > 0 &&
                        changedDen > 0) {
                        activeFps_.store(
                            static_cast<double>(changedNum) / static_cast<double>(changedDen),
                            std::memory_order_release);
                    }
                }
            }
            if (event.sample) {
                const bool useTextureRoute =
                    wantGpuPath && (!texturePredicate || texturePredicate());
                CapturedFrame frame;
                if (!copySampleToFrame(
                        event.sample.Get(),
                        packer,
                        useTextureRoute,
                        activeIsNv12,
                        static_cast<int>(activeWidth),
                        static_cast<int>(activeHeight),
                        activeStride,
                        event.timestamp,
                        frame,
                        loggedRoute)) {
                    spdlog::warn("[CameraCapture] Could not copy a camera frame");
                } else {
                    if (!initializationReported) {
                        setLastError({});
                        reportInitialization(true);
                        spdlog::info(
                            "[CameraCapture] Started {}x{} at {:.2f} fps after receiving the first frame",
                            activeWidth,
                            activeHeight,
                            activeFps);
                    }

                    if (callback) {
                        frame.captureEntryTimestamp = steadyTimestamp100ns();
                        try {
                            callback(std::move(frame));
                        } catch (const std::exception &error) {
                            spdlog::warn("[CameraCapture] Frame callback failed: {}", error.what());
                        } catch (...) {
                            spdlog::warn("[CameraCapture] Frame callback failed with an unknown exception");
                        }
                    }
                }
            }

            if (capturing_.load(std::memory_order_acquire)) {
                hr = reader->ReadSample(
                    MF_SOURCE_READER_FIRST_VIDEO_STREAM,
                    0,
                    nullptr,
                    nullptr,
                    nullptr,
                    nullptr);
                if (FAILED(hr)) {
                    const std::string message =
                        cameraReadError(hr, !initializationReported);
                    if (!initializationReported) {
                        failInitialization(message);
                    } else {
                        setLastError(message);
                        spdlog::warn("[CameraCapture] {}", message);
                    }
                    break;
                }
            }
        }

        if (!initializationReported) {
            if (lastError().empty()) {
                setLastError("The selected camera stopped before delivering a usable frame");
            }
            reportInitialization(false);
        }
        capturing_.store(false, std::memory_order_release);
        activeFps_.store(0.0, std::memory_order_release);
        sampleCallback->cancel();
        reader->Flush(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
        resetGpuPools();
        {
            std::lock_guard<std::mutex> lock(activeSourceMutex_);
            activeReader_.Reset();
            activeSource_.Reset();
            activeCallback_.Reset();
        }
        // Release the source reader BEFORE shutting the media source down. The
        // reader waits for its own pending ReadSample work in its destructor; a
        // media source shut down underneath it can leave that wait with nothing
        // to complete it, which hung the capture thread and the stop join after
        // it. Measured on the camera path only.
        reader.Reset();
        source->Shutdown();
        source.Reset();
        sampleCallback.Reset();
        spdlog::info("[CameraCapture] Stopped");
    }

    std::atomic<bool> capturing_{false};
    std::atomic<double> activeFps_{0.0};
    std::thread captureThread_;
    mutable std::mutex activeSourceMutex_;
    ComPtr<IMFMediaSource> activeSource_;
    ComPtr<IMFSourceReader> activeReader_;
    ComPtr<SourceReaderCallback> activeCallback_;
    mutable std::mutex errorMutex_;
    std::string lastError_;
    std::mutex gpuPackerMutex_;
    GpuAlphaPacker *gpuPacker_ = nullptr;
    TextureRoutePredicate textureRoutePredicate_;
    static constexpr size_t kTexturePoolSize = 4;
    std::array<std::shared_ptr<ID3D11Texture2D>, kTexturePoolSize> texturePool_{};
    UINT poolWidth_ = 0;
    UINT poolHeight_ = 0;
    DXGI_FORMAT poolFormat_ = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11Texture2D> uploadStaging_;
    UINT uploadWidth_ = 0;
    UINT uploadHeight_ = 0;
};

#else

class CameraCapture::Impl {
  public:
    std::vector<WindowInfo> enumerateCameras() { return {}; }
    bool startCapture(const std::string &, int, int, int, FrameCallback) { return false; }
    void stopCapture() {}
    bool isCapturing() const { return false; }
    double activeFps() const { return 0.0; }
    std::string lastError() const { return "Camera capture is only available on Windows"; }
    void setGpuPacker(GpuAlphaPacker *, TextureRoutePredicate) {}
};

#endif

CameraCapture::CameraCapture()
    : impl_(std::make_unique<Impl>()) {}

CameraCapture::~CameraCapture() {
    stopCapture();
}

std::vector<WindowInfo> CameraCapture::getCameras() {
    return impl_->enumerateCameras();
}

bool CameraCapture::startCapture(const std::string &deviceId, int width, int height, int fps) {
    return impl_->startCapture(deviceId, width, height, fps, frameCallback_);
}

void CameraCapture::stopCapture() {
    impl_->stopCapture();
}

bool CameraCapture::isCapturing() const {
    return impl_->isCapturing();
}

double CameraCapture::activeFps() const {
    return impl_->activeFps();
}

std::string CameraCapture::lastError() const {
    return impl_->lastError();
}

void CameraCapture::setFrameCallback(FrameCallback cb) {
    frameCallback_ = std::move(cb);
}

void CameraCapture::setGpuPacker(GpuAlphaPacker *packer, TextureRoutePredicate useTextureRoute) {
    impl_->setGpuPacker(packer, std::move(useTextureRoute));
}

}  // namespace versus::video
