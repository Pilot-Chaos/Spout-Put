#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include <d3d11.h>

// SpoutDX sender for one receive card (receiver plan Task 8).
//
// One sender per stream, published under the exact name the card asked for. The frame path is
// SpoutDX's sub-rectangle send: the caller keeps the packed 2W frame where the unpack shader left
// it and hands the left W region over, so no second copy of the frame is needed.
//
// Threading, and why this class owns a thread: SpoutDX::SendTexture takes the consumer's named
// access mutex and can block for up to 67 ms while a receiver holds it, and it returns true even
// when the copy was skipped. The wrapper therefore publishes on its own thread and reports what it
// actually submitted instead of letting the decode thread stall on a slow consumer.
//
// Ownership rule for send(): the texture is in flight until the *next* send() returns, so the caller
// double-buffers. send() waits for the previous frame to be consumed before it publishes the next
// one; that is what makes the rule checkable rather than hopeful.
//
// What "consumed" does NOT mean (L2, wave 1 review): consumption is when the sender thread finished
// its SendTexture call - a submission, not GPU completion. SendTexture issues CopySubresourceRegion
// and Flush on the immediate context and returns; the copy may still be executing when send()
// returns and the caller starts drawing the next frame into the same texture. So Task 10 must not
// treat "the previous send() returned" as "the GPU is done with that texture": use a ring of at
// least three textures and reuse one only after two further submissions, or wait on the context.
// Changing that contract (e.g. a fence inside this class) is a deliberate decision for Task 10, not
// something to assume from this API.
//
// Name rule: Spout silently renames a colliding sender to `<name>_1`. The card's Streamlabs source
// is pinned to the requested name, so a suffix is a failure, not a rename: nameAccepted() goes false
// and every later send()/clear() refuses. No parent-hosted clear sender exists in 0.3.0 — the
// worker owns the clear before content, and again before it stops.
//
// Device rule (F1, Task 10 failure): the device is the worker's, not this class's. One D3D11 device
// is shared by the decoder, the unpacker and this sender, so open() takes the pointer and hands it
// to SpoutDX::OpenDirectX11(device); nothing here creates or adopts a second device. Consequences:
//  - the pointer is borrowed and must outlive the sender: close() never releases it (SpoutDX only
//    releases the immediate-context reference it took itself), and device() returns the same
//    pointer until close() turns it null;
//  - the sender thread calls SendTexture/CopySubresourceRegion on that device's immediate context,
//    which is not thread-safe. A worker that draws on the same context must enable
//    ID3D11Multithread protection (or serialise) before wiring this in. Task 10 owns that decision;
//    this class does not flip a global device flag behind the caller's back.
namespace versus::receiver {

// Why the last send()/clear() refused a frame. Named so the card can report a specific failure
// instead of "the sender said no".
enum class SendRefusal {
    None,
    Closed,       // close() has run, or the object was never opened
    NameRejected, // Spout registered `<name>_1`; the card's pinned source would stay empty
    ForeignDevice, // the texture lives on another device; the copy would be invalid
    BadRectangle,  // null texture, or a rectangle that is not positive
    NotRegistered, // the name never appeared in Spout's sender list, so no consumer can find it
    SendFailed,    // SpoutDX::SendTexture kept returning false: the sender never registered
};

class SpoutReceiverSender {
  public:
    SpoutReceiverSender();
    ~SpoutReceiverSender();

    SpoutReceiverSender(const SpoutReceiverSender &) = delete;
    SpoutReceiverSender &operator=(const SpoutReceiverSender &) = delete;

    // Reserves `name` on the caller's device and starts the sender thread. The device is borrowed:
    // it must outlive this object and is never released here. False for a null/empty name or device,
    // when SpoutDX refuses the device, or when the object is already open (open is not re-entrant).
    bool open(const std::string &name, ID3D11Device *device, int width, int height);

    // Publishes the `width` x `height` region of `texture` at (x, y). The texture must live on
    // device(). False when closed, when the name was rejected, or when the texture is not on this
    // device; a refused frame never reaches Spout.
    bool send(ID3D11Texture2D *texture, int x, int y, int width, int height);

    // Publishes all-zero (RGB 0, A 0) frames for kClearHoldMs, then returns. Callers stop sending
    // content first: a clear is the last thing a card publishes before close(). Works before any
    // content frame, which is how a restarted worker wipes whatever a consumer still caches.
    bool clear(int width, int height);

    // Schedules the same kClearHoldMs all-zero wipe on the sender thread without blocking the caller.
    // A subsequent send() cancels the wipe immediately.
    bool clearAsync(int width, int height);

    // Stops the sender thread, releases the registration and the device. Idempotent, and safe to
    // call on an object that was never opened.
    void close();

    // The registered name (SpoutDX GetName) once a frame has been published, the requested name
    // before that, and empty once closed.
    std::string name() const;

    // True once a frame was published under exactly the requested name. Stays false after a `_1`
    // collision, which the caller must report as a card failure.
    bool nameAccepted() const;

    // The device every published texture must live on. Null once closed; close() clears it under the
    // sender mutex, so this accessor is safe against a concurrent shutdown.
    ID3D11Device *device() const;

    // Frames handed to SpoutDX::SendTexture. Two limits, both deliberate:
    //  - a returned true is not proof the copy happened, because the SDK skips a copy while a
    //    consumer holds the texture;
    //  - it counts submissions at call time, not GPU completion. The copy may still be in flight
    //    when this increments (see the class comment): do not use it as a "texture is idle" signal.
    std::uint64_t framesSubmitted() const;
    // Frames refused before reaching SpoutDX (closed, name rejected, wrong device, bad rectangle).
    std::uint64_t framesRejected() const;

    // Why the last send()/clear() refused a frame; None after a frame was accepted. Lets the card
    // name the failure, e.g. a texture that arrived from a device the sender cannot copy from.
    SendRefusal lastSendRefusal() const;

    // The hold window clear() keeps publishing through. A constant, not an option: 1 s clears the
    // OBS plugin's default 100 ms poll and its slowest 1000 ms setting.
    static constexpr int kClearHoldMs = 1000;

  private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

}  // namespace versus::receiver
