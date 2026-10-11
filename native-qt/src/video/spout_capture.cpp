#include "versus/video/spout_capture.h"
#include "versus/video/frame_waiter.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>

#include <spdlog/spdlog.h>

#ifdef _WIN32
#ifdef VERSUS_USE_SPOUT
#include <SpoutLibrary.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include "versus/video/gpu_alpha_packer.h"
#endif
#endif

namespace versus::video {

namespace {

int64_t steadyTimestamp100ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
               .count() /
           100;
}

#if defined(_WIN32) && defined(VERSUS_USE_SPOUT)
// Spout's own receiver waits this long for the sender's access mutex
// (spoutFrameCount.cpp:900 WaitForSingleObject(m_hAccessMutex, 67)) and for the
// keyed mutex (CheckKeyedAccess, AcquireSync(0, 67)). About four frames at
// 60 fps, so a slow sender costs a dropped frame rather than a stall.
constexpr DWORD kSpoutAccessTimeoutMs = 67;

bool parseSpoutDuplicateSuffix(
    const std::string &name,
    const std::string &baseName,
    int &suffix) {
    const std::string prefix = baseName + "_";
    if (name.size() <= prefix.size() ||
        name.compare(0, prefix.size(), prefix) != 0) {
        return false;
    }

    const std::string suffixText = name.substr(prefix.size());
    if (suffixText.empty() ||
        !std::all_of(suffixText.begin(), suffixText.end(), [](unsigned char ch) {
            return std::isdigit(ch) != 0;
        })) {
        return false;
    }

    try {
        suffix = std::stoi(suffixText);
    } catch (...) {
        return false;
    }
    return suffix > 0;
}

WindowInfo makeSenderInfo(SPOUTLIBRARY *spout, const char *name) {
    WindowInfo info;
    if (!name || !*name) {
        return info;
    }

    unsigned int width = 0;
    unsigned int height = 0;
    HANDLE shareHandle = nullptr;
    DWORD format = 0;
    if (spout && spout->GetSenderInfo(name, width, height, shareHandle, format)) {
        info.width = static_cast<int>(width);
        info.height = static_cast<int>(height);
    }
    info.id = name;
    info.name = name;
    info.executableName = "Spout2 sender";
    info.processId = 0;
    return info;
}

// The sender's shared texture must not be read while the sender is writing it.
// Spout does this on its own receiver path (spoutFrameCount::CheckTextureAccess
// / AllowTextureAccess) but the SpoutLibrary interface does not expose it, so
// the pattern is replicated: a keyed mutex when the sender published one -
// QueryInterface succeeding IS that test, which is how Spout's IsKeyedMutex
// decides - otherwise the named access mutex this receiver created itself in
// InitReceiver ("<Sender>_SpoutAccessMutex", SpoutFrameCount.cpp:828).
//
// Acquire and release both happen inside this call, on this one thread: a named
// mutex is owned by the thread that acquired it, so this cannot be split across
// threads.
//
// A texture with neither mutex is copied anyway, which is what Spout's
// CheckAccess() does when m_hAccessMutex is null.
bool copySenderTexture(ID3D11DeviceContext *context,
                       ID3D11Texture2D *senderTexture,
                       ID3D11Texture2D *target,
                       const std::string &senderName) {
    if (!context || !senderTexture || !target) {
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> keyedMutex;
    if (SUCCEEDED(senderTexture->QueryInterface(IID_PPV_ARGS(keyedMutex.GetAddressOf())))) {
        const HRESULT acquired = keyedMutex->AcquireSync(0, kSpoutAccessTimeoutMs);
        if (acquired != S_OK) {
            spdlog::warn("[SpoutCapture] Sender keyed-mutex acquire failed hr=0x{:08x}",
                         static_cast<unsigned int>(acquired));
            return false;
        }
        context->CopyResource(target, senderTexture);
        keyedMutex->ReleaseSync(0);
        return true;
    }

    const std::string mutexName = senderName + "_SpoutAccessMutex";
    HANDLE accessMutex = OpenMutexA(SYNCHRONIZE, FALSE, mutexName.c_str());
    if (!accessMutex) {
        context->CopyResource(target, senderTexture);
        return true;
    }

    const DWORD waitResult = WaitForSingleObject(accessMutex, kSpoutAccessTimeoutMs);
    if (waitResult != WAIT_OBJECT_0) {
        spdlog::warn("[SpoutCapture] Sender access mutex wait failed result={} name='{}'",
                     waitResult,
                     mutexName);
        CloseHandle(accessMutex);
        return false;
    }
    context->CopyResource(target, senderTexture);
    ReleaseMutex(accessMutex);
    CloseHandle(accessMutex);
    return true;
}
#endif

}  // namespace

struct SpoutCapture::Impl {
#if defined(_WIN32) && defined(VERSUS_USE_SPOUT)
    std::thread captureThread;
    std::mutex initMutex;
    std::condition_variable initCV;
    std::vector<uint8_t> pixelBuffer;
    std::string activeSenderName;
    unsigned int senderWidth = 0;
    unsigned int senderHeight = 0;
    DWORD senderFormat = 0;
    std::atomic<int> targetFps{60};
    bool initDone = false;
    bool initSucceeded = false;
    // Set by setGpuPacker() before the capture thread starts and read by that
    // thread only: the packer whose device the receive adopts, and the question
    // that decides the route for each frame.
    GpuAlphaPacker *gpuPacker = nullptr;
    std::function<bool()> textureRouteAllowed;
    // True once OpenDirectX11 adopted the packer's device. From then on every
    // receive - the GPU route and the CPU route alike - submits on that device's
    // immediate context, so both routes need its lock.
    bool gpuReceiverReady = false;
#endif
};

SpoutCapture::SpoutCapture()
    : impl_(std::make_unique<Impl>()) {}

SpoutCapture::~SpoutCapture() {
    stopCapture();
}

std::vector<WindowInfo> SpoutCapture::getSenders() {
    std::vector<WindowInfo> senders;
#if defined(_WIN32) && defined(VERSUS_USE_SPOUT)
    SPOUTLIBRARY *spout = GetSpout();
    if (!spout) {
        return senders;
    }

    const int count = std::max(0, spout->GetSenderCount());
    senders.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i) {
        char name[256]{};
        if (!spout->GetSender(i, name, static_cast<int>(sizeof(name)))) {
            continue;
        }
        WindowInfo info = makeSenderInfo(spout, name);
        if (!info.id.empty()) {
            senders.push_back(std::move(info));
        }
    }
    spout->Release();
#endif
    return senders;
}

bool SpoutCapture::startCapture(const std::string &senderName, int, int, int fps) {
#if !defined(_WIN32) || !defined(VERSUS_USE_SPOUT)
    (void)senderName;
    (void)fps;
    spdlog::warn("[SpoutCapture] Spout2 support is not available in this build");
    return false;
#else
    if (senderName.empty()) {
        spdlog::warn("[SpoutCapture] Cannot start without a sender name");
        return false;
    }

    if (capturing_.load(std::memory_order_acquire)) {
        stopCapture();
    }

    SPOUTLIBRARY *probe = GetSpout();
    if (!probe) {
        spdlog::warn("[SpoutCapture] GetSpout failed");
        return false;
    }

    unsigned int width = 0;
    unsigned int height = 0;
    HANDLE shareHandle = nullptr;
    DWORD format = 0;
    const bool foundSender = probe->GetSenderInfo(senderName.c_str(), width, height, shareHandle, format);
    probe->Release();
    if (!foundSender ||
        width == 0 ||
        height == 0) {
        spdlog::warn("[SpoutCapture] Sender '{}' was not found", senderName);
        return false;
    }

    impl_->activeSenderName = senderName;
    impl_->senderWidth = width;
    impl_->senderHeight = height;
    impl_->senderFormat = format;
    impl_->targetFps = std::clamp(fps > 0 ? fps : 60, 1, 120);
    impl_->pixelBuffer.assign(static_cast<size_t>(width) * static_cast<size_t>(height) * 4, 0);
    {
        std::lock_guard<std::mutex> lock(impl_->initMutex);
        impl_->initDone = false;
        impl_->initSucceeded = false;
    }

    capturing_.store(true, std::memory_order_release);
    impl_->captureThread = std::thread([this]() {
        SPOUTLIBRARY *receiver = GetSpout();
        bool initSucceeded = false;
        if (!receiver) {
            spdlog::warn("[SpoutCapture] GetSpout failed on capture thread");
        } else if (!receiver->CreateOpenGL(nullptr)) {
            spdlog::warn("[SpoutCapture] CreateOpenGL failed");
        } else {
            receiver->SetReceiverName(impl_->activeSenderName.c_str());
            if (impl_->gpuPacker && impl_->gpuPacker->device()) {
                // Adopting our device makes the SDK's device AND its immediate
                // context this device's own (spoutDX::OpenDirectX11 stores the
                // passed device and does GetImmediateContext on it), which is
                // why the receive below takes the packer's context lock.
                impl_->gpuReceiverReady =
                    receiver->OpenDirectX11(static_cast<void *>(impl_->gpuPacker->device()));
                if (!impl_->gpuReceiverReady) {
                    spdlog::warn("[SpoutCapture] OpenDirectX11 failed; receiving on the CPU route");
                }
            }
            initSucceeded = true;
        }

        {
            std::lock_guard<std::mutex> lock(impl_->initMutex);
            impl_->initSucceeded = initSucceeded;
            impl_->initDone = true;
        }
        impl_->initCV.notify_one();

        if (!initSucceeded) {
            if (receiver) {
                receiver->Release();
            }
            capturing_.store(false, std::memory_order_release);
            return;
        }

        spdlog::info("[SpoutCapture] Started sender='{}' {}x{} format={}",
                     impl_->activeSenderName,
                     impl_->senderWidth,
                     impl_->senderHeight,
                     impl_->senderFormat);

        int receiveFailureCount = 0;
        int textureRouteFailureCount = 0;
        int previousFps = 0;
        long lastSenderFrame = -1;
        auto nextCaptureDue = std::chrono::steady_clock::now();
        auto nextSenderInfoPoll = nextCaptureDue;
        auto lastFreshFrame = nextCaptureDue;
        detail::FrameWaiter frameWaiter;
        const std::string requestedSenderName = impl_->activeSenderName;
        struct SenderMetadata {
            std::string name;
            unsigned int width = 0;
            unsigned int height = 0;
            DWORD format = 0;
        };
        auto getSenderMetadata = [&](const std::string &name, SenderMetadata &metadata) {
            unsigned int width = 0;
            unsigned int height = 0;
            HANDLE shareHandle = nullptr;
            DWORD format = 0;
            if (name.empty() ||
                !receiver->GetSenderInfo(name.c_str(), width, height, shareHandle, format) ||
                width == 0 ||
                height == 0) {
                return false;
            }

            metadata.name = name;
            metadata.width = width;
            metadata.height = height;
            metadata.format = format;
            return true;
        };
        auto findReconnectTarget = [&](SenderMetadata &metadata) {
            // GetSenderCount cleans orphaned Spout sender names before we query.
            receiver->GetSenderCount();

            if (impl_->activeSenderName != requestedSenderName &&
                getSenderMetadata(impl_->activeSenderName, metadata)) {
                return true;
            }
            if (getSenderMetadata(requestedSenderName, metadata)) {
                return true;
            }

            const int count = std::max(0, receiver->GetSenderCount());
            SenderMetadata bestMatch;
            int bestSuffix = -1;
            for (int i = 0; i < count; ++i) {
                char name[256]{};
                if (!receiver->GetSender(i, name, static_cast<int>(sizeof(name)))) {
                    continue;
                }
                int suffix = 0;
                SenderMetadata candidate;
                if (parseSpoutDuplicateSuffix(name, requestedSenderName, suffix) &&
                    getSenderMetadata(name, candidate) &&
                    suffix > bestSuffix) {
                    bestSuffix = suffix;
                    bestMatch = std::move(candidate);
                }
            }

            if (bestSuffix > 0) {
                metadata = std::move(bestMatch);
                return true;
            }
            return false;
        };
        auto reconnectToActiveSender = [&](const char *reason, bool force) {
            SenderMetadata metadata;
            if (!findReconnectTarget(metadata)) {
                return false;
            }
            if (!force &&
                metadata.name == impl_->activeSenderName &&
                metadata.width == impl_->senderWidth &&
                metadata.height == impl_->senderHeight &&
                metadata.format == impl_->senderFormat) {
                return false;
            }

            receiver->ReleaseReceiver();
            receiver->SetReceiverName(metadata.name.c_str());
            impl_->activeSenderName = metadata.name;
            impl_->senderWidth = metadata.width;
            impl_->senderHeight = metadata.height;
            impl_->senderFormat = metadata.format;
            impl_->pixelBuffer.assign(
                static_cast<size_t>(impl_->senderWidth) *
                    static_cast<size_t>(impl_->senderHeight) * 4,
                0);
            spdlog::info("[SpoutCapture] {} sender='{}' {}x{} format={}",
                         reason,
                         impl_->activeSenderName,
                         impl_->senderWidth,
                         impl_->senderHeight,
                         impl_->senderFormat);
            return true;
        };

        while (capturing_.load(std::memory_order_acquire)) {
            const int targetFps = impl_->targetFps.load(std::memory_order_relaxed);
            const auto frameInterval = std::chrono::milliseconds(std::max(1, 1000 / targetFps));
            const auto capturePeriod = std::chrono::nanoseconds(1000000000LL / targetFps);
            const int reconnectThreshold = std::max(10, targetFps / 2);
            if (targetFps != previousFps) {
                receiveFailureCount = 0;
                textureRouteFailureCount = 0;
                nextCaptureDue = std::chrono::steady_clock::now();
                lastFreshFrame = nextCaptureDue;
                previousFps = targetFps;
            }
            frameWaiter.waitUntil(nextCaptureDue);
            if (!capturing_.load(std::memory_order_acquire)) break;
            if (std::chrono::steady_clock::now() >= nextSenderInfoPoll) {
                nextSenderInfoPoll = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
                if (reconnectToActiveSender("Detected sender metadata change", false)) {
                    receiveFailureCount = 0;
                    lastFreshFrame = std::chrono::steady_clock::now();
                    lastSenderFrame = -1;
                    std::this_thread::sleep_for(frameInterval);
                    continue;
                }
            }

            if (receiver->IsUpdated()) {
                impl_->activeSenderName = receiver->GetSenderName()
                    ? receiver->GetSenderName()
                    : impl_->activeSenderName;
                impl_->senderWidth = receiver->GetSenderWidth();
                impl_->senderHeight = receiver->GetSenderHeight();
                impl_->senderFormat = receiver->GetSenderFormat();
                if (impl_->senderWidth == 0 || impl_->senderHeight == 0) {
                    std::this_thread::sleep_for(frameInterval);
                    continue;
                }
                impl_->pixelBuffer.assign(
                    static_cast<size_t>(impl_->senderWidth) *
                        static_cast<size_t>(impl_->senderHeight) * 4,
                    0);
                spdlog::info("[SpoutCapture] Sender updated sender='{}' {}x{} format={}",
                             impl_->activeSenderName,
                             impl_->senderWidth,
                             impl_->senderHeight,
                             impl_->senderFormat);
                receiveFailureCount = 0;
                lastFreshFrame = std::chrono::steady_clock::now();
                lastSenderFrame = -1;
                std::this_thread::sleep_for(frameInterval);
                continue;
            }

            if (impl_->senderWidth == 0 || impl_->senderHeight == 0 || impl_->pixelBuffer.empty()) {
                std::this_thread::sleep_for(frameInterval);
                continue;
            }

            // The route is chosen per frame, before anything is received. The
            // texture route publishes the sender's pixels on the packer's device
            // and no host bytes at all; the pixel route is the one every build
            // before this used, and stays the fallback.
            //
            // The texture route copies the sender's texture 1:1, so the frame
            // carries the sender's own format, and the packer reads BGRA
            // textures only. A sender publishing anything else (Warudo publishes
            // DXGI_FORMAT_R8G8B8A8_UNORM) must take the pixel route, which is
            // where its conversion happens: Spout's staging copy, asked for
            // BGRA. Taking the texture route there hands the packer a texture it
            // refuses, and that is a dropped frame, not a fallback.
            // shortcut: BGRA senders get the zero-copy route, every other sender
            // the staging copy; teach the packer to swizzle when a non-BGRA
            // sender needs zero-copy to hold the frame budget.
            const bool textureRoute = receiver && impl_->gpuReceiverReady &&
                impl_->textureRouteAllowed && impl_->textureRouteAllowed() &&
                GpuAlphaPacker::acceptsSourceTextureFormat(
                    static_cast<DXGI_FORMAT>(impl_->senderFormat));

            Microsoft::WRL::ComPtr<ID3D11Texture2D> receivedTexture;
            bool received = false;
            {
                // Every receive submits on the packer's immediate context once
                // OpenDirectX11 has adopted its device - the GPU route through
                // ReceiveTexture, and the CPU route through the SDK's own DX11
                // staging copy - and an immediate context is not free-threaded.
                // The packer takes this same lock for its own dispatch.
                std::unique_lock<std::mutex> contextLock;
                if (impl_->gpuReceiverReady && impl_->gpuPacker) {
                    contextLock = std::unique_lock<std::mutex>(impl_->gpuPacker->contextMutex());
                }

                if (textureRoute) {
                    // IsUpdated() only reports the flag a previous receive set;
                    // it does not receive, so this is the receive.
                    received = receiver->ReceiveTexture();
                    ID3D11Texture2D *senderTexture =
                        received ? receiver->GetSenderTexture() : nullptr;
                    if (senderTexture) {
                        // A copy we own: the sender's shared texture is released
                        // and reopened whenever the sender changes, and this
                        // frame outlives the copy below.
                        D3D11_TEXTURE2D_DESC desc{};
                        senderTexture->GetDesc(&desc);
                        desc.Usage = D3D11_USAGE_DEFAULT;
                        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                        desc.CPUAccessFlags = 0;
                        desc.MiscFlags = 0;
                        desc.MipLevels = 1;
                        desc.ArraySize = 1;
                        desc.SampleDesc.Count = 1;
                        desc.SampleDesc.Quality = 0;
                        ID3D11Device *device = impl_->gpuPacker ? impl_->gpuPacker->device() : nullptr;
                        ID3D11DeviceContext *context =
                            impl_->gpuPacker ? impl_->gpuPacker->immediateContext() : nullptr;
                        Microsoft::WRL::ComPtr<ID3D11Texture2D> target;
                        if (device &&
                            SUCCEEDED(device->CreateTexture2D(&desc, nullptr, target.GetAddressOf())) &&
                            copySenderTexture(context,
                                              senderTexture,
                                              target.Get(),
                                              impl_->activeSenderName)) {
                            receivedTexture = std::move(target);
                        } else {
                            received = false;
                        }
                    } else {
                        received = false;
                    }

                    if (!received) {
                        ++textureRouteFailureCount;
                        if (textureRouteFailureCount >= reconnectThreshold) {
                            // Stop paying for a receive that cannot deliver. The
                            // CPU route serves from here on, so the frame counter
                            // below stays the reconnect signal it always was.
                            impl_->gpuReceiverReady = false;
                            spdlog::warn("[SpoutCapture] GPU receive failed {} times in a row; "
                                         "using the CPU route for the rest of this capture",
                                         textureRouteFailureCount);
                        }
                        received = receiver->ReceiveImage(impl_->pixelBuffer.data(), GL_BGRA, false);
                    } else {
                        textureRouteFailureCount = 0;
                    }
                } else {
                    received = receiver &&
                        receiver->ReceiveImage(impl_->pixelBuffer.data(), GL_BGRA, false);
                }
            }
            if (!received) {
                receiveFailureCount++;
                if (receiveFailureCount >= reconnectThreshold) {
                    reconnectToActiveSender("Reconnected", true);
                    receiveFailureCount = 0;
                    lastFreshFrame = std::chrono::steady_clock::now();
                    lastSenderFrame = -1;
                }
                std::this_thread::sleep_for(frameInterval);
                continue;
            }
            receiveFailureCount = 0;

            const long senderFrame = receiver->GetSenderFrame();
            if (senderFrame > 0 && senderFrame == lastSenderFrame) {
                // ReceiveImage reports connection success even when no new
                // sender frame was copied. Retry promptly instead of stamping
                // old pixels as fresh and sleeping another whole frame period.
                if (std::chrono::steady_clock::now() - lastFreshFrame >= std::chrono::seconds(2)) {
                    reconnectToActiveSender("Reconnected stale sender", true);
                    lastFreshFrame = std::chrono::steady_clock::now();
                    lastSenderFrame = -1;
                }
                frameWaiter.waitUntil(std::chrono::steady_clock::now() + std::chrono::milliseconds(1));
                continue;
            }
            lastSenderFrame = senderFrame;
            lastFreshFrame = std::chrono::steady_clock::now();

            CapturedFrame frame;
            frame.width = static_cast<int>(impl_->senderWidth);
            frame.height = static_cast<int>(impl_->senderHeight);
            frame.stride = frame.width * 4;
            frame.timestamp = steadyTimestamp100ns();
            frame.timestampIsSteadyClock = true;
            frame.format = CapturedFrame::Format::BGRA;
            if (receivedTexture) {
                // The received texture's own geometry is the authority on a
                // sender resolution change; senderWidth/Height lag by one frame.
                D3D11_TEXTURE2D_DESC desc{};
                receivedTexture->GetDesc(&desc);
                frame.width = static_cast<int>(desc.Width);
                frame.height = static_cast<int>(desc.Height);
                frame.stride = frame.width * 4;
                // This receiver's own copy of the sender's frame, taken on the
                // packer's device while the sender's access mutex was held.
                // Shared ownership because the sender's shared texture is
                // dropped and reopened whenever the sender changes and this
                // frame is value-copied through the frame queue. `data` stays
                // empty: a consumer that needs the bytes reads them back with
                // GpuAlphaPacker::readbackBgra().
                frame.texture = std::shared_ptr<ID3D11Texture2D>(
                    receivedTexture.Detach(),
                    [](ID3D11Texture2D *texture) {
                        if (texture) {
                            texture->Release();
                        }
                    });
            } else {
                frame.data = impl_->pixelBuffer;
            }

            if (frameCallback_) {
                frame.captureEntryTimestamp = steadyTimestamp100ns();
                frameCallback_(std::move(frame));
            }

            // Use an absolute clock: HoldFps rounds each sleep to milliseconds
            // and reanchors every iteration, allowing source/receiver drift.
            // Do not catch up with a burst after a stopped or slow sender.
            nextCaptureDue = std::max(nextCaptureDue + capturePeriod,
                                      std::chrono::steady_clock::now());
        }

        receiver->ReleaseReceiver();
        if (impl_->gpuReceiverReady) {
            // Releases the SDK's own DX11 resources and flushes the immediate
            // context. It releases the device only when the SDK created it
            // (spoutDX::CloseDirectX11 checks m_bClassDevice), so ours survives.
            std::unique_lock<std::mutex> contextLock;
            if (impl_->gpuPacker) {
                contextLock = std::unique_lock<std::mutex>(impl_->gpuPacker->contextMutex());
            }
            receiver->CloseDirectX11();
            impl_->gpuReceiverReady = false;
        }
        receiver->CloseOpenGL();
        receiver->Release();
        spdlog::info("[SpoutCapture] Stopped");
    });

    bool initSucceeded = false;
    {
        std::unique_lock<std::mutex> lock(impl_->initMutex);
        if (!impl_->initCV.wait_for(lock, std::chrono::seconds(5), [this]() {
                return impl_->initDone;
            })) {
            spdlog::warn("[SpoutCapture] Timed out waiting for Spout receiver initialization");
        }
        initSucceeded = impl_->initSucceeded;
    }
    if (!initSucceeded) {
        capturing_.store(false, std::memory_order_release);
        if (impl_->captureThread.joinable()) {
            impl_->captureThread.join();
        }
        return false;
    }

    return true;
#endif
}

void SpoutCapture::stopCapture() {
    const bool wasCapturing = capturing_.exchange(false, std::memory_order_acq_rel);
#if !defined(_WIN32) || !defined(VERSUS_USE_SPOUT)
    (void)wasCapturing;
    return;
#else
    if (!wasCapturing && !impl_->captureThread.joinable()) {
        return;
    }

    if (impl_->captureThread.joinable()) {
        impl_->captureThread.join();
    }
    impl_->pixelBuffer.clear();
    impl_->activeSenderName.clear();
    impl_->senderWidth = 0;
    impl_->senderHeight = 0;
    impl_->senderFormat = 0;
    impl_->gpuReceiverReady = false;
#endif
}

bool SpoutCapture::isCapturing() const {
    return capturing_.load(std::memory_order_acquire);
}

void SpoutCapture::setFrameRate(int fps) {
#if defined(_WIN32) && defined(VERSUS_USE_SPOUT)
    // Only the capture thread calls the Spout SDK; control threads update the target.
    impl_->targetFps.store(std::clamp(fps, 1, 120), std::memory_order_relaxed);
#else
    (void)fps;
#endif
}

void SpoutCapture::setFrameCallback(FrameCallback cb) {
    frameCallback_ = std::move(cb);
}

void SpoutCapture::setGpuPacker(GpuAlphaPacker *packer, std::function<bool()> textureRouteAllowed) {
#if defined(_WIN32) && defined(VERSUS_USE_SPOUT)
    // Set before startCapture(): the capture thread reads both without a lock,
    // ordered by the thread's creation.
    impl_->gpuPacker = packer;
    impl_->textureRouteAllowed = std::move(textureRouteAllowed);
#else
    (void)packer;
    (void)textureRouteAllowed;
#endif
}

}  // namespace versus::video
