#pragma once

#include <filesystem>
#include <string>

#include "versus/diagnostics/utf8_paths.h"

// The parent process's log location, kept out of main.cpp so a test can drive it. The path travels
// as UTF-8 std::string: a Windows profile folder outside the ANSI codepage must survive from the
// environment read to the sink open, and every narrow conversion in between mangles it into '?'.
namespace versus::diagnostics {

inline std::string parentLogDirectory()
{
    std::filesystem::path base;
#ifdef _WIN32
    // Wide read: getenv() decodes through the ANSI codepage, so the text it returns is already
    // lossy for a non-ASCII profile.
    wchar_t buffer[32768] = {};
    const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", buffer, 32768);
    base = (length > 0 && length < 32768) ? std::filesystem::path(std::wstring(buffer, length))
                                          : std::filesystem::current_path();
#else
    base = std::filesystem::current_path();
#endif
    base /= "SpoutPut";
    base /= "logs";
    std::error_code error;
    std::filesystem::create_directories(base, error);
    return utf8Text(base);
}

inline std::string parentLogFilePath()
{
    return utf8Text(utf8Path(parentLogDirectory()) / "spout-put-debug.log");
}

// A second instance must not truncate or mix into the first one's active log, so it logs beside it
// with its own name. Built from the wide path, never from the narrow text.
inline std::string uniqueParentLogFilePath(const std::string &defaultLogPath,
                                           const std::string &instanceId)
{
    const std::filesystem::path defaultPath = utf8Path(defaultLogPath);
    const std::wstring name = defaultPath.stem().wstring() + L"-" +
                              utf8Path(instanceId).wstring() + defaultPath.extension().wstring();
    return utf8Text(defaultPath.parent_path() / name);
}

}  // namespace versus::diagnostics
