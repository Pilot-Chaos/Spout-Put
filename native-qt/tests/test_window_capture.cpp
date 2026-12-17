#include <QtTest/QtTest>
#include <atomic>
#include <future>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#endif

#include "versus/video/window_capture.h"
#include "versus/video/gpu_alpha_packer.h"

namespace versus::video {

class WindowCaptureTestAccess {
  public:
    static bool startCompatibilityCapture(WindowCapture &capture, const std::string &windowId, int fps) {
        return capture.startCompatibilityCaptureForTesting(windowId, fps);
    }
};

}  // namespace versus::video

class TestWindowCapture : public QObject {
    Q_OBJECT

  private slots:
    void testFindBestWindowMatchPrefersTitleMatchOverExecutableOnly();
    void testFindBestWindowMatchUsesLargestExecutableOnlyCandidate();
    void testInvalidWindowIdRejected();
    void testInvalidWindowIdThumbnailReturnsNull();
    void testGdiThumbnailIsOpaque();
    void testFramePacerAdmitsAtRequestedCadence();
    void testFramePacerLimitsBurstAfterDelay();
    void testFramePacerToleratesCallbackJitterWithoutIncreasingAverageRate();
    void testFrameAdmissionCallbackCanRejectBeforeReadback();
    void testCapturedFrameTextureOutlivesThePublishingFrame();
    void testSetGpuPackerAttachesAndDetachesCleanly();
    void testMinimizedAndClosedWindowStateTracking();
};

void TestWindowCapture::testFindBestWindowMatchPrefersTitleMatchOverExecutableOnly() {
    const std::vector<versus::video::WindowInfo> windows = {
        {"1", "Find", "notepad++.exe", 101, 640, 480},
        {"2", R"(C:\Users\steve\Code\social_stream\manifest.json - Notepad++)", "notepad++.exe", 101, 1920, 1080}
    };

    const auto *selected = versus::video::findBestWindowMatch(windows, "notepad++");
    QVERIFY(selected != nullptr);
    QCOMPARE(QString::fromStdString(selected->id), QString("2"));
}

void TestWindowCapture::testFindBestWindowMatchUsesLargestExecutableOnlyCandidate() {
    const std::vector<versus::video::WindowInfo> windows = {
        {"1", "Find", "sample-app.exe", 202, 640, 480},
        {"2", "Preferences", "sample-app.exe", 202, 1600, 900}
    };

    const auto *selected = versus::video::findBestWindowMatch(windows, "sample-app");
    QVERIFY(selected != nullptr);
    QCOMPARE(QString::fromStdString(selected->id), QString("2"));
}

void TestWindowCapture::testInvalidWindowIdRejected() {
    versus::video::WindowCapture capture;
    QVERIFY(!capture.startCapture("not_a_numeric_window_id", 1920, 1080, 60));
    QVERIFY(!capture.isCapturing());
}

void TestWindowCapture::testInvalidWindowIdThumbnailReturnsNull() {
    QPixmap thumbnail = versus::video::WindowCapture::captureWindowThumbnail("bad_window_id");
    QVERIFY(thumbnail.isNull());
}

void TestWindowCapture::testGdiThumbnailIsOpaque() {
#ifdef _WIN32
    std::promise<HWND> created;
    auto ready = created.get_future();
    std::thread source([&created]() {
        WNDCLASSW windowClass{};
        windowClass.hInstance = GetModuleHandleW(nullptr);
        windowClass.hbrBackground = static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH));
        windowClass.lpszClassName = L"ThumbnailGateFixture";
        windowClass.lpfnWndProc = [](HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) -> LRESULT {
            if (message == WM_PRINT || message == WM_PRINTCLIENT) {
                RECT rect{};
                GetClientRect(hwnd, &rect);
                FillRect(reinterpret_cast<HDC>(wparam), &rect,
                         static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
                return 0;
            }
            return DefWindowProcW(hwnd, message, wparam, lparam);
        };
        RegisterClassW(&windowClass);
        HWND window = CreateWindowExW(0, windowClass.lpszClassName, L"Thumbnail gate fixture",
                                  WS_POPUP | WS_VISIBLE,
                                  20, 20, 160, 120, nullptr, nullptr,
                                  GetModuleHandleW(nullptr), nullptr);
        if (window) UpdateWindow(window);
        created.set_value(window);
        MSG message{};
        while (window && IsWindow(window) && GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        UnregisterClassW(windowClass.lpszClassName, windowClass.hInstance);
    });
    HWND window = ready.get();
    const auto cleanup = qScopeGuard([window, &source]() {
        if (window) PostMessageW(window, WM_CLOSE, 0, 0);
        source.join();
    });
    QVERIFY(window != nullptr);
    QTest::qWait(250); // Allow the compositor to present the fixture before capture.
    const auto thumbnail = versus::video::WindowCapture::captureWindowThumbnail(
        std::to_string(reinterpret_cast<uintptr_t>(window)), 160, 120);
    QVERIFY(!thumbnail.isNull());
    const QColor center = thumbnail.toImage().pixelColor(thumbnail.width() / 2, thumbnail.height() / 2);
    QCOMPARE(center.alpha(), 255);
    QCOMPARE(center.red(), 255);
    QCOMPARE(center.green(), 255);
    QCOMPARE(center.blue(), 255);
#else
    QSKIP("Windows GDI thumbnail workflow");
#endif
}

void TestWindowCapture::testFramePacerAdmitsAtRequestedCadence() {
    versus::video::detail::CaptureFramePacer pacer(60);
    const auto start = std::chrono::steady_clock::time_point{};

    QVERIFY(pacer.shouldAdmit(start));
    QVERIFY(pacer.shouldAdmit(start + std::chrono::milliseconds(4)));
    QVERIFY(!pacer.shouldAdmit(start + std::chrono::milliseconds(10)));
    QVERIFY(pacer.shouldAdmit(start + std::chrono::milliseconds(17)));
    QVERIFY(!pacer.shouldAdmit(start + std::chrono::milliseconds(25)));
    QVERIFY(pacer.shouldAdmit(start + std::chrono::milliseconds(34)));
}

void TestWindowCapture::testFramePacerLimitsBurstAfterDelay() {
    versus::video::detail::CaptureFramePacer pacer(30);
    const auto start = std::chrono::steady_clock::time_point{};

    QVERIFY(pacer.shouldAdmit(start));
    QVERIFY(pacer.shouldAdmit(start + std::chrono::milliseconds(200)));
    QVERIFY(pacer.shouldAdmit(start + std::chrono::milliseconds(201)));
    QVERIFY(!pacer.shouldAdmit(start + std::chrono::milliseconds(202)));
    QVERIFY(pacer.shouldAdmit(start + std::chrono::milliseconds(234)));
}

void TestWindowCapture::testFramePacerToleratesCallbackJitterWithoutIncreasingAverageRate() {
    using namespace std::chrono;
    const auto start = steady_clock::time_point{};
    versus::video::detail::CaptureFramePacer pacer(60);
    int admitted = 0;
    // WGC may deliver 60-Hz frames in pairs 4 ms apart, then wait 29 ms.
    // Rejected early callbacks cannot be recovered by the next output slot.
    for (int i = 0; i < 600; ++i) {
        const auto jitter = microseconds(i % 2 ? -12666 : 0);
        admitted += pacer.shouldAdmit(start + nanoseconds(16666666LL * i) + jitter);
    }
    QCOMPARE(admitted, 600);
    pacer.reset(60);
    admitted = 0;
    for (int i = 0; i < 10000; ++i) {
        admitted += pacer.shouldAdmit(start + milliseconds(i));
    }
    QVERIFY(admitted >= 599 && admitted <= 601);
}

void TestWindowCapture::testFrameAdmissionCallbackCanRejectBeforeReadback() {
    int calls = 0;
    const std::function<bool()> reject = [&calls]() {
        ++calls;
        return false;
    };

    QVERIFY(!versus::video::detail::frameAdmissionAllowed(reject));
    QCOMPARE(calls, 1);
    QVERIFY(versus::video::detail::frameAdmissionAllowed({}));
}

// The Spout receiver publishes the frame it copied the sender texture into, and
// the frame queue holds that frame by value, so the pixels must be owned by the
// frame and not borrowed from the publishing scope. A null ID3D11Texture2D* is
// enough to prove the ownership: the deleter runs on the last shared_ptr and
// never dereferences the pointer, so this test needs no D3D11 device and can run
// on a host that has none.
//
// What each assertion would have to break for it to fail is stated beside it.
void TestWindowCapture::testCapturedFrameTextureOutlivesThePublishingFrame() {
    int releases = 0;
    versus::video::CapturedFrame published;
    published.width = 4;
    published.height = 4;
    published.stride = published.width * 4;
    published.texture = std::shared_ptr<ID3D11Texture2D>(reinterpret_cast<ID3D11Texture2D *>(uintptr_t{0x10}),
                                                         [&releases](ID3D11Texture2D *) { ++releases; });
    QVERIFY(published.texture != nullptr);

    // What the frame queue does with the published frame.
    versus::video::CapturedFrame queued = published;

    // The publisher goes away first, exactly as the capture thread's frame does
    // once the callback has returned.
    published = versus::video::CapturedFrame{};
    // Would be 1 here if the copy had borrowed the texture rather than shared
    // it, which is the dangling pointer this member exists to prevent.
    QCOMPARE(releases, 0);

    queued = versus::video::CapturedFrame{};
    // Would be 0 here if the copy had not shared the ownership at all, which
    // would leak the receiver's texture instead.
    QCOMPARE(releases, 1);
}

void TestWindowCapture::testSetGpuPackerAttachesAndDetachesCleanly() {
    versus::video::WindowCapture capture;
    versus::video::GpuAlphaPacker packer;
    capture.setGpuPacker(&packer, []() { return true; });
    capture.setGpuPacker(nullptr, {});
    QVERIFY(!capture.isCapturing());
}

void TestWindowCapture::testMinimizedAndClosedWindowStateTracking() {
#ifdef _WIN32
    std::promise<HWND> created;
    auto ready = created.get_future();
    std::thread source([&created]() {
        WNDCLASSW windowClass{};
        windowClass.hInstance = GetModuleHandleW(nullptr);
        windowClass.hbrBackground = static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH));
        windowClass.lpszClassName = L"WindowStateTrackingFixture";
        windowClass.lpfnWndProc = [](HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) -> LRESULT {
            if (message == WM_PRINT || message == WM_PRINTCLIENT) {
                RECT rect{};
                GetClientRect(hwnd, &rect);
                FillRect(reinterpret_cast<HDC>(wparam), &rect,
                         static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
                return 0;
            }
            return DefWindowProcW(hwnd, message, wparam, lparam);
        };
        RegisterClassW(&windowClass);
        HWND window = CreateWindowExW(0, windowClass.lpszClassName, L"Window state tracking fixture",
                                      WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                      40, 40, 240, 180, nullptr, nullptr,
                                      GetModuleHandleW(nullptr), nullptr);
        if (window) UpdateWindow(window);
        created.set_value(window);
        MSG message{};
        while (window && IsWindow(window) && GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        UnregisterClassW(windowClass.lpszClassName, windowClass.hInstance);
    });
    HWND window = ready.get();
    const auto cleanup = qScopeGuard([window, &source]() {
        if (window && IsWindow(window)) PostMessageW(window, WM_CLOSE, 0, 0);
        if (source.joinable()) source.join();
    });
    QVERIFY(window != nullptr);
    QTest::qWait(250);

    std::atomic<int> frames{0};
    versus::video::WindowCapture capture;
    capture.setFrameCallback([&frames](versus::video::CapturedFrame) {
        frames.fetch_add(1, std::memory_order_relaxed);
    });
    const std::string windowId = std::to_string(reinterpret_cast<uintptr_t>(window));
    QVERIFY2(versus::video::WindowCaptureTestAccess::startCompatibilityCapture(capture, windowId, 30),
             capture.lastError().c_str());
    QVERIFY(capture.isCapturing());
    QVERIFY(!capture.isTargetMinimized());
    QVERIFY(!capture.isTargetClosed());
    QTRY_VERIFY_WITH_TIMEOUT(frames.load(std::memory_order_relaxed) >= 1, 2000);

    ShowWindow(window, SW_MINIMIZE);
    QTRY_VERIFY_WITH_TIMEOUT(capture.isTargetMinimized(), 2000);
    QVERIFY(capture.isCapturing());
    const int framesWhileMinimized = frames.load(std::memory_order_relaxed);
    QTest::qWait(250);
    QVERIFY(capture.isCapturing());
    QVERIFY(capture.isTargetMinimized());
    QCOMPARE(frames.load(std::memory_order_relaxed), framesWhileMinimized);

    ShowWindow(window, SW_RESTORE);
    QTRY_VERIFY_WITH_TIMEOUT(!capture.isTargetMinimized(), 2000);
    QVERIFY(capture.isCapturing());
    QTRY_VERIFY_WITH_TIMEOUT(frames.load(std::memory_order_relaxed) > framesWhileMinimized, 2000);

    PostMessageW(window, WM_CLOSE, 0, 0);
    QTRY_VERIFY_WITH_TIMEOUT(!capture.isCapturing(), 2000);
    QVERIFY(capture.isTargetClosed());
    QVERIFY(!capture.isTargetMinimized());
    QTRY_VERIFY_WITH_TIMEOUT(capture.lastError().find("Target window closed") != std::string::npos, 2000);
    capture.stopCapture();
#else
    QSKIP("Windows window capture state tracking workflow");
#endif
}

QTEST_MAIN(TestWindowCapture)
#include "test_window_capture.moc"
