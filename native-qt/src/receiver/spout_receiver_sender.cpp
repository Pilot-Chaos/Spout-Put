// SpoutDX sender wrapper (receiver plan Task 8).
//
// One sender per card, published under the exact requested name, from a dedicated thread. The three
// rules this file exists to enforce, all from .research/0.3-receiver/spoutdx-sender-plan.md:
//
//   1. The name is the requested name. Spout silently renames a colliding sender to `<name>_1`, and
//      the card's Streamlabs source is pinned to the requested name, so a suffix is a card failure:
//      nameAccepted() goes false and every later send()/clear() refuses.
//   2. No send after release. SpoutDX::ReleaseSender() zeroes the internal name, so a stray
//      SendTexture would re-register a sender under the executable name; close() stops the thread
//      first and refuses afterwards.
//   3. The clear is held, not sampled. A consumer keeps the shared texture it opened and only
//      re-reads it on its own poll, so the last published frame must be all-zero for a full window.
//
// Publishing happens on the sender thread because SendTexture takes the consumer's named access
// mutex and can block for up to 67 ms, and because it returns true even when the copy was skipped.

#include "versus/receiver/spout_receiver_sender.h"

#include "versus/receiver/spout_sender_names.h"

#include <SpoutDX.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

namespace versus::receiver {

namespace {

// Publish cadence for the clear window: 60 fps, so a 1 s hold is about 60 frames. Content frames are
// published as soon as they are handed over; this is only how often the thread wakes up while idle
// or clearing.
constexpr int kTickMs = 16;

// A SendTexture that keeps failing is a failed card, not a hiccup: the sender thread knows before the
// caller does (send() only queues), and without this a Live card could have no registered sender at
// all. 30 consecutive failures is ~0.5 s at 60 fps.
constexpr int kFatalSendFailures = 30;

}  // namespace

struct SpoutReceiverSender::Impl {
    struct Frame {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        int x = 0;
        int y = 0;
        int width = 0;
        int height = 0;
        std::uint64_t sequence = 0;
    };

    std::unique_ptr<spoutDX> sender;
    ID3D11Device *device = nullptr;

    std::thread thread;
    // Guards every member close() tears down, so a concurrent send()/clear()/device() never observes
    // a half-released sender. Mutable because device() is const.
    mutable std::mutex mutex;
    std::condition_variable wake;      // thread waits here
    std::condition_variable consumed;  // send() waits here for the previous frame

    Frame pending;
    bool hasPending = false;
    std::uint64_t published = 0;
    std::uint64_t consumedSequence = 0;

    bool running = false;
    bool stop = false;

    bool clearing = false;
    int clearingWidth = 0;
    int clearingHeight = 0;
    std::chrono::steady_clock::time_point clearUntil;
    std::chrono::steady_clock::time_point nextClearAt;
    // Per clear window: zero frames actually accepted by SpoutDX, and clear attempts that failed
    // (zero texture not creatable, or SendTexture refused). clear() reports success only when at
    // least one zero frame reached the sender and the sender is still healthy (review t3 #3).
    std::uint64_t clearZeroFrames = 0;
    std::uint64_t clearZeroFailures = 0;

    // Owned by the sender thread once it starts; released in close() after the join.
    ID3D11Texture2D *zero = nullptr;
    int zeroWidth = 0;
    int zeroHeight = 0;

    std::string requested;
    std::string registered;
    bool accepted = false;
    bool mismatch = false;
    // Why the last send()/clear() refused; None once a frame is accepted. Guarded by mutex.
    SendRefusal refusal = SendRefusal::None;

    std::atomic<std::uint64_t> submitted{0};
    std::atomic<std::uint64_t> rejected{0};

    // SendTexture outcomes, which send() cannot see because it only queues the frame.
    std::uint64_t consecutiveSendFailures = 0;
    bool sendFailed = false;
    // GetName() reports the requested name even when the shared-memory sender list never got it, so
    // the sender is verified against Spout's own read-only list every 30 frames (~2x/s at 60 fps).
    int registrationChecks = 0;
    int missingChecks = 0;
    bool notRegistered = false;
    // Other Spout consumers (OBS's plugin polls GetSenderCount()) delete a live name when their
    // getSharedInfo() check fails for one tick. Re-register under the same name instead of failing
    // the card, so the OBS source reconnects on its next poll.
    int reRegisterAttempts = 0;

    // Runs on the sender thread. Everything that touches SpoutDX or the device context happens here,
    // except the open/close setup, which happens before the thread starts and after it is joined.
    void run();
    void verifyRegistration();
    bool ensureZeroTexture(int width, int height);
    void recordName();
};

bool SpoutReceiverSender::Impl::ensureZeroTexture(int width, int height)
{
    if (zero != nullptr && zeroWidth == width && zeroHeight == height) {
        return true;
    }
    if (zero != nullptr) {
        zero->Release();
        zero = nullptr;
    }

    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    if (FAILED(device->CreateTexture2D(&desc, nullptr, &zero)) || zero == nullptr) {
        return false;
    }
    std::vector<std::uint8_t> zeros(static_cast<std::size_t>(width) *
                                        static_cast<std::size_t>(height) * 4u,
                                    0);
    ID3D11DeviceContext *context = nullptr;
    device->GetImmediateContext(&context);
    if (context == nullptr) {
        zero->Release();
        zero = nullptr;
        return false;
    }
    context->UpdateSubresource(zero, 0, nullptr, zeros.data(), static_cast<UINT>(width) * 4u, 0);
    context->Release();

    zeroWidth = width;
    zeroHeight = height;
    return true;
}

void SpoutReceiverSender::Impl::recordName()
{
    const char *name = sender->GetName();
    if (name == nullptr || name[0] == '\0') {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex);
    registered = name;
    if (requested == registered) {
        accepted = true;
    } else {
        // Spout appended `_N` because the name was taken. Publishing under it would leave the
        // card's pinned Streamlabs source empty, so this is a failure the caller must report.
        mismatch = true;
    }
}

void SpoutReceiverSender::Impl::verifyRegistration()
{
    if (notRegistered) {
        return;
    }
    ++registrationChecks;
    if ((registrationChecks % 30) != 0) {
        return;
    }
    const std::vector<std::string> names = readSpoutSenderNames();
    if (std::find(names.begin(), names.end(), requested) != names.end()) {
        missingChecks = 0;
        reRegisterAttempts = 0;
        return;
    }
    // Absent for three consecutive checks (~1.5 s at 60 fps) is a purge, not a torn read.
    ++missingChecks;
    if (missingChecks < 3) {
        return;
    }
    if (reRegisterAttempts < 3) {
        // ReleaseSender zeroes SpoutDX's internal name, so set it again before the next SendTexture
        // recreates the sender and republishes the registration.
        ++reRegisterAttempts;
        sender->ReleaseSender();
        sender->SetSenderName(requested.c_str());
        sender->SetSenderFormat(DXGI_FORMAT_B8G8R8A8_UNORM);
        missingChecks = 0;
        return;
    }
    // Three re-registrations in a row still did not stick: this is a dead card, not a quiet sender.
    std::lock_guard<std::mutex> lock(mutex);
    notRegistered = true;
    refusal = SendRefusal::NotRegistered;
}

void SpoutReceiverSender::Impl::run()
{
    for (;;) {
        Frame frame;
        bool haveFrame = false;
        bool clearNow = false;
        int clearWidth = 0;
        int clearHeight = 0;

        {
            std::unique_lock<std::mutex> lock(mutex);
            for (;;) {
                if (stop) {
                    return;
                }
                if (hasPending) {
                    frame = std::move(pending);
                    pending = Frame();
                    hasPending = false;
                    haveFrame = true;
                    break;
                }
                const auto now = std::chrono::steady_clock::now();
                if (clearing) {
                    if (now >= clearUntil) {
                        clearing = false;
                    } else if (now >= nextClearAt) {
                        clearNow = true;
                        clearWidth = clearingWidth;
                        clearHeight = clearingHeight;
                        nextClearAt = now + std::chrono::milliseconds(kTickMs);
                        break;
                    } else {
                        wake.wait_until(lock, nextClearAt, [this] {
                            return stop || hasPending || !clearing;
                        });
                        continue;
                    }
                }
                wake.wait_for(lock, std::chrono::milliseconds(kTickMs), [this] {
                    return stop || hasPending || clearing;
                });
            }
        }

        if (haveFrame) {
            const bool ok = sender->SendTexture(frame.texture.Get(), static_cast<unsigned>(frame.x),
                                                static_cast<unsigned>(frame.y),
                                                static_cast<unsigned>(frame.width),
                                                static_cast<unsigned>(frame.height));
            frame.texture.Reset();
            if (ok) {
                submitted.fetch_add(1);
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    consecutiveSendFailures = 0;
                    if (refusal == SendRefusal::SendFailed) {
                        refusal = SendRefusal::None;
                    }
                }
                // Outside the lock: it reads Spout's sender list and may take the mutex itself.
                verifyRegistration();
            } else {
                rejected.fetch_add(1);
                std::lock_guard<std::mutex> lock(mutex);
                ++consecutiveSendFailures;
                if (!sendFailed && consecutiveSendFailures >= kFatalSendFailures) {
                    sendFailed = true;
                    refusal = SendRefusal::SendFailed;
                }
            }
            recordName();
            {
                std::lock_guard<std::mutex> lock(mutex);
                consumedSequence = frame.sequence;
            }
            consumed.notify_all();
        } else if (clearNow) {
            if (ensureZeroTexture(clearWidth, clearHeight)) {
                const bool ok = sender->SendTexture(zero, 0u, 0u, static_cast<unsigned>(clearWidth),
                                                    static_cast<unsigned>(clearHeight));
                if (ok) {
                    submitted.fetch_add(1);
                    std::lock_guard<std::mutex> lock(mutex);
                    ++clearZeroFrames;
                    consecutiveSendFailures = 0;
                    if (refusal == SendRefusal::SendFailed) {
                        refusal = SendRefusal::None;
                    }
                } else {
                    rejected.fetch_add(1);
                    std::lock_guard<std::mutex> lock(mutex);
                    ++clearZeroFailures;
                    // A device loss makes zero-frame sends fail too; count them toward the same
                    // fatal bar as content frames so the card can report the dead sender.
                    ++consecutiveSendFailures;
                    if (!sendFailed && consecutiveSendFailures >= kFatalSendFailures) {
                        sendFailed = true;
                        refusal = SendRefusal::SendFailed;
                    }
                }
                recordName();
            } else {
                rejected.fetch_add(1);
                std::lock_guard<std::mutex> lock(mutex);
                ++clearZeroFailures;
            }
        }
    }
}

SpoutReceiverSender::SpoutReceiverSender() : d_(std::make_unique<Impl>()) {}

SpoutReceiverSender::~SpoutReceiverSender() { close(); }

bool SpoutReceiverSender::open(const std::string &name, ID3D11Device *device, int width, int height)
{
    if (name.empty() || device == nullptr || width <= 0 || height <= 0) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(d_->mutex);
        if (d_->running) {
            return false;
        }
    }

    // The worker's device, not one of ours: SpoutDX adopts the pointer and takes its own reference
    // to the immediate context (released again in CloseDirectX11), so nothing here owns it.
    auto sender = std::make_unique<spoutDX>();
    if (!sender->OpenDirectX11(device)) {
        return false;
    }
    sender->SetSenderName(name.c_str());
    sender->SetSenderFormat(DXGI_FORMAT_B8G8R8A8_UNORM);

    {
        std::lock_guard<std::mutex> lock(d_->mutex);
        if (d_->running) {
            return false;
        }
        d_->sender = std::move(sender);
        d_->device = device;
        d_->refusal = SendRefusal::None;
        d_->requested = name;
        d_->registered.clear();
        d_->accepted = false;
        d_->mismatch = false;
        d_->hasPending = false;
        d_->published = 0;
        d_->consumedSequence = 0;
        d_->consecutiveSendFailures = 0;
        d_->sendFailed = false;
        d_->registrationChecks = 0;
        d_->missingChecks = 0;
        d_->notRegistered = false;
        d_->reRegisterAttempts = 0;
        d_->clearing = false;
        d_->submitted.store(0);
        d_->rejected.store(0);
        d_->stop = false;
        d_->running = true;
        d_->thread = std::thread(&Impl::run, d_.get());
    }

    return true;
}

bool SpoutReceiverSender::send(ID3D11Texture2D *texture, int x, int y, int width, int height)
{
    std::unique_lock<std::mutex> lock(d_->mutex);
    if (texture == nullptr || width <= 0 || height <= 0) {
        d_->rejected.fetch_add(1);
        d_->refusal = SendRefusal::BadRectangle;
        return false;
    }
    if (!d_->running || d_->stop) {
        d_->rejected.fetch_add(1);
        d_->refusal = SendRefusal::Closed;
        return false;
    }
    if (d_->mismatch) {
        d_->rejected.fetch_add(1);
        d_->refusal = SendRefusal::NameRejected;
        return false;
    }

    // One frame in flight: the caller may reuse the texture once the previous frame was consumed.
    d_->consumed.wait(lock, [this] {
        return d_->stop || d_->consumedSequence == d_->published;
    });
    if (d_->stop || !d_->running) {
        d_->rejected.fetch_add(1);
        d_->refusal = SendRefusal::Closed;
        return false;
    }
    if (d_->mismatch) {
        d_->rejected.fetch_add(1);
        d_->refusal = SendRefusal::NameRejected;
        return false;
    }
    if (d_->sendFailed) {
        d_->rejected.fetch_add(1);
        d_->refusal = SendRefusal::SendFailed;
        return false;
    }
    if (d_->notRegistered) {
        d_->rejected.fetch_add(1);
        d_->refusal = SendRefusal::NotRegistered;
        return false;
    }

    // CopySubresourceRegion is only valid inside one device.
    ID3D11Device *textureDevice = nullptr;
    texture->GetDevice(&textureDevice);
    const bool sameDevice = textureDevice == d_->device;
    if (textureDevice != nullptr) {
        textureDevice->Release();
    }
    if (!sameDevice) {
        d_->rejected.fetch_add(1);
        d_->refusal = SendRefusal::ForeignDevice;
        return false;
    }

    d_->pending.texture = texture;
    d_->pending.x = x;
    d_->pending.y = y;
    d_->pending.width = width;
    d_->pending.height = height;
    d_->pending.sequence = ++d_->published;
    d_->hasPending = true;
    d_->clearing = false;
    d_->refusal = SendRefusal::None;
    d_->wake.notify_all();
    return true;
}

bool SpoutReceiverSender::clearAsync(int width, int height)
{
    std::unique_lock<std::mutex> lock(d_->mutex);
    if (width <= 0 || height <= 0) {
        d_->rejected.fetch_add(1);
        d_->refusal = SendRefusal::BadRectangle;
        return false;
    }
    if (!d_->running || d_->stop) {
        d_->rejected.fetch_add(1);
        d_->refusal = SendRefusal::Closed;
        return false;
    }
    if (d_->mismatch) {
        d_->rejected.fetch_add(1);
        d_->refusal = SendRefusal::NameRejected;
        return false;
    }
    if (d_->sendFailed) {
        d_->rejected.fetch_add(1);
        d_->refusal = SendRefusal::SendFailed;
        return false;
    }
    if (d_->notRegistered) {
        d_->rejected.fetch_add(1);
        d_->refusal = SendRefusal::NotRegistered;
        return false;
    }
    // A clear replaces content: nothing that was queued before it may land after it.
    //
    // Discarding the pending frame must also release the send() that queued it. send() waits for
    // consumedSequence == published before it publishes, and only the sender thread advances
    // consumedSequence - by consuming a frame. A frame dropped here never reaches that thread, so
    // without this the bookkeeping stays one behind and the next send() waits for a consumption
    // that cannot happen: the deadlock this guard closes.
    if (d_->hasPending) {
        d_->consumedSequence = d_->published;
        d_->consumed.notify_all();
    }
    d_->pending = Impl::Frame();
    d_->hasPending = false;
    d_->clearing = true;
    d_->clearingWidth = width;
    d_->clearingHeight = height;
    d_->clearZeroFrames = 0;
    d_->clearZeroFailures = 0;
    const auto now = std::chrono::steady_clock::now();
    d_->clearUntil = now + std::chrono::milliseconds(kClearHoldMs);
    d_->nextClearAt = now;
    d_->wake.notify_all();
    return true;
}

bool SpoutReceiverSender::clear(int width, int height)
{
    if (!clearAsync(width, height)) {
        return false;
    }

    // Wait out the window. The sender thread does the publishing; this loop only watches for a stop,
    // a rejected name, or a failed/unregistered sender so those are not waited out.
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(d_->mutex);
            if (d_->stop || d_->mismatch || d_->sendFailed || d_->notRegistered ||
                std::chrono::steady_clock::now() >= d_->clearUntil) {
                d_->clearing = false;
                // A hold window that published no zero frame - or a sender that has failed or lost
                // its registration - is a failed clear, not a silently wrapped one (review t3 #3).
                return !d_->stop && !d_->mismatch && !d_->sendFailed && !d_->notRegistered &&
                       d_->clearZeroFrames > 0;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

void SpoutReceiverSender::close()
{
    std::thread thread;
    {
        std::unique_lock<std::mutex> lock(d_->mutex);
        if (!d_->running) {
            return;
        }
        d_->stop = true;
        d_->running = false;
        d_->pending = Impl::Frame();
        d_->hasPending = false;
        d_->clearing = false;
        d_->wake.notify_all();
        d_->consumed.notify_all();
        thread = std::move(d_->thread);
    }

    // Join without the mutex: the sender thread takes it to observe `stop`, so holding it here would
    // deadlock the two.
    if (thread.joinable()) {
        thread.join();
    }

    // Teardown runs under the same mutex send()/clear()/device() use. The thread is gone, so these
    // writes cannot race the publisher; the lock is what keeps a concurrent send()/clear() caller
    // from reading a half-released device or texture. Releasing the registration before the device
    // matters too: destroying the device first would leave a name pointing at a dead texture.
    std::lock_guard<std::mutex> lock(d_->mutex);
    if (d_->sender) {
        d_->sender->ReleaseSender();
        if (d_->zero != nullptr) {
            d_->zero->Release();
            d_->zero = nullptr;
        }
        d_->sender->CloseDirectX11();
        d_->sender.reset();
    }
    d_->device = nullptr;
    d_->zeroWidth = 0;
    d_->zeroHeight = 0;
    d_->requested.clear();
    d_->registered.clear();
    d_->accepted = false;
    d_->mismatch = false;
}

std::string SpoutReceiverSender::name() const
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    if (!d_->running) {
        return std::string();
    }
    return d_->registered.empty() ? d_->requested : d_->registered;
}

bool SpoutReceiverSender::nameAccepted() const
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    return d_->accepted && !d_->mismatch;
}

ID3D11Device *SpoutReceiverSender::device() const
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    return d_->device;
}

std::uint64_t SpoutReceiverSender::framesSubmitted() const { return d_->submitted.load(); }

std::uint64_t SpoutReceiverSender::framesRejected() const { return d_->rejected.load(); }

SendRefusal SpoutReceiverSender::lastSendRefusal() const
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    return d_->refusal;
}

}  // namespace versus::receiver
