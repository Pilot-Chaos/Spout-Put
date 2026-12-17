#include "versus/receiver/receiver_diagnostics.h"

#include <exception>
#include <filesystem>
#include <string>

#ifdef _WIN32
#include <windows.h>
#include <dxgi.h>
#include <mfapi.h>
#include <mftransform.h>
#include <mfidl.h>
#include <mferror.h>
#include <objbase.h>
#include <wrl/client.h>
#endif

namespace versus::receiver {

namespace {

std::string describeError(const char *what)
{
    return what != nullptr ? std::string(what) : std::string("unknown");
}

#ifdef _WIN32

std::string hresultText(long hr)
{
    char buffer[16] = {};
    std::snprintf(buffer, sizeof(buffer), "0x%08lx", static_cast<unsigned long>(hr));
    return buffer;
}

// The OS build the way the app already reports it elsewhere: the runtime version, not the
// compatibility-shimmed one GetVersionEx returns.
void readOsVersion(std::string &version, std::string &build)
{
    using RtlGetVersionFn = LONG(WINAPI *)(PRTL_OSVERSIONINFOW);
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll == nullptr) {
        return;
    }
    const auto rtlGetVersion =
        reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"));
    if (rtlGetVersion == nullptr) {
        return;
    }
    RTL_OSVERSIONINFOW info{};
    info.dwOSVersionInfoSize = sizeof(info);
    if (rtlGetVersion(&info) != 0) {
        return;
    }
    version = std::to_string(info.dwMajorVersion) + "." + std::to_string(info.dwMinorVersion) +
              "." + std::to_string(info.dwBuildNumber);
    build = std::to_string(info.dwBuildNumber);
}

void readAdapter(HardwareCapabilities &capabilities)
{
    IDXGIFactory *factory = nullptr;
    const HRESULT created =
        CreateDXGIFactory(__uuidof(IDXGIFactory), reinterpret_cast<void **>(&factory));
    if (FAILED(created) || factory == nullptr) {
        capabilities.error = "CreateDXGIFactory failed " + hresultText(created);
        return;
    }
    IDXGIAdapter *adapter = nullptr;
    const HRESULT enumerated = factory->EnumAdapters(0, &adapter);
    if (FAILED(enumerated) || adapter == nullptr) {
        capabilities.error = "EnumAdapters failed " + hresultText(enumerated);
        factory->Release();
        return;
    }
    DXGI_ADAPTER_DESC description{};
    if (SUCCEEDED(adapter->GetDesc(&description))) {
        capabilities.gpuDevice = wideToUtf8(description.Description);
        capabilities.gpuVendor = std::to_string(description.VendorId);
    }
    // The adapter description carries no driver version; the UMD version the user-mode driver
    // reports is the one a tester needs to compare against a known-bad build.
    LARGE_INTEGER umdVersion{};
    if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umdVersion))) {
        capabilities.gpuDriver = std::to_string(HIWORD(umdVersion.HighPart)) + "." +
                                 std::to_string(LOWORD(umdVersion.HighPart)) + "." +
                                 std::to_string(HIWORD(umdVersion.LowPart)) + "." +
                                 std::to_string(LOWORD(umdVersion.LowPart));
    }
    adapter->Release();
    factory->Release();
}

// Whether one enumerated decoder MFT keeps frames on the GPU.
//
// Registration flags first: a vendor MFT that registers itself as MFT_ENUM_FLAG_HARDWARE needs no
// activation. Then the attribute on the activate, which some MFTs publish without being instantiated.
// Finally the activated transform's own attributes — this is how Microsoft's built-in H.264/HEVC
// DXVA decoders answer, and they are registered under SYNCMFT/ASYNCMFT, so nothing about the
// enumeration alone marks them as hardware.
bool decoderIsD3d11Aware(IMFActivate *activate)
{
    UINT32 transformFlags = 0;
    if (SUCCEEDED(activate->GetUINT32(MF_TRANSFORM_FLAGS_Attribute, &transformFlags)) &&
        (transformFlags & MFT_ENUM_FLAG_HARDWARE) != 0) {
        return true;
    }
    UINT32 awareOnActivate = 0;
    if (SUCCEEDED(activate->GetUINT32(MF_SA_D3D11_AWARE, &awareOnActivate)) &&
        awareOnActivate != 0) {
        return true;
    }
    Microsoft::WRL::ComPtr<IMFTransform> transform;
    if (FAILED(activate->ActivateObject(IID_PPV_ARGS(&transform))) || transform == nullptr) {
        return false;
    }
    bool aware = false;
    {
        Microsoft::WRL::ComPtr<IMFAttributes> attributes;
        if (SUCCEEDED(transform->GetAttributes(&attributes)) && attributes != nullptr) {
            UINT32 transformAware = 0;
            aware = SUCCEEDED(attributes->GetUINT32(MF_SA_D3D11_AWARE, &transformAware)) &&
                    transformAware != 0;
        }
    }
    transform.Reset();
    // An activated MFT holds its resources - for a decoder, GPU surfaces - until it is shut down.
    // The probe runs once per process but over three codecs, and a caller that only wants the answer
    // must not leave three live decoders behind for the session.
    activate->ShutdownObject();
    return aware;
}

// One codec's totals. ONE enumeration with every flag that can return a decoder, then a per-MFT
// classification.
//
// The flags used to be split into a plain enumeration and a MFT_ENUM_FLAG_HARDWARE one, with the
// hardware count taken as the difference. That is wrong by construction: MFT_ENUM_FLAG_HARDWARE
// makes MFTEnumEx return the software MFTs too, so the difference is zero for any machine whose
// decoders are all D3D11-aware built-ins, which is exactly the common configuration. A failed
// enumeration returns -1 on every output and names the failure, so a broken driver call never reads
// as "this machine has no decoder".
void readDecoderCounts(const GUID &subtype, int &total, int &hardware, int &software,
                       std::string &error)
{
    MFT_REGISTER_TYPE_INFO inputType{MFMediaType_Video, subtype};
    IMFActivate **activates = nullptr;
    UINT32 count = 0;
    const UINT32 flags = MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_HARDWARE |
                         MFT_ENUM_FLAG_SORTANDFILTER;
    const HRESULT hr =
        MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, flags, &inputType, nullptr, &activates, &count);

    int hardwareCount = 0;
    int softwareCount = 0;
    if (SUCCEEDED(hr) && activates != nullptr) {
        for (UINT32 i = 0; i < count; ++i) {
            if (activates[i] == nullptr) {
                continue;
            }
            if (decoderIsD3d11Aware(activates[i])) {
                ++hardwareCount;
            } else {
                ++softwareCount;
            }
            activates[i]->Release();
        }
    }
    if (activates != nullptr) {
        // CoTaskMemFree takes void*, so the implicit down-conversion of an IMFActivate** is made
        // explicit: the array MFTEnumEx allocated is what is being freed, not one more pointer
        // level of it.
        CoTaskMemFree(static_cast<void *>(activates));
    }
    if (FAILED(hr)) {
        if (error.empty()) {
            error = "MFTEnumEx failed " + hresultText(hr);
        }
        total = -1;
        hardware = -1;
        software = -1;
        return;
    }
    total = hardwareCount + softwareCount;
    hardware = hardwareCount;
    software = softwareCount;
}

#endif

// The bundled FFmpeg DLLs sit next to the executable under ffmpeg/bin; presence is what decides
// whether the in-process fallback can load, so it is checked rather than assumed.
#ifdef _WIN32

void readFfmpeg(HardwareCapabilities &capabilities)
{
    wchar_t modulePath[MAX_PATH] = {};
    const DWORD length = GetModuleFileNameW(nullptr, modulePath, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return;
    }
    const std::filesystem::path binary(modulePath);
    const std::filesystem::path ffmpegBin = binary.parent_path() / "ffmpeg" / "bin";
    std::error_code error;
    capabilities.ffmpegPresent = std::filesystem::exists(ffmpegBin / "avcodec-62.dll", error) ||
                                 std::filesystem::exists(ffmpegBin / "avcodec-61.dll", error) ||
                                 std::filesystem::exists(ffmpegBin / "avcodec-60.dll", error);
    const int value = capabilities.ffmpegPresent ? 1 : 0;
    capabilities.ffmpegH264 = value;
    capabilities.ffmpegHevc = value;
    capabilities.ffmpegAv1 = value;
}

#endif  // _WIN32

}  // namespace

#ifdef _WIN32
std::string wideToUtf8(const wchar_t *text)
{
    if (text == nullptr) {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) {
        return {};
    }
    // Sized to the byte count Win32 reported INCLUDING the terminator, then trimmed. Writing
    // `needed` bytes into a string sized `needed - 1` puts that terminator past the end of the
    // string, which is formally out of bounds even though MSVC leaves room for it.
    std::string bytes(static_cast<std::size_t>(needed), '\0');
    const int written =
        WideCharToMultiByte(CP_UTF8, 0, text, -1, bytes.data(), needed, nullptr, nullptr);
    if (written <= 1) {
        return {};
    }
    bytes.resize(static_cast<std::size_t>(written - 1));
    return bytes;
}
#endif

HardwareCapabilities probeHardwareCapabilities()
{
    HardwareCapabilities capabilities;
#ifdef _WIN32
    try {
        readOsVersion(capabilities.osVersion, capabilities.osBuild);
        readAdapter(capabilities);

        // Ensure COM is initialized on the calling thread before MFStartup / MFTEnumEx.
        struct ThreadComGuard {
            HRESULT hr = E_FAIL;
            ThreadComGuard() : hr(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
            ~ThreadComGuard() {
                if (SUCCEEDED(hr)) {
                    CoUninitialize();
                }
            }
        };
        thread_local ThreadComGuard comGuard;
        (void)comGuard;

        // Media Foundation is process-scoped. This probe used to start it LITE and shut it down again on
        // every call, which tore the runtime down under any object built afterwards (finding D1). One
        // start, never a shutdown; the loader owns the teardown at exit.
        static const HRESULT started = MFStartup(MF_VERSION, MFSTARTUP_LITE);
        if (SUCCEEDED(started)) {
            readDecoderCounts(MFVideoFormat_H264, capabilities.mfH264, capabilities.mfH264Hardware,
                              capabilities.mfH264Software, capabilities.error);
            readDecoderCounts(MFVideoFormat_HEVC, capabilities.mfHevc, capabilities.mfHevcHardware,
                              capabilities.mfHevcSoftware, capabilities.error);
            readDecoderCounts(MFVideoFormat_AV1, capabilities.mfAv1, capabilities.mfAv1Hardware,
                              capabilities.mfAv1Software, capabilities.error);
            // no MFShutdown: the process owns the runtime
        } else {
            capabilities.error = "MFStartup failed " + hresultText(started);
        }
        readFfmpeg(capabilities);
    } catch (const std::exception &exception) {
        capabilities.error = describeError(exception.what());
    } catch (...) {
        capabilities.error = "hardware probe threw an unknown exception";
    }
#endif
    return capabilities;
}

nlohmann::json hardwareReportJson(const HardwareCapabilities &capabilities)
{
    nlohmann::json report;
    report["gpu"] = {{"vendor", capabilities.gpuVendor},
                     {"device", capabilities.gpuDevice},
                     {"driver", capabilities.gpuDriver}};
    report["os"] = {{"version", capabilities.osVersion}, {"build", capabilities.osBuild}};
    report["mf_decoders"] = {{"h264", capabilities.mfH264},
                             {"hevc", capabilities.mfHevc},
                             {"av1", capabilities.mfAv1}};
    // The totals above hide whether a decoder can keep a frame on the GPU, which is the difference
    // between receiving 4K and dropping it.
    report["mf_decoder_kinds"] = {
        {"h264", {{"hardware", capabilities.mfH264Hardware}, {"software", capabilities.mfH264Software}}},
        {"hevc", {{"hardware", capabilities.mfHevcHardware}, {"software", capabilities.mfHevcSoftware}}},
        {"av1", {{"hardware", capabilities.mfAv1Hardware}, {"software", capabilities.mfAv1Software}}},
    };
    report["ffmpeg"] = {{"present", capabilities.ffmpegPresent},
                        {"h264", capabilities.ffmpegH264},
                        {"hevc", capabilities.ffmpegHevc},
                        {"av1", capabilities.ffmpegAv1},
                        {"source", "dll-presence"}};
    // Always present, empty when the probe succeeded: a consumer can test one key.
    report["error"] = capabilities.error;
    return report;
}

nlohmann::json hardwareReportFrom(const std::function<HardwareCapabilities()> &probe)
{
    try {
        return hardwareReportJson(probe());
    } catch (const std::exception &exception) {
        HardwareCapabilities failed;
        failed.error = describeError(exception.what());
        return hardwareReportJson(failed);
    } catch (...) {
        HardwareCapabilities failed;
        failed.error = "hardware probe threw an unknown exception";
        return hardwareReportJson(failed);
    }
}

const HardwareCapabilities &cachedHardwareCapabilities()
{
    // Function-local static: probed on first use, thread-safe since C++11, and never again - the
    // diagnostics endpoint is polled and must not restart Media Foundation on every request.
    static const HardwareCapabilities cached = probeHardwareCapabilities();
    return cached;
}

nlohmann::json hardwareReport()
{
    // Cached: see cachedHardwareCapabilities().
    return hardwareReportJson(cachedHardwareCapabilities());
}

nlohmann::json receiveDiagnosticsJson(const std::vector<ReceiverCardDiagnostics> &cards)
{
    nlohmann::json receive = nlohmann::json::array();
    for (const ReceiverCardDiagnostics &card : cards) {
        nlohmann::json entry;
        entry["card"] = card.card;
        entry["state"] = card.state;
        entry["pid"] = card.pid;
        entry["log_path"] = card.logPath;
        entry["url"] = card.url;
        entry["sender_name"] = card.senderName;
        entry["codec"] = card.codec;
        entry["decoder_backend"] = card.decoderBackend;
        entry["coded_width"] = card.codedWidth;
        entry["coded_height"] = card.codedHeight;
        entry["display_width"] = card.displayWidth;
        entry["display_height"] = card.displayHeight;
        entry["fps"] = card.fps;
        entry["bitrate_kbps"] = card.bitrateKbps;
        entry["buffer_ms"] = card.bufferMs;
        entry["late_drops"] = card.lateDrops;
        // Keys are always present. A metric is null until measured: neither a decode time before
        // the first access unit nor an audio offset without a render clock is honestly zero.
        entry["decode_ms"] = nullptr;
        if (card.decodeMs.has_value()) {
            entry["decode_ms"] = *card.decodeMs;
        }
        entry["av_offset_ms"] = nullptr;
        if (card.avOffsetMs.has_value()) {
            entry["av_offset_ms"] = *card.avOffsetMs;
        }
        entry["rtt_ms"] = nullptr;
        if (card.rttMs.has_value()) {
            entry["rtt_ms"] = *card.rttMs;
        }
        entry["reconnects"] = card.reconnects;
        entry["last_error"] = card.lastError;
        receive.push_back(std::move(entry));
    }
    return receive;
}

}  // namespace versus::receiver
