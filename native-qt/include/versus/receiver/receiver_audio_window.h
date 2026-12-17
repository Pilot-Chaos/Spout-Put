#pragma once

#include <memory>
#include <string>

// The window a worker shows so Streamlabs Desktop can target its audio (receiver plan Task 9).
//
// Streamlabs 1.22.5 ships OBS 32.1.1: Application Audio Capture enumerates top-level windows with
// EnumWindows, keeps only visible windows that are neither WS_CHILD nor WS_EX_TOOLWINDOW
// (libobs util/windows/window-helpers.c check_window_valid), resolves the window's process id and
// captures PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE. A hidden window, a tool window or a
// message-only window is therefore invisible to the source's dropdown, which is why this class
// creates a 1x1 WS_VISIBLE popup parked at -32000,-32000 instead. It is owned by a hidden window:
// the shell gives taskbar buttons only to unowned top-level windows, while OBS ignores ownership.
//
// The class name is unique per card and the title is stable for the life of the card, so sibling
// workers (same executable) can be told apart and OBS's 3 s reconnect can re-find the window after a
// worker restart. Its own thread runs the message pump: a top-level window must be created and
// dispatched on one thread.
namespace versus::receiver {

class ReceiverAudioWindow {
  public:
    // card numbers the window class: SpoutPutReceiverAudio_<card>. `title` is shown to the user in
    // the Streamlabs source properties list.
    ReceiverAudioWindow(int card, std::string title);
    ~ReceiverAudioWindow();

    ReceiverAudioWindow(const ReceiverAudioWindow &) = delete;
    ReceiverAudioWindow &operator=(const ReceiverAudioWindow &) = delete;

    // Creates the window and starts its pump. True only once the window exists.
    bool start();
    // Destroys the window and joins the pump thread. Safe to call twice or without start().
    void stop();

    [[nodiscard]] void *hwnd() const;
    [[nodiscard]] std::string className() const;
    [[nodiscard]] const std::string &title() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace versus::receiver
