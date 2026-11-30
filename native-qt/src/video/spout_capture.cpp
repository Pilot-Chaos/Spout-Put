#include "versus/video/spout_capture.h"
#include "versus/video/frame_waiter.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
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
                       const std::string &senderName,
                       bool *accessBlocked = nullptr) {
    if (accessBlocked) {
        *accessBlocked = false;
    }
    if (!context || !senderTexture || !target) {
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> keyedMutex;
    if (SUCCEEDED(senderTexture->QueryInterface(IID_PPV_ARGS(keyedMutex.GetAddressOf())))) {
        const HRESULT acquired = keyedMutex->AcquireSync(0, kSpoutAccessTimeoutMs);
        if (acquired != S_OK) {
            if (accessBlocked) {
                *accessBlocked = true;
            }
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
        if (accessBlocked) {
            *accessBlocked = true;
        }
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
    // Stall policy and the two clocks the application's stop decision needs.
    // Written before startCapture(), read on the capture thread; the clocks are
    // atomics because the application polls them from its maintenance thread.
    SpoutStallPolicy stallPolicy = kDefaultSpoutStallPolicy;
    std::atomic<int64_t> lastFreshFrameMs{0};
    std::atomic<int64_t> lastSuccessfulReadMs{0};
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

    // The texture route copies the sender's frame GPU->GPU into a texture this
    // receiver owns. Window and Camera already reuse four such surfaces; this is
    // the same pool, so a steady stream does not create and release a full-frame
    // texture every tick. Capture-thread only.
    static constexpr std::size_t kTexturePoolSlots = 4;
    std::array<std::shared_ptr<ID3D11Texture2D>, kTexturePoolSlots> texturePool;
    UINT texturePoolWidth = 0;
    UINT texturePoolHeight = 0;
    DXGI_FORMAT texturePoolFormat = DXGI_FORMAT_UNKNOWN;

    void resetTexturePool() {
        for (auto &slot : texturePool) {
            slot.reset();
        }
        texturePoolWidth = 0;
        texturePoolHeight = 0;
        texturePoolFormat = DXGI_FORMAT_UNKNOWN;
    }

    static std::shared_ptr<ID3D11Texture2D> createPooledTexture(
        ID3D11Device *device,
        UINT width,
        UINT height,
        DXGI_FORMAT format) {
        if (device == nullptr || width == 0 || height == 0) {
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
        if (FAILED(device->CreateTexture2D(&desc, nullptr, &raw)) || raw == nullptr) {
            return {};
        }
        return std::shared_ptr<ID3D11Texture2D>(raw, [](ID3D11Texture2D *texture) {
            if (texture) {
                texture->Release();
            }
        });
    }

    // First free slot, or a new unpooled texture when every slot is still held
    // downstream: an in-flight consumer must never see its surface rewritten.
    std::shared_ptr<ID3D11Texture2D> acquirePooledTexture(
        ID3D11Device *device,
        UINT width,
        UINT height,
        DXGI_FORMAT format) {
        if (texturePoolWidth != width || texturePoolHeight != height ||
            texturePoolFormat != format) {
            resetTexturePool();
            texturePoolWidth = width;
            texturePoolHeight = height;
            texturePoolFormat = format;
        }
        for (auto &slot : texturePool) {
            if (!slot) {
                slot = createPooledTexture(device, width, height, format);
                return slot;
            }
            if (slot.use_count() == 1) {
                return slot;
            }
        }
        return createPooledTexture(device, width, height, format);
    }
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
    impl_->resetTexturePool();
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
            // Frame counting is opt-in on the receiving side too: without it
            // GetSenderFrame() stays 0, so a slow sender and a stalled one are
            // indistinguishable (and the sender's access-mutex probe is the only
            // wedge signal left). Senders that do not count still report 0,
            // which the loop treats as "cannot tell", never as a stall.
            receiver->SetFrameCount(true);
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
        auto lastReconnectAttempt = nextCaptureDue;
        std::optional<CapturedFrame> lastGoodFrame;
        bool stallLogged = false;
        auto lastStallLog = nextCaptureDue;
        const auto steadyNowMs = []() {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                .count();
        };
        impl_->lastFreshFrameMs.store(steadyNowMs(), std::memory_order_relaxed);
        impl_->lastSuccessfulReadMs.store(steadyNowMs(), std::memory_order_relaxed);
        // A sender that stops updating and a sender that is wedged look the same
        // to ReceiveTexture ("no new frame"). The access mutex is what separates
        // them: a wedged sender's mutex stays held, a paused one is free.
        auto senderAccessMutexHeld = [&]() {
            const std::string mutexName = impl_->activeSenderName + "_SpoutAccessMutex";
            HANDLE accessMutex = OpenMutexA(SYNCHRONIZE, FALSE, mutexName.c_str());
            if (!accessMutex) {
                return false;
            }
            const DWORD result = WaitForSingleObject(accessMutex, kSpoutAccessTimeoutMs);
            if (result == WAIT_OBJECT_0) {
                ReleaseMutex(accessMutex);
            }
            CloseHandle(accessMutex);
            return result != WAIT_OBJECT_0;
        };
        auto emitHeldFrame = [&]() {
            if (!lastGoodFrame) {
                return;
            }
            if (std::chrono::steady_clock::now() - lastFreshFrame <
                impl_->stallPolicy.holdLastFrameAfter) {
                return;
            }
            CapturedFrame held = *lastGoodFrame;
            held.timestamp = steadyTimestamp100ns();
            held.timestampIsSteadyClock = true;
            held.captureEntryTimestamp = steadyTimestamp100ns();
            if (frameCallback_) {
                frameCallback_(std::move(held));
            }
        };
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
            receiver->SetFrameCount(true);
            impl_->activeSenderName = metadata.name;
            impl_->senderWidth = metadata.width;
            impl_->senderHeight = metadata.height;
            impl_->senderFormat = metadata.format;
            impl_->resetTexturePool();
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
            // carries the sender's own format. The packer samples a typed view and
            // therefore reads either 32-bit order (BGRA or RGBA - Warudo publishes
            // DXGI_FORMAT_R8G8B8A8_UNORM), and converts to BGRA at the one place it
            // crosses to host bytes. A sender publishing any other format takes the
            // pixel route, which is where Spout's staging copy does the conversion:
            // asking it for BGRA. Taking the texture route there hands the packer a
            // texture it refuses, and that is a dropped frame, not a fallback.
            //
            // This used to send every non-BGRA sender down the pixel route, which
            // costs a full-frame host copy per frame and was the page-fault storm
            // measured live in 2026-11. The RGBA order now rides the texture route.
            // shortcut: only the two 32-bit orders get the zero-copy route; a wider
            // sender (10-bit) still takes the staging copy until the packer's
            // addressing is widened.
            const bool textureRoute = receiver && impl_->gpuReceiverReady &&
                impl_->textureRouteAllowed && impl_->textureRouteAllowed() &&
                GpuAlphaPacker::acceptsSourceTextureFormat(
                    static_cast<DXGI_FORMAT>(impl_->senderFormat));

            std::shared_ptr<ID3D11Texture2D> receivedTexture;
            bool received = false;
            bool readable = false;
            bool noNewFrame = false;
            bool accessBlocked = false;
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
                    const bool updated = receiver->ReceiveTexture();
                    if (!updated) {
                        // No new sender frame. The sender is readable; copying
                        // the previous pixels and stamping them fresh would
                        // double a slow sender up to the capture rate. A held
                        // access mutex is the exception: the sender is wedged.
                        if (senderAccessMutexHeld()) {
                            readable = false;
                        } else {
                            readable = true;
                            noNewFrame = true;
                        }
                    } else {
                        ID3D11Texture2D *senderTexture = receiver->GetSenderTexture();
                        if (senderTexture) {
                            // A copy we own: the sender's shared texture is released
                            // and reopened whenever the sender changes, and this
                            // frame outlives the copy below. The copy comes from a
                            // four-slot pool, so a steady stream does not allocate a
                            // full-frame texture every tick.
                            D3D11_TEXTURE2D_DESC desc{};
                            senderTexture->GetDesc(&desc);
                            ID3D11Device *device = impl_->gpuPacker ? impl_->gpuPacker->device() : nullptr;
                            ID3D11DeviceContext *context =
                                impl_->gpuPacker ? impl_->gpuPacker->immediateContext() : nullptr;
                            std::shared_ptr<ID3D11Texture2D> target = impl_->acquirePooledTexture(
                                device, desc.Width, desc.Height, desc.Format);
                            if (target &&
                                copySenderTexture(context,
                                                  senderTexture,
                                                  target.get(),
                                                  impl_->activeSenderName,
                                                  &accessBlocked)) {
                                receivedTexture = std::move(target);
                                received = true;
                                readable = true;
                            }
                        }

                        if (!received) {
                            if (accessBlocked) {
                                // The sender's access mutex is held: a wedged
                                // sender. The CPU route reads the same shared
                                // memory and would hand back a stale or zeroed
                                // buffer, which is the green/garbage frame this
                                // path exists to prevent. Hold instead.
                                readable = false;
                            } else {
                                // A texture-route failure that is not the lock:
                                // fall back to the CPU copy for this frame.
                                received = receiver->ReceiveImage(impl_->pixelBuffer.data(), GL_BGRA, false);
                                readable = received;
                            }

                            if (!received && !accessBlocked) {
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
                            } else if (received) {
                                textureRouteFailureCount = 0;
                            }
                        } else {
                            textureRouteFailureCount = 0;
                        }
                    }
                } else {
                    // The CPU route cannot see the sender's mutex through
                    // ReceiveImage, which reports success on a stale copy; probe
                    // it directly so a wedged sender is not read as readable.
                    if (senderAccessMutexHeld()) {
                        received = false;
                        readable = false;
                    } else {
                        received = receiver &&
                            receiver->ReceiveImage(impl_->pixelBuffer.data(), GL_BGRA, false);
                        readable = received;
                    }
                }
            }
            if (readable) {
                impl_->lastSuccessfulReadMs.store(steadyNowMs(), std::memory_order_relaxed);
            }
            if (!received) {
                if (!noNewFrame && !readable) {
                    receiveFailureCount++;
                    if (receiveFailureCount >= reconnectThreshold &&
                        std::chrono::steady_clock::now() - lastReconnectAttempt >=
                            std::chrono::seconds(1)) {
                        reconnectToActiveSender("Reconnected", true);
                        receiveFailureCount = 0;
                        lastReconnectAttempt = std::chrono::steady_clock::now();
                    }
                    // One line at onset, then one per policy interval: a wedged
                    // sender fails at the receive rate and must not flood the
                    // log while the app holds its last frame.
                    const auto now = std::chrono::steady_clock::now();
                    if (!stallLogged || now - lastStallLog >= impl_->stallPolicy.logInterval) {
                        spdlog::warn("[SpoutCapture] Sender '{}' is not readable (access mutex held); "
                                     "holding the last frame",
                                     impl_->activeSenderName);
                        stallLogged = true;
                        lastStallLog = now;
                    }
                }
                emitHeldFrame();
                std::this_thread::sleep_for(frameInterval);
                continue;
            }
            receiveFailureCount = 0;

            const long senderFrame = receiver->GetSenderFrame();
            if (senderFrame > 0 && senderFrame == lastSenderFrame) {
                // Readable but no new sender frame (slow or paused sender). Do
                // not stamp the previous pixels as fresh; the hold threshold
                // decides whether they are re-emitted.
                noNewFrame = true;
            }
            if (noNewFrame) {
                if (std::chrono::steady_clock::now() -
                        std::max(lastFreshFrame, lastReconnectAttempt) >=
                    std::chrono::seconds(2)) {
                    reconnectToActiveSender("Reconnected stale sender", true);
                    lastReconnectAttempt = std::chrono::steady_clock::now();
                    // Keep the previous frame id: a reconnect must not look like
                    // a fresh frame, or the stall clock would never elapse.
                }
                emitHeldFrame();
                frameWaiter.waitUntil(std::chrono::steady_clock::now() + std::chrono::milliseconds(1));
                continue;
            }
            lastSenderFrame = senderFrame;
            lastFreshFrame = std::chrono::steady_clock::now();
            impl_->lastFreshFrameMs.store(steadyNowMs(), std::memory_order_relaxed);
            if (stallLogged) {
                spdlog::info("[SpoutCapture] Sender '{}' is readable again", impl_->activeSenderName);
                stallLogged = false;
            }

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
                frame.texture = std::move(receivedTexture);
            } else {
                frame.data = impl_->pixelBuffer;
            }

            // The held frame is this one: the last frame the sender actually
            // produced. On a wedge the loop re-emits it instead of the stale or
            // zeroed buffer a blocked read would hand back.
            lastGoodFrame = frame;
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
    impl_->resetTexturePool();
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

void SpoutCapture::setStallPolicy(const SpoutStallPolicy &policy) {
    impl_->stallPolicy = policy;
}

SpoutStallPolicy SpoutCapture::stallPolicy() const {
    return impl_->stallPolicy;
}

std::chrono::milliseconds SpoutCapture::freshFrameAge() const {
    const int64_t last = impl_->lastFreshFrameMs.load(std::memory_order_relaxed);
    if (last == 0) {
        return std::chrono::milliseconds(0);
    }
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
    return std::chrono::milliseconds(std::max<int64_t>(0, now - last));
}

std::chrono::milliseconds SpoutCapture::successfulReadAge() const {
    const int64_t last = impl_->lastSuccessfulReadMs.load(std::memory_order_relaxed);
    if (last == 0) {
        return std::chrono::milliseconds(0);
    }
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
    return std::chrono::milliseconds(std::max<int64_t>(0, now - last));
}

SpoutStallStop spoutStallStopReason(std::chrono::milliseconds freshAge,
                                    std::chrono::milliseconds readAge,
                                    const SpoutStallPolicy &policy) {
    // Unreadable first: a held access mutex also stops fresh frames, so the
    // shorter unreadable window is the accurate diagnosis when both elapsed.
    if (readAge >= policy.unreadableStopAfter) {
        return SpoutStallStop::Unreadable;
    }
    if (freshAge >= policy.readableStopAfter) {
        return SpoutStallStop::Readable;
    }
    return SpoutStallStop::None;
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
