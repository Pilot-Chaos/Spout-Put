// spout_record - record a Spout2 sender to a lossless, alpha-preserving file.
//
// Purpose: produce a reference recording of a real transparent Spout source
// (for example a rigged VTuber avatar) so encoder quality work can be measured
// against genuine content instead of synthetic fixtures.
//
// It deliberately uses the SAME receive call as the shipped capture path
// (SpoutCapture: ReceiveImage(buffer, GL_BGRA, false) into a raw BGRA buffer),
// so the recorded bytes are what the application itself would see. Recording
// through OBS instead would put that application's compositing in between and
// leave the premultiplication state ambiguous.
//
// Build target: spout_record (Windows, VERSUS_USE_SPOUT only).
//
// Usage:
//   spout_record --sender=Warudo --out=warudo.mov --fps=30 --seconds=15
//   spout_record --list
//   spout_record --sender=Warudo --raw=warudo.raw --seconds=10
//
// This links only SpoutLibrary_static, not versus-lib, so it runs without Qt on
// PATH. The ffmpeg search below therefore mirrors VideoEncoder::resolveFfmpegPath
// rather than calling it; keep the two in step if the resolver order changes.

#include <SpoutLibrary.h>

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

struct Options {
    std::string sender = "Warudo";
    std::string out;
    std::string raw;
    std::string ffmpeg;
    int fps = 30;
    int seconds = 15;
    bool list = false;
    bool help = false;
};

void printUsage() {
    std::printf(
        "spout_record - record a Spout2 sender to a lossless alpha-preserving file\n"
        "\n"
        "  --sender=NAME    Spout sender to record (default: Warudo)\n"
        "  --out=PATH       output file (default: <sender>.mov)\n"
        "  --fps=N          capture rate, paced (default: 30)\n"
        "  --seconds=N      how long to record (default: 15)\n"
        "  --raw=PATH       write the raw BGRA stream instead of encoding\n"
        "  --ffmpeg=PATH    use this ffmpeg.exe\n"
        "  --list           list available Spout senders and exit\n"
        "  --help           show this text\n"
        "\n"
        "Writes lossless qtrle in a .mov container, which carries alpha.\n"
        "Verify the result before trusting it:\n"
        "  ffprobe -v error -select_streams v:0 \\\n"
        "    -show_entries stream=pix_fmt,width,height,nb_frames \\\n"
        "    -of default=noprint_wrappers=1 <out>\n"
        "pix_fmt must be argb/bgra/rgba. yuv420p or nv12 means alpha was lost.\n");
}

bool startsWith(const std::string &value, const char *prefix) {
    return value.rfind(prefix, 0) == 0;
}

bool parseOptions(int argc, char **argv, Options &options) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i] ? argv[i] : "";
        if (arg == "--help" || arg == "-h") {
            options.help = true;
        } else if (arg == "--list") {
            options.list = true;
        } else if (startsWith(arg, "--sender=")) {
            options.sender = arg.substr(9);
        } else if (startsWith(arg, "--out=")) {
            options.out = arg.substr(6);
        } else if (startsWith(arg, "--raw=")) {
            options.raw = arg.substr(6);
        } else if (startsWith(arg, "--ffmpeg=")) {
            options.ffmpeg = arg.substr(9);
        } else if (startsWith(arg, "--fps=")) {
            options.fps = std::atoi(arg.substr(6).c_str());
        } else if (startsWith(arg, "--seconds=")) {
            options.seconds = std::atoi(arg.substr(10).c_str());
        } else {
            std::fprintf(stderr, "unknown option: %s\n", arg.c_str());
            return false;
        }
    }
    if (options.fps <= 0 || options.fps > 240) {
        std::fprintf(stderr, "--fps must be between 1 and 240\n");
        return false;
    }
    if (options.seconds <= 0) {
        std::fprintf(stderr, "--seconds must be positive\n");
        return false;
    }
    return true;
}

std::string executableDirectory() {
    char buffer[MAX_PATH]{};
    const DWORD length = GetModuleFileNameA(nullptr, buffer, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return std::string();
    }
    std::string path(buffer, length);
    const size_t slash = path.find_last_of("\\/");
    return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

bool fileExists(const std::string &path) {
    const DWORD attributes = GetFileAttributesA(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
        (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::string environmentValue(const char *name) {
    char buffer[MAX_PATH]{};
    const DWORD length = GetEnvironmentVariableA(name, buffer, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return std::string();
    }
    return std::string(buffer, length);
}

// Mirrors the documented resolver order: explicit override, then bundled
// app-local copies, then a development/CI override, then PATH only when
// explicitly allowed.
std::string resolveFfmpeg(const std::string &configured) {
    if (!configured.empty()) {
        return fileExists(configured) ? configured : std::string();
    }
    const std::string exeDir = executableDirectory();
    if (!exeDir.empty()) {
        const std::string bundled = exeDir + "\\ffmpeg\\bin\\ffmpeg.exe";
        if (fileExists(bundled)) {
            return bundled;
        }
        const std::string legacy = exeDir + "\\ffmpeg.exe";
        if (fileExists(legacy)) {
            return legacy;
        }
    }
    const std::string override = environmentValue("VERSUS_FFMPEG_PATH");
    if (!override.empty() && fileExists(override)) {
        return override;
    }
    if (environmentValue("VERSUS_ALLOW_SYSTEM_FFMPEG") == "1") {
        char found[MAX_PATH]{};
        if (SearchPathA(nullptr, "ffmpeg.exe", nullptr, MAX_PATH, found, nullptr) != 0) {
            return std::string(found);
        }
    }
    return std::string();
}

std::vector<std::string> listSenders() {
    std::vector<std::string> names;
    SPOUTLIBRARY *spout = GetSpout();
    if (!spout) {
        return names;
    }
    const int count = std::max(0, spout->GetSenderCount());
    for (int i = 0; i < count; ++i) {
        char name[256]{};
        if (spout->GetSender(i, name, static_cast<int>(sizeof(name)))) {
            names.push_back(name);
        }
    }
    spout->Release();
    return names;
}

// Statistics gathered from the written frames. These answer the two questions
// that decide how the recording may be used as a reference.
struct FrameStatistics {
    uint64_t framesWritten = 0;
    uint64_t duplicateFrames = 0;
    uint64_t pixelsSampled = 0;
    int alphaMin = 255;
    int alphaMax = 0;
    uint64_t alphaBinaryPixels = 0;   // alpha within 8 codes of 0 or 255
    uint64_t alphaZeroPixels = 0;
    uint64_t alphaPartialPixels = 0;
    uint64_t colourExceedsAlpha = 0;  // breaks the premultiplied invariant
};

// Premultiplied RGBA satisfies R,G,B <= A for every pixel. A single violation
// proves the data is straight (unassociated) alpha. Zero violations is
// consistent with premultiplied but cannot prove it for a dark image, so the
// report says "consistent with" rather than claiming certainty.
void accumulateSample(const uint8_t *pixels,
                      size_t pixelCount,
                      size_t sampleStride,
                      FrameStatistics &stats) {
    for (size_t i = 0; i < pixelCount; i += sampleStride) {
        const uint8_t b = pixels[i * 4 + 0];
        const uint8_t g = pixels[i * 4 + 1];
        const uint8_t r = pixels[i * 4 + 2];
        const uint8_t a = pixels[i * 4 + 3];

        stats.pixelsSampled++;
        stats.alphaMin = std::min(stats.alphaMin, static_cast<int>(a));
        stats.alphaMax = std::max(stats.alphaMax, static_cast<int>(a));
        if (a <= 8 || a >= 247) {
            stats.alphaBinaryPixels++;
        }
        if (a == 0) {
            stats.alphaZeroPixels++;
        } else if (a < 255) {
            stats.alphaPartialPixels++;
        }
        const int colourMax = std::max(static_cast<int>(r),
                                       std::max(static_cast<int>(g), static_cast<int>(b)));
        if (colourMax > static_cast<int>(a)) {
            stats.colourExceedsAlpha++;
        }
    }
}

void reportStatistics(const FrameStatistics &stats,
                      int width,
                      int height,
                      int fps,
                      const std::string &outputPath,
                      const std::string &rawPath) {
    const double seconds = static_cast<double>(stats.framesWritten) / static_cast<double>(fps);
    std::printf("\n--- recording summary ---\n");
    std::printf("frame size      : %dx%d (%zu bytes/frame)\n",
                width, height, static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);
    std::printf("frames written  : %llu (%.1f s at %d fps)\n",
                static_cast<unsigned long long>(stats.framesWritten), seconds, fps);
    if (stats.duplicateFrames > 0) {
        const double duplicatePercent =
            100.0 * static_cast<double>(stats.duplicateFrames) /
            static_cast<double>(std::max<uint64_t>(1, stats.framesWritten));
        std::printf("duplicate frames: %llu (%.1f%%) - sender was slower than %d fps\n",
                    static_cast<unsigned long long>(stats.duplicateFrames),
                    duplicatePercent,
                    fps);
        if (duplicatePercent > 20.0) {
            std::printf("                  lower --fps to match the sender for realistic motion\n");
        }
    }
    if (!outputPath.empty()) {
        std::printf("output          : %s\n", outputPath.c_str());
    }
    if (!rawPath.empty()) {
        std::printf("raw output      : %s\n", rawPath.c_str());
    }

    if (stats.pixelsSampled == 0) {
        std::printf("\nno pixels sampled - nothing was recorded\n");
        return;
    }

    const double binaryPercent =
        100.0 * static_cast<double>(stats.alphaBinaryPixels) /
        static_cast<double>(stats.pixelsSampled);
    const double transparentPercent =
        100.0 * static_cast<double>(stats.alphaZeroPixels) /
        static_cast<double>(stats.pixelsSampled);
    const double partialPercent =
        100.0 * static_cast<double>(stats.alphaPartialPixels) /
        static_cast<double>(stats.pixelsSampled);

    std::printf("\n--- alpha channel ---\n");
    std::printf("alpha range     : %d..%d\n", stats.alphaMin, stats.alphaMax);
    std::printf("near-binary     : %.2f%% of sampled pixels (within 8 codes of 0 or 255)\n",
                binaryPercent);
    std::printf("fully transparent: %.2f%%\n", transparentPercent);
    std::printf("partially transparent: %.2f%%\n", partialPercent);

    std::printf("\n--- premultiplication ---\n");
    if (stats.colourExceedsAlpha > 0) {
        const double violatingPercent =
            100.0 * static_cast<double>(stats.colourExceedsAlpha) /
            static_cast<double>(stats.pixelsSampled);
        std::printf("verdict         : STRAIGHT (unassociated) alpha\n");
        std::printf("  %llu sampled pixels (%.2f%%) have a colour channel greater than\n",
                    static_cast<unsigned long long>(stats.colourExceedsAlpha),
                    violatingPercent);
        std::printf("  alpha, which premultiplied data can never do.\n");
        std::printf("  The packer normalises the colour half to the straight-alpha wire\n");
        std::printf("  format: straight colour is copied as-is, a premultiplied sender is\n");
        std::printf("  un-premultiplied, and fully transparent pixels are forced to black.\n");
    } else {
        std::printf("verdict         : CONSISTENT WITH PREMULTIPLIED alpha\n");
        std::printf("  No sampled pixel has a colour channel greater than alpha, which is\n");
        std::printf("  the invariant premultiplied data must satisfy. This does not prove\n");
        std::printf("  it for a dark image; it does rule out bright straight-alpha content.\n");
    }

    if (stats.alphaMax == 0) {
        std::printf("\nWARNING: every sampled pixel is fully transparent. The sender is\n");
        std::printf("rendering nothing, or the wrong sender was recorded.\n");
    }
}

}  // namespace

int main(int argc, char **argv) {
    Options options;
    if (!parseOptions(argc, argv, options)) {
        printUsage();
        return 2;
    }
    if (options.help) {
        printUsage();
        return 0;
    }

    if (options.list) {
        const std::vector<std::string> senders = listSenders();
        if (senders.empty()) {
            std::printf("no Spout senders found\n");
            return 1;
        }
        std::printf("Spout senders:\n");
        for (const std::string &name : senders) {
            std::printf("  %s\n", name.c_str());
        }
        return 0;
    }

    if (options.out.empty()) {
        options.out = options.sender + ".mov";
    }

    std::string ffmpegPath;
    if (options.raw.empty()) {
        ffmpegPath = resolveFfmpeg(options.ffmpeg);
        if (ffmpegPath.empty()) {
            std::fprintf(stderr,
                "could not find ffmpeg.exe.\n"
                "Pass --ffmpeg=PATH, set VERSUS_FFMPEG_PATH, place it at\n"
                "<exe dir>\\ffmpeg\\bin\\ffmpeg.exe, or use --raw=PATH to write the\n"
                "raw BGRA stream instead.\n");
            return 1;
        }
        std::printf("ffmpeg          : %s\n", ffmpegPath.c_str());
    }

    // Discover the sender on a THROWAWAY instance, then release it.
    //
    // Calling GetSenderInfo on the instance that is subsequently used as the
    // receiver pre-populates that instance's cached sender state. IsUpdated()
    // then never reports the first attach, so GetSenderWidth()/Height() stay 0
    // forever: the sender resolves but no frame ever arrives, and the failure
    // looks like a sender problem rather than a receiver one. SpoutCapture
    // avoids this deliberately - a probe instance for discovery, released, and
    // then a fresh instance to receive (spout_capture.cpp:146-157, :179-188).
    unsigned int width = 0;
    unsigned int height = 0;
    HANDLE shareHandle = nullptr;
    DWORD senderFormat = 0;
    SPOUTLIBRARY *probe = GetSpout();
    if (!probe) {
        std::fprintf(stderr, "GetSpout failed - Spout is unavailable\n");
        return 1;
    }
    const bool foundSender =
        probe->GetSenderInfo(options.sender.c_str(), width, height, shareHandle, senderFormat);
    probe->Release();
    if (!foundSender || width == 0 || height == 0) {
        std::fprintf(stderr, "sender '%s' not found.\n", options.sender.c_str());
        const std::vector<std::string> senders = listSenders();
        if (!senders.empty()) {
            std::fprintf(stderr, "available senders:\n");
            for (const std::string &name : senders) {
                std::fprintf(stderr, "  %s\n", name.c_str());
            }
        } else {
            std::fprintf(stderr, "no Spout senders are currently active\n");
            std::fprintf(stderr,
                "\nIf the sender is definitely publishing, this process may not have\n"
                "access to the Spout sender registry. That happens when it is launched\n"
                "from a sandboxed, headless or service context, or from a different\n"
                "desktop session - the sender and receiver must share one interactive\n"
                "desktop. This was observed inside an automated agent harness: the\n"
                "repository's own SpoutCaptureTest failed the same way even with a\n"
                "sender confirmed publishing. Run spout_record from a normal\n"
                "interactive terminal on the sending machine.\n"
                "\nAlso confirm the name: Spout appends a suffix such as _1 when two\n"
                "senders share a name, so the registered name may not match (--list\n"
                "prints the registered names).\n");
        }
        return 1;
    }

    // A fresh instance receives; discovery state never touches it.
    SPOUTLIBRARY *receiver = GetSpout();
    if (!receiver) {
        std::fprintf(stderr, "GetSpout failed - Spout is unavailable\n");
        return 1;
    }
    if (!receiver->CreateOpenGL(nullptr)) {
        std::fprintf(stderr, "CreateOpenGL failed - Spout receiver could not start\n");
        receiver->Release();
        return 1;
    }
    receiver->SetReceiverName(options.sender.c_str());

    // Spout reports the sender's native format; the receive call below asks for
    // GL_BGRA so the buffer layout is fixed regardless.
    std::printf("sender          : %s\n", options.sender.c_str());
    std::printf("sender reports  : %ux%u (format %lu -> requested GL_BGRA)\n",
                width, height, static_cast<unsigned long>(senderFormat));

    // The probe's size is authoritative. The receiver does not report a sender
    // size until ReceiveImage has attached it, so waiting on GetSenderWidth()
    // here blocks forever even though the sender resolves perfectly. SpoutCapture
    // seeds its size from the probe (spout_capture.cpp:166-170) and then goes
    // straight to ReceiveImage, which is the call that actually attaches.
    std::printf("sender live     : %ux%u\n", width, height);
    std::printf("capture rate    : %d fps for %d s\n", options.fps, options.seconds);

    size_t frameBytes =
        static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
    std::vector<uint8_t> pixels(frameBytes, 0);

    // Attach by receiving. This is the call that opens the shared texture; the
    // retry covers the sender taking a moment to publish its first frame.
    bool attached = false;
    const auto attachDeadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < attachDeadline) {
        if (receiver->ReceiveImage(pixels.data(), GL_BGRA, false)) {
            attached = true;
            break;
        }
        receiver->IsUpdated();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (!attached) {
        std::fprintf(stderr,
            "sender '%s' resolved at %ux%u but no frame could be received in 10 s.\n"
            "\n"
            "The sender is registered but not delivering pixels. Two causes:\n"
            "  - it is not actively rendering (check its Spout output is streaming)\n"
            "  - it is on a different GPU than this process. Spout shares a texture\n"
            "    between processes, so both must be on the same adapter. If the\n"
            "    machine has more than one adapter, including a virtual display,\n"
            "    force both to the same GPU in Windows Settings > System > Display\n"
            "    > Graphics.\n",
            options.sender.c_str(), width, height);
        receiver->Release();
        return 1;
    }

    // If the receiver now reports a different non-zero size, the sender changed
    // between the probe and the attach. Honour it before the encoder starts,
    // because the container size cannot change afterwards.
    const unsigned int attachedWidth = receiver->GetSenderWidth();
    const unsigned int attachedHeight = receiver->GetSenderHeight();
    if (attachedWidth > 0 && attachedHeight > 0 &&
        (attachedWidth != width || attachedHeight != height)) {
        width = attachedWidth;
        height = attachedHeight;
        frameBytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
        pixels.assign(frameBytes, 0);
        std::printf("sender changed  : now %ux%u\n", width, height);
    }

    FILE *sink = nullptr;
    bool usingPipe = false;
    if (!options.raw.empty()) {
        sink = std::fopen(options.raw.c_str(), "wb");
        if (!sink) {
            std::fprintf(stderr, "could not open %s for writing\n", options.raw.c_str());
            receiver->Release();
            return 1;
        }
    } else {
        // -pix_fmt before -i sets the INPUT format; after the input it sets the
        // OUTPUT format. qtrle is lossless RLE and carries alpha in .mov.
        char command[2048]{};
        std::snprintf(command, sizeof(command),
            "\"\"%s\" -hide_banner -loglevel error -y "
            "-f rawvideo -pix_fmt bgra -video_size %ux%u -framerate %d -i - "
            "-an -c:v qtrle -pix_fmt argb \"%s\"\"",
            ffmpegPath.c_str(), width, height, options.fps, options.out.c_str());
        sink = _popen(command, "wb");
        if (!sink) {
            std::fprintf(stderr, "could not start ffmpeg\n");
            receiver->Release();
            return 1;
        }
        usingPipe = true;
    }

    FrameStatistics stats;
    long lastSenderFrame = -1;
    const auto frameInterval =
        std::chrono::microseconds(1000000 / std::max(1, options.fps));
    auto nextDue = std::chrono::steady_clock::now();
    const auto deadline = nextDue + std::chrono::seconds(options.seconds);
    int receiveFailures = 0;
    bool sizeChanged = false;
    bool writeFailed = false;

    while (std::chrono::steady_clock::now() < deadline) {
        // Only a non-zero change is a real resize. A transient 0 reading means
        // the receiver briefly lost the sender and must not abort the capture.
        const unsigned int loopWidth = receiver->GetSenderWidth();
        const unsigned int loopHeight = receiver->GetSenderHeight();
        if (loopWidth > 0 && loopHeight > 0 &&
            (loopWidth != width || loopHeight != height)) {
            std::fprintf(stderr,
                "\nsender resized to %ux%u after %llu frames\n",
                loopWidth, loopHeight,
                static_cast<unsigned long long>(stats.framesWritten));
            sizeChanged = true;
            break;
        }

        const bool received = receiver->ReceiveImage(pixels.data(), GL_BGRA, false);
        if (!received) {
            if (++receiveFailures >= 30) {
                std::fprintf(stderr, "\nreceive failed repeatedly - sender stopped?\n");
                break;
            }
        } else {
            receiveFailures = 0;
            const long senderFrame = receiver->GetSenderFrame();
            if (senderFrame > 0 && senderFrame == lastSenderFrame) {
                stats.duplicateFrames++;
            }
            lastSenderFrame = senderFrame;

            if (std::fwrite(pixels.data(), 1, frameBytes, sink) != frameBytes) {
                writeFailed = true;
                break;
            }
            stats.framesWritten++;

            // Sample every 16th pixel to keep the check cheap on 1080p frames.
            accumulateSample(pixels.data(), frameBytes / 4u, 16u, stats);

            if (stats.framesWritten % static_cast<uint64_t>(options.fps) == 0) {
                std::printf("\rrecorded %llu frames (%.0f s)",
                            static_cast<unsigned long long>(stats.framesWritten),
                            static_cast<double>(stats.framesWritten) / options.fps);
                std::fflush(stdout);
            }
        }

        nextDue += frameInterval;
        const auto now = std::chrono::steady_clock::now();
        if (nextDue > now) {
            std::this_thread::sleep_for(nextDue - now);
        } else {
            nextDue = now;
        }
    }
    std::printf("\n");

    if (usingPipe) {
        const int exitCode = _pclose(sink);
        if (exitCode != 0) {
            std::fprintf(stderr, "ffmpeg exited with code %d\n", exitCode);
        }
    } else if (sink) {
        std::fclose(sink);
    }
    receiver->Release();

    if (sizeChanged) {
        std::fprintf(stderr,
            "sender resolution changed during recording; the partial file is not usable.\n");
    }
    if (writeFailed) {
        std::fprintf(stderr, "write failed - the encoder stopped accepting data.\n");
    }

    reportStatistics(stats, static_cast<int>(width), static_cast<int>(height),
                     options.fps, options.raw.empty() ? options.out : std::string(),
                     options.raw);

    if (!options.raw.empty()) {
        const std::string rawPath = options.raw;
        std::printf("\nconvert with:\n");
        std::printf("  ffmpeg -f rawvideo -pix_fmt bgra -video_size %ux%u -framerate %d \\\n",
                    width, height, options.fps);
        std::printf("    -i \"%s\" -an -c:v qtrle -pix_fmt argb \"%s\"\n",
                    rawPath.c_str(), options.out.c_str());
    } else {
        std::printf("\nverify with:\n");
        std::printf("  ffprobe -v error -select_streams v:0 "
                    "-show_entries stream=pix_fmt,width,height,nb_frames "
                    "-of default=noprint_wrappers=1 \"%s\"\n", options.out.c_str());
        std::printf("pix_fmt must be argb/bgra/rgba; yuv420p or nv12 means alpha was lost.\n");
    }

    if (stats.framesWritten == 0) {
        return 1;
    }
    return (sizeChanged || writeFailed) ? 1 : 0;
}
