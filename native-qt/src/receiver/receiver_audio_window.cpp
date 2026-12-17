#include "versus/receiver/receiver_audio_window.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#endif

// The window a worker shows so Streamlabs Desktop can target its audio (receiver plan Task 9).
//
// Streamlabs 1.22.5 (OBS 32.1.1) lists top-level windows with EnumWindows and keeps only those that
// are visible and are neither WS_CHILD nor WS_EX_TOOLWINDOW (libobs util/windows/window-helpers.c).
// It then resolves the window's process id and captures PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE.
// So: a real, visible, non-tool top-level popup, 1x1, parked off-screen, with a per-card class name
// and a stable title. HWND_MESSAGE would be invisible to EnumWindows and must never be used here.

namespace versus::receiver {

#ifdef _WIN32

namespace {

constexpr int kWindowX = -32000;
constexpr int kWindowY = -32000;
constexpr int kWindowSize = 1;

std::wstring utf8ToWide(const std::string &text)
{
    if (text.empty()) {
        return {};
    }
    const int required = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    if (required <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(required), L'\0');
    if (MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, wide.data(), required) <= 0) {
        return {};
    }
    if (!wide.empty() && wide.back() == L'\0') {
        wide.pop_back();
    }
    return wide;
}

}  // namespace

struct ReceiverAudioWindow::Impl {
    Impl(int cardNumber, std::string windowTitle)
        : card(cardNumber)
        , title(std::move(windowTitle))
    {
        className = "SpoutPutReceiverAudio_" + std::to_string(card);
    }

    void run();

    int card = 0;
    std::string title;
    std::string className;

    std::thread thread;
    std::mutex mutex;
    std::condition_variable readyCondition;
    bool ready = false;
    std::atomic<void *> windowHandle{nullptr};
    DWORD threadId = 0;
    ATOM classAtom = 0;
    bool classRegistered = false;
};

void ReceiverAudioWindow::Impl::run()
{
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    const std::wstring classWide = utf8ToWide(className);
    const std::wstring titleWide = utf8ToWide(title);

    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = DefWindowProcW;
    windowClass.hInstance = instance;
    windowClass.lpszClassName = classWide.c_str();
    classAtom = RegisterClassExW(&windowClass);
    classRegistered = classAtom != 0;
    const bool classUsable = classRegistered || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;

    HWND window = nullptr;
    HWND owner = nullptr;
    if (classUsable) {
        // A hidden owner keeps the capture window out of the taskbar: the shell only gives a
        // button to unowned top-level windows, while OBS's check_window_valid ignores ownership
        // and still lists this window (Streamlabs Application Audio Capture's target list).
        owner = CreateWindowExW(0, classWide.c_str(), L"", WS_POPUP, 0, 0, 0, 0, nullptr,
                                nullptr, instance, nullptr);
        // WS_POPUP | WS_VISIBLE: visible to IsWindowVisible and EnumWindows, no border, so the
        // client rect is exactly 1x1 and the window rect is the requested off-screen position.
        window = CreateWindowExW(0, classWide.c_str(), titleWide.c_str(), WS_POPUP | WS_VISIBLE,
                                 kWindowX, kWindowY, kWindowSize, kWindowSize, owner, nullptr,
                                 instance, nullptr);
    }
    threadId = GetCurrentThreadId();
    windowHandle.store(window);
    {
        std::lock_guard<std::mutex> lock(mutex);
        ready = true;
    }
    readyCondition.notify_all();

    if (window != nullptr) {
        MSG message{};
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        DestroyWindow(window);
        windowHandle.store(nullptr);
    }
    if (owner != nullptr) {
        DestroyWindow(owner);
    }

    if (classRegistered) {
        UnregisterClassW(classWide.c_str(), instance);
    }

    {
        std::lock_guard<std::mutex> lock(mutex);
        ready = true;
    }
    readyCondition.notify_all();
}

ReceiverAudioWindow::ReceiverAudioWindow(int card, std::string title)
    : impl_(std::make_unique<Impl>(card, std::move(title)))
{
}

ReceiverAudioWindow::~ReceiverAudioWindow()
{
    stop();
}

bool ReceiverAudioWindow::start()
{
    auto &state = *impl_;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.ready) {
            return state.windowHandle.load() != nullptr;
        }
    }
    state.thread = std::thread([this]() { impl_->run(); });

    std::unique_lock<std::mutex> lock(state.mutex);
    state.readyCondition.wait_for(lock, std::chrono::seconds(5),
                                  [&state]() { return state.ready; });
    lock.unlock();
    return state.windowHandle.load() != nullptr;
}

void ReceiverAudioWindow::stop()
{
    auto &state = *impl_;
    if (!state.thread.joinable()) {
        return;
    }
    if (state.threadId != 0) {
        PostThreadMessageW(state.threadId, WM_QUIT, 0, 0);
    }
    state.thread.join();
    state.windowHandle.store(nullptr);
}

void *ReceiverAudioWindow::hwnd() const
{
    return impl_->windowHandle.load();
}

std::string ReceiverAudioWindow::className() const
{
    return impl_->className;
}

const std::string &ReceiverAudioWindow::title() const
{
    return impl_->title;
}

#else  // !_WIN32

struct ReceiverAudioWindow::Impl {
    Impl(int cardNumber, std::string windowTitle)
        : card(cardNumber)
        , title(std::move(windowTitle))
    {
        className = "SpoutPutReceiverAudio_" + std::to_string(card);
    }

    int card = 0;
    std::string title;
    std::string className;
};

ReceiverAudioWindow::ReceiverAudioWindow(int card, std::string title)
    : impl_(std::make_unique<Impl>(card, std::move(title)))
{
}

ReceiverAudioWindow::~ReceiverAudioWindow() = default;

bool ReceiverAudioWindow::start()
{
    return false;
}

void ReceiverAudioWindow::stop() {}

void *ReceiverAudioWindow::hwnd() const
{
    return nullptr;
}

std::string ReceiverAudioWindow::className() const
{
    return impl_->className;
}

const std::string &ReceiverAudioWindow::title() const
{
    return impl_->title;
}

#endif  // _WIN32

}  // namespace versus::receiver
