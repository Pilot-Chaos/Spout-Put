#pragma once

#include <spdlog/common.h>

#include <filesystem>
#include <string>

#ifdef _WIN32
#include <windows.h>
#endif

// Two conversions that exist because a Windows path travels through this project as UTF-8 std::string.
//
// MSVC decodes a narrow std::string through the ANSI codepage, and spdlog without
// SPDLOG_WCHAR_FILENAMES hands the path to a narrow fopen. A profile folder outside that codepage
// (CJK, some Cyrillic and Greek, emoji) is then mangled into '?' characters before any file is
// opened, so the card or the crash report silently loses its log. Every call site keeps its
// std::string signature; the conversion happens here, at the boundary where the string becomes a
// path or a spdlog filename.
namespace versus::diagnostics {

// The UTF-8 text as a filesystem path, decoded as UTF-8 rather than as the ANSI codepage.
inline std::filesystem::path utf8Path(const std::string &utf8Text)
{
#ifdef _WIN32
    // MultiByteToWideChar counts the terminating NUL, so the buffer must have room for it: size the
    // string to `needed`, pass `needed`, then drop the terminator. Sizing to needed - 1 and passing
    // `needed` writes the NUL one past the end of the string's storage.
    const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8Text.c_str(), -1, nullptr, 0);
    if (needed > 1) {
        std::wstring wide(static_cast<std::size_t>(needed), L'\0');
        const int written =
            MultiByteToWideChar(CP_UTF8, 0, utf8Text.c_str(), -1, wide.data(), needed);
        if (written > 0) {
            wide.resize(static_cast<std::size_t>(written - 1));
        }
        return std::filesystem::path(wide);
    }
    return std::filesystem::path(std::wstring(utf8Text.begin(), utf8Text.end()));
#else
    return std::filesystem::path(utf8Text);
#endif
}

// A path as the UTF-8 std::string the rest of the project passes around. path::string() would
// convert through the ANSI codepage and lose every character outside it.
inline std::string utf8Text(const std::filesystem::path &path)
{
    const std::u8string u8 = path.u8string();
    return std::string(u8.begin(), u8.end());
}

// spdlog opens its sinks with spdlog::filename_t: a wide string when SPDLOG_WCHAR_FILENAMES is on
// (which this project defines for every spdlog consumer), a std::string otherwise. Asking spdlog
// what that type is beats re-testing the macro here, which is also how the sink resolves it.
// (Two overloads instead of if constexpr: outside a template both branches of if constexpr are still
// type-checked, so the narrow return would be an error in a wide build.)
inline std::wstring spdlogFilenameWide(const std::string &utf8Text)
{
    return utf8Path(utf8Text).wstring();
}

inline std::string spdlogFilenameNarrow(const std::string &utf8Text)
{
    return utf8Text;
}

inline spdlog::filename_t spdlogFilename(const std::string &utf8Text)
{
#if defined(SPDLOG_WCHAR_FILENAMES)
    return spdlogFilenameWide(utf8Text);
#else
    return spdlogFilenameNarrow(utf8Text);
#endif
}

}  // namespace versus::diagnostics
