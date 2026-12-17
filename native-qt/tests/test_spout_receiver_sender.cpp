// SpoutDX sender wrapper tests (receiver plan Task 8).
//
// These are the acceptance tests for SpoutReceiverSender: the requested name is the registered name,
// the sub-rectangle send publishes only the region it is given, alpha survives, clear() holds
// all-zero frames for the full window, a colliding name is rejected rather than renamed to `_1`, and
// close() releases the registration so a later send cannot resurrect it.
//
// The observation side is a second SpoutDX instance used as a receiver, the same SDK the product's
// capture path uses, and it reads pixels back through the receiver's own class texture. Two devices
// on purpose: the sender owns its device, the receiver opens the shared handle across devices like
// any consumer would.
//
// These tests publish real Spout senders, so the process must run from a path outside D:\Projects:
// that tree blocks the Spout sender registry and every open() would fail there.

#include <QtTest/QtTest>

#include <QString>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include <d3d11.h>

#include "versus/receiver/spout_receiver_sender.h"

#include <SpoutDX.h>

using namespace versus::receiver;

namespace {

constexpr int kDisplayWidth = 64;
constexpr int kDisplayHeight = 64;
constexpr int kPackedWidth = kDisplayWidth * 2;  // SBS: colour left, alpha mask right

// Colour of the right (alpha-mask) half. It must never reach the receiver: the sender publishes the
// left W region only, so seeing this colour means the whole packed frame was sent.
constexpr std::uint8_t kMaskHalfCode = 0xF0;

void setPixel(std::vector<std::uint8_t> &bytes, int width, int x, int y, std::uint8_t b,
              std::uint8_t g, std::uint8_t r, std::uint8_t a)
{
    const std::size_t index = (static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
                               static_cast<std::size_t>(x)) * 4u;
    bytes[index + 0] = b;
    bytes[index + 1] = g;
    bytes[index + 2] = r;
    bytes[index + 3] = a;
}

std::vector<std::uint8_t> packedFrame()
{
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(kPackedWidth) *
                                    static_cast<std::size_t>(kDisplayHeight) * 4u);
    for (int y = 0; y < kDisplayHeight; ++y) {
        // Alpha 255 on the top half and 64 on the bottom half: straight alpha, so a sender that
        // forces opacity or premultiplies is visible here.
        const std::uint8_t alpha = y < kDisplayHeight / 2 ? 255 : 64;
        for (int x = 0; x < kPackedWidth; ++x) {
            if (x < kDisplayWidth) {
                setPixel(bytes, kPackedWidth, x, y, 40, 160, 220, alpha);  // colour half
            } else {
                setPixel(bytes, kPackedWidth, x, y, kMaskHalfCode, kMaskHalfCode, kMaskHalfCode,
                         kMaskHalfCode);
            }
        }
    }
    // A single unmistakable marker in the colour half, so a mismatch cannot be blamed on rounding.
    setPixel(bytes, kPackedWidth, 7, 3, 1, 2, 3, 255);
    return bytes;
}

// One D3D11 device, created by the test and handed to the sender - the F1 contract: the worker owns
// the device, so the tests must too (a sender that quietly made its own would hide the bug).
ID3D11Device *createDevice()
{
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    ID3D11Device *device = nullptr;
    if (D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, nullptr, 0,
                          D3D11_SDK_VERSION, &device, nullptr, nullptr) == S_OK) {
        return device;
    }
    if (D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, nullptr, 0,
                          D3D11_SDK_VERSION, &device, nullptr, nullptr) == S_OK) {
        return device;
    }
    return nullptr;
}

ID3D11Texture2D *makeTexture(ID3D11Device *device, int width, int height,
                             const std::vector<std::uint8_t> &bytes)
{
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    ID3D11Texture2D *texture = nullptr;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture)) || texture == nullptr) {
        return nullptr;
    }
    ID3D11DeviceContext *context = nullptr;
    device->GetImmediateContext(&context);
    if (context == nullptr) {
        texture->Release();
        return nullptr;
    }
    context->UpdateSubresource(texture, 0, nullptr, bytes.data(),
                               static_cast<UINT>(width) * 4u, 0);
    context->Release();
    return texture;
}

bool allZero(const std::vector<std::uint8_t> &bgra)
{
    for (std::uint8_t byte : bgra) {
        if (byte != 0) {
            return false;
        }
    }
    return true;
}

// A consumer built on the same SDK the product's capture path uses. One-shot read; the callers wait
// for the state they expect, so a frame that has not arrived yet cannot be mistaken for content.
class Receiver {
  public:
    ~Receiver() { release(); }

    bool read(const std::string &name, int width, int height, std::vector<std::uint8_t> &out)
    {
        connect(name);
        if (!receiver_.ReceiveTexture()) {
            return false;
        }
        out.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u, 0);
        // The receiver's own class texture holds exactly what it last copied, so this readback is
        // the consumer's view and not the sender's buffer.
        return receiver_.ReadTexurePixels(receiver_.GetSenderTexture(), out.data());
    }

    bool senderExists(const std::string &name)
    {
        connect(name);
        return receiver_.ReceiveTexture();
    }

    void release()
    {
        if (connected_) {
            receiver_.ReleaseReceiver();
            connected_ = false;
        }
        name_.clear();
    }

  private:
    void connect(const std::string &name)
    {
        if (connected_ && name_ == name) {
            return;
        }
        release();
        receiver_.SetReceiverName(name.c_str());
        name_ = name;
        connected_ = true;
    }

    spoutDX receiver_;
    std::string name_;
    bool connected_ = false;
};

// Per-run names: a stale registration left by an earlier crashed run must not suffix this run's
// senders and turn an assertion into a coincidental pass or failure.
std::string uniqueName(const char *base)
{
    return std::string(base) + "-" +
           std::to_string(static_cast<unsigned long>(GetCurrentProcessId()));
}

enum class Expect {    Any,
    NonZero,
    Zero,
};

// Reads until the frame satisfies `expect`, so "all zero" is only accepted after the receiver has
// seen something non-zero first (callers do that ordering explicitly).
bool readUntil(Receiver &receiver, const std::string &name, Expect expect,
               std::vector<std::uint8_t> &out, int timeoutMs = 3000)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    do {
        if (receiver.read(name, kDisplayWidth, kDisplayHeight, out)) {
            const bool nonZero = !allZero(out);
            if (expect == Expect::Any) {
                return true;
            }
            if (expect == Expect::NonZero && nonZero) {
                return true;
            }
            if (expect == Expect::Zero && !nonZero) {
                return true;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

}  // namespace

class TestSpoutReceiverSender : public QObject {
    Q_OBJECT

  private slots:
    void initTestCase();
    void openPublishesTheRequestedNameWithoutASuffix();
    void subRectIsTheOnlyRegionPublishedAndAlphaSurvives();
    void clearBeforeContentPublishesATransparentFrame();
    void clearHoldsAllZeroFramesForTheHoldWindow();
    void clearWithNoZeroFramePublishedReportsFailure();
    void collidingNameIsRejectedInsteadOfRenamed();
    void closeReleasesTheRegistrationAndRefusesLaterSends();
    void openAndCloseAreIdempotent();
    void closeDuringClearAndSendReturnsWithoutDeadlock();
    void sendAfterClearDoesNotWaitForTheFrameClearDiscarded();
    void foreignDeviceTextureIsRejectedByName();
    void cleanupTestCase();

  private:
    ID3D11Device *device_ = nullptr;
};

void TestSpoutReceiverSender::initTestCase()
{
    device_ = createDevice();
    if (device_ == nullptr) {
        QSKIP("no D3D11 device on this host");
    }
    // A skip is not a pass: without a device nothing below is exercised. A registry failure is not
    // skipped - it is the D:\Projects failure mode and must be visible.
    SpoutReceiverSender probe;
    if (!probe.open(uniqueName("SpoutPutTask8Probe"), device_, kDisplayWidth, kDisplayHeight)) {
        QVERIFY2(false, "open failed with a live D3D11 device: the Spout sender registry refused "
                        "(running from D:\\Projects?)");
    }
}

void TestSpoutReceiverSender::foreignDeviceTextureIsRejectedByName()
{
    const std::string requested = uniqueName("SpoutPutTask8Foreign");
    SpoutReceiverSender sender;
    QVERIFY(sender.open(requested, device_, kDisplayWidth, kDisplayHeight));
    // F1: the sender reports the device it was given, not one it made for itself.
    QVERIFY2(sender.device() == device_, "device() is not the pointer passed to open()");

    const std::vector<std::uint8_t> frame = packedFrame();
    ID3D11Texture2D *mine = makeTexture(device_, kPackedWidth, kDisplayHeight, frame);
    QVERIFY(mine != nullptr);
    QVERIFY(sender.send(mine, 0, 0, kDisplayWidth, kDisplayHeight));
    QVERIFY(sender.lastSendRefusal() == SendRefusal::None);

    // A second device is exactly the hidden-device mistake: CopySubresourceRegion across devices is
    // invalid, so the wrapper must refuse the frame instead of issuing the copy.
    ID3D11Device *other = createDevice();
    QVERIFY(other != nullptr);
    ID3D11Texture2D *foreign = makeTexture(other, kPackedWidth, kDisplayHeight, frame);
    QVERIFY(foreign != nullptr);

    const std::uint64_t rejectedBefore = sender.framesRejected();
    QVERIFY2(!sender.send(foreign, 0, 0, kDisplayWidth, kDisplayHeight),
             "a texture from another device was accepted");
    QCOMPARE(sender.framesRejected(), rejectedBefore + 1);
    QVERIFY2(sender.lastSendRefusal() == SendRefusal::ForeignDevice,
             "the refusal was not reported as ForeignDevice");

    // Still usable with its own device, and the refusal does not stick.
    QVERIFY(sender.send(mine, 0, 0, kDisplayWidth, kDisplayHeight));
    QVERIFY(sender.lastSendRefusal() == SendRefusal::None);

    sender.close();
    foreign->Release();
    other->Release();
    mine->Release();
}

void TestSpoutReceiverSender::cleanupTestCase()
{
    if (device_ != nullptr) {
        device_->Release();
        device_ = nullptr;
    }
}

void TestSpoutReceiverSender::openPublishesTheRequestedNameWithoutASuffix()
{
    const std::string requested = uniqueName("SpoutPutTask8Name");
    SpoutReceiverSender sender;
    QVERIFY2(sender.open(requested, device_, kDisplayWidth, kDisplayHeight),
             "open failed: no D3D11 device, or the Spout sender registry refused (running from "
             "D:\\Projects?)");

    // Nothing is registered until a frame is published: reserve-then-send is the SDK's shape.
    QCOMPARE(sender.name(), requested);

    const std::vector<std::uint8_t> frame = packedFrame();
    ID3D11Texture2D *texture = makeTexture(device_, kPackedWidth, kDisplayHeight, frame);
    QVERIFY(texture != nullptr);
    QVERIFY(sender.send(texture, 0, 0, kDisplayWidth, kDisplayHeight));

    Receiver receiver;
    std::vector<std::uint8_t> received;
    QVERIFY2(readUntil(receiver, requested, Expect::NonZero, received),
             "the sender was never visible to a receiver under the requested name");

    QCOMPARE(sender.name(), requested);
    QVERIFY(sender.nameAccepted());

    sender.close();
    texture->Release();
}

void TestSpoutReceiverSender::subRectIsTheOnlyRegionPublishedAndAlphaSurvives()
{
    const std::string requested = uniqueName("SpoutPutTask8SubRect");
    SpoutReceiverSender sender;
    QVERIFY(sender.open(requested, device_, kDisplayWidth, kDisplayHeight));

    const std::vector<std::uint8_t> frame = packedFrame();
    ID3D11Texture2D *texture = makeTexture(device_, kPackedWidth, kDisplayHeight, frame);
    QVERIFY(texture != nullptr);
    QVERIFY(sender.send(texture, 0, 0, kDisplayWidth, kDisplayHeight));

    Receiver receiver;
    std::vector<std::uint8_t> received;
    QVERIFY(readUntil(receiver, requested, Expect::NonZero, received));

    // Every published pixel is the left half: the mask half never appears.
    for (std::size_t i = 0; i + 3 < received.size(); i += 4) {
        QVERIFY2(received[i + 0] != kMaskHalfCode || received[i + 1] != kMaskHalfCode,
                 "a pixel from the packed frame's right half reached the sender");
    }

    const auto pixelAt = [&received](int x, int y, int channel) {
        const std::size_t index = (static_cast<std::size_t>(y) * kDisplayWidth +
                                   static_cast<std::size_t>(x)) * 4u;
        return static_cast<int>(received[index + static_cast<std::size_t>(channel)]);
    };
    QCOMPARE(pixelAt(0, 0, 0), 40);
    QCOMPARE(pixelAt(0, 0, 1), 160);
    QCOMPARE(pixelAt(0, 0, 2), 220);
    QCOMPARE(pixelAt(0, 0, 3), 255);
    // Straight alpha: the lower half keeps alpha 64 and keeps its colour.
    QCOMPARE(pixelAt(0, kDisplayHeight - 1, 3), 64);
    QCOMPARE(pixelAt(0, kDisplayHeight - 1, 2), 220);
    // The marker pixel proves the row/column mapping is not transposed.
    QCOMPARE(pixelAt(7, 3, 0), 1);
    QCOMPARE(pixelAt(7, 3, 1), 2);
    QCOMPARE(pixelAt(7, 3, 2), 3);

    sender.close();
    texture->Release();
}

void TestSpoutReceiverSender::clearBeforeContentPublishesATransparentFrame()
{
    const std::string requested = uniqueName("SpoutPutTask8ClearFirst");
    SpoutReceiverSender sender;
    QVERIFY(sender.open(requested, device_, kDisplayWidth, kDisplayHeight));

    // The restart path: clear before any content, so a consumer's cached texture is wiped first.
    QVERIFY(sender.clear(kDisplayWidth, kDisplayHeight));
    QVERIFY2(sender.nameAccepted(), "the clear frame did not register the requested name");

    Receiver receiver;
    std::vector<std::uint8_t> received;
    QVERIFY2(readUntil(receiver, requested, Expect::Any, received),
             "the clear frame did not make the sender visible");
    QVERIFY2(allZero(received), "the clear frame reached the receiver with non-zero pixels");

    sender.close();
}

void TestSpoutReceiverSender::clearHoldsAllZeroFramesForTheHoldWindow()
{
    const std::string requested = uniqueName("SpoutPutTask8Hold");
    SpoutReceiverSender sender;
    QVERIFY(sender.open(requested, device_, kDisplayWidth, kDisplayHeight));

    const std::vector<std::uint8_t> frame = packedFrame();
    ID3D11Texture2D *texture = makeTexture(device_, kPackedWidth, kDisplayHeight, frame);
    QVERIFY(texture != nullptr);
    QVERIFY(sender.send(texture, 0, 0, kDisplayWidth, kDisplayHeight));

    Receiver receiver;
    std::vector<std::uint8_t> received;
    // Content first, so "all zero" later cannot be a texture that was never copied into.
    QVERIFY(readUntil(receiver, requested, Expect::NonZero, received));

    const std::uint64_t before = sender.framesSubmitted();
    QElapsedTimer timer;
    timer.start();
    QVERIFY(sender.clear(kDisplayWidth, kDisplayHeight));
    const qint64 elapsed = timer.elapsed();

    QVERIFY2(elapsed >= SpoutReceiverSender::kClearHoldMs - 100,
             qPrintable(QStringLiteral("clear() returned after %1 ms, expected about %2 ms")
                            .arg(elapsed)
                            .arg(SpoutReceiverSender::kClearHoldMs)));
    // Held, not one frame: at the sender thread's cadence the window is tens of frames wide.
    QVERIFY2(sender.framesSubmitted() - before >= 20,
             qPrintable(QStringLiteral("only %1 frames were published during the hold window")
                            .arg(sender.framesSubmitted() - before)));

    std::vector<std::uint8_t> afterClear;
    QVERIFY2(readUntil(receiver, requested, Expect::Zero, afterClear),
             "the last published frame was not the clear frame");

    sender.close();
    texture->Release();
}

void TestSpoutReceiverSender::clearWithNoZeroFramePublishedReportsFailure()
{
    // Review t3 #3: the hold window can pass with no zero frame ever accepted (here the zero texture
    // cannot even be created at an impossible size). That is a failed clear, not a wrapped one.
    const std::string requested = uniqueName("SpoutPutTask8ClearFail");
    SpoutReceiverSender sender;
    QVERIFY(sender.open(requested, device_, kDisplayWidth, kDisplayHeight));

    QVERIFY2(!sender.clear(20000, 20000),
             "clear() reported success although no zero frame was ever published");

    // The sender still works after the failed clear: a real one succeeds again.
    QVERIFY(sender.clear(kDisplayWidth, kDisplayHeight));
    sender.close();
}

void TestSpoutReceiverSender::collidingNameIsRejectedInsteadOfRenamed()
{
    const std::string requested = uniqueName("SpoutPutTask8Collide");
    SpoutReceiverSender owner;
    QVERIFY(owner.open(requested, device_, kDisplayWidth, kDisplayHeight));

    const std::vector<std::uint8_t> frame = packedFrame();
    ID3D11Texture2D *texture = makeTexture(device_, kPackedWidth, kDisplayHeight, frame);
    QVERIFY(texture != nullptr);
    QVERIFY(owner.send(texture, 0, 0, kDisplayWidth, kDisplayHeight));
    // The name is registered by the first publish on the sender thread, so this is asynchronous.
    QTRY_VERIFY_WITH_TIMEOUT(owner.nameAccepted(), 2000);

    // A second sender asking for the same name. Spout would register it as `<name>_1`; the wrapper
    // must refuse instead, because the card's Streamlabs source is pinned to the requested name.
    SpoutReceiverSender intruder;
    QVERIFY(intruder.open(requested, device_, kDisplayWidth, kDisplayHeight));
    QVERIFY2(!intruder.clear(kDisplayWidth, kDisplayHeight),
             "a colliding sender reported success");
    QVERIFY(!intruder.nameAccepted());
    QCOMPARE(QString::fromStdString(intruder.name()),
             QString::fromStdString(requested + "_1"));

    intruder.close();

    // The refused sender released its suffixed name: nothing is left behind for a consumer to find.
    Receiver receiver;
    QVERIFY2(!receiver.senderExists(requested + "_1"),
             "the rejected sender left its _1 registration behind");
    // The owner is untouched.
    std::vector<std::uint8_t> received;
    QVERIFY(readUntil(receiver, requested, Expect::NonZero, received));

    owner.close();
    texture->Release();
}

void TestSpoutReceiverSender::closeReleasesTheRegistrationAndRefusesLaterSends()
{
    const std::string requested = uniqueName("SpoutPutTask8Close");
    SpoutReceiverSender sender;
    QVERIFY(sender.open(requested, device_, kDisplayWidth, kDisplayHeight));

    const std::vector<std::uint8_t> frame = packedFrame();
    ID3D11Texture2D *texture = makeTexture(device_, kPackedWidth, kDisplayHeight, frame);
    QVERIFY(texture != nullptr);
    QVERIFY(sender.send(texture, 0, 0, kDisplayWidth, kDisplayHeight));

    Receiver receiver;
    std::vector<std::uint8_t> received;
    QVERIFY(readUntil(receiver, requested, Expect::NonZero, received));

    sender.close();

    QVERIFY2(sender.name().empty(), "name() must be empty after close()");
    QVERIFY2(!receiver.senderExists(requested), "the sender registration survived close()");

    const std::uint64_t rejectedBefore = sender.framesRejected();
    QVERIFY2(!sender.send(texture, 0, 0, kDisplayWidth, kDisplayHeight),
             "send() after close() reported success");
    QVERIFY2(!sender.clear(kDisplayWidth, kDisplayHeight), "clear() after close() reported success");
    QCOMPARE(sender.framesRejected(), rejectedBefore + 2);

    // The trap this asserts: ReleaseSender() zeroes the name, so a stray send would re-register the
    // sender under the executable name. Nothing may exist under it.
    QVERIFY2(!receiver.senderExists("test_spout_receiver_sender"),
             "a send after close() re-registered a sender under the executable name");

    texture->Release();
}

void TestSpoutReceiverSender::openAndCloseAreIdempotent()
{
    const std::string requested = uniqueName("SpoutPutTask8Idempotent");

    SpoutReceiverSender sender;
    sender.close();  // closing something never opened is a no-op, not a crash
    QVERIFY(sender.name().empty());

    QVERIFY(sender.open(requested, device_, kDisplayWidth, kDisplayHeight));
    QVERIFY2(!sender.open(requested, device_, kDisplayWidth, kDisplayHeight),
             "open() succeeded twice on the same object");
    QCOMPARE(sender.name(), requested);

    sender.close();
    sender.close();
    QVERIFY(sender.name().empty());

    // The name is free again, so a fresh object can take exactly it.
    SpoutReceiverSender again;
    QVERIFY(again.open(requested, device_, kDisplayWidth, kDisplayHeight));
    QVERIFY(again.clear(kDisplayWidth, kDisplayHeight));
    QCOMPARE(QString::fromStdString(again.name()), QString::fromStdString(requested));
    again.close();
}

void TestSpoutReceiverSender::closeDuringClearAndSendReturnsWithoutDeadlock()
{
    const std::string requested = uniqueName("SpoutPutTask8CloseRace");
    SpoutReceiverSender sender;
    QVERIFY(sender.open(requested, device_, kDisplayWidth, kDisplayHeight));

    const std::vector<std::uint8_t> frame = packedFrame();
    ID3D11Texture2D *texture = makeTexture(device_, kPackedWidth, kDisplayHeight, frame);
    QVERIFY(texture != nullptr);
    QVERIFY(sender.send(texture, 0, 0, kDisplayWidth, kDisplayHeight));

    std::atomic<bool> clearReturned{false};
    std::atomic<bool> clearResult{true};
    std::atomic<bool> producerDone{false};
    std::atomic<bool> closeDone{false};

    // A clear is already inside its 1 s hold window when close() arrives, and a producer keeps
    // handing frames over: both paths have to observe the teardown without deadlocking on the sender
    // mutex close() now takes for the zero texture and the device.
    std::thread clearer([&] {
        clearResult.store(sender.clear(kDisplayWidth, kDisplayHeight));
        clearReturned.store(true);
    });
    std::thread producer([&] {
        for (int i = 0; i < 64; ++i) {
            if (!sender.send(texture, 0, 0, kDisplayWidth, kDisplayHeight)) {
                break;
            }
        }
        producerDone.store(true);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(40));

    std::thread closer([&] {
        sender.close();
        closeDone.store(true);
    });

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!closeDone.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const bool closeFinished = closeDone.load();

    clearer.join();
    producer.join();
    if (closeFinished) {
        closer.join();
    } else {
        // Do not hang the suite on a deadlock: report it and let process exit reap the thread.
        closer.detach();
    }

    QVERIFY2(closeFinished, "close() did not return within 5 s while a clear and a send were running");
    QVERIFY(clearReturned.load());
    QVERIFY2(!clearResult.load(), "a clear interrupted by close() reported success");
    QVERIFY(producerDone.load());
    QVERIFY(sender.name().empty());
    QVERIFY2(sender.device() == nullptr, "device() survived close()");
    QVERIFY2(!sender.send(texture, 0, 0, kDisplayWidth, kDisplayHeight),
             "send() after a racing close() reported success");

    texture->Release();
}

QTEST_GUILESS_MAIN(TestSpoutReceiverSender)
void TestSpoutReceiverSender::sendAfterClearDoesNotWaitForTheFrameClearDiscarded()
{
    const std::string requested = uniqueName("SpoutPutTask8ClearPending");
    SpoutReceiverSender sender;
    QVERIFY(sender.open(requested, device_, kDisplayWidth, kDisplayHeight));

    const std::vector<std::uint8_t> frame = packedFrame();
    ID3D11Texture2D *texture = makeTexture(device_, kPackedWidth, kDisplayHeight, frame);
    QVERIFY(texture != nullptr);

    // Queue a frame and clear before the sender thread has necessarily consumed it: clear() replaces
    // the pending frame, so that frame never reaches the thread that advances the consumed sequence.
    // The bookkeeping has to account for it, or the next send() waits for a consumption that cannot
    // happen. This is 03#15.
    QVERIFY(sender.send(texture, 0, 0, kPackedWidth, kDisplayHeight));
    QVERIFY(sender.clear(kDisplayWidth, kDisplayHeight));

    // Bounded, because the pre-fix code blocks here forever: the call runs on its own thread and the
    // slot fails with a message instead of hanging ctest. close() releases a stuck send through its
    // stop branch, so the thread is joinable again either way.
    std::atomic<bool> sent{false};
    bool accepted = false;
    std::thread follow([&]() {
        accepted = sender.send(texture, 0, 0, kPackedWidth, kDisplayHeight);
        sent.store(true);
    });
    for (int waited = 0; waited < 5000 && !sent.load(); waited += 10) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const bool completed = sent.load();
    if (!completed) {
        sender.close();
    }
    follow.join();
    QVERIFY2(completed,
             "send() after clear() waited for a pending frame that clear() discarded - the consumed "
             "sequence did not advance with the discard");
    QVERIFY2(accepted, "the send() after clear() was refused");

    sender.close();
    texture->Release();
}

#include "test_spout_receiver_sender.moc"
