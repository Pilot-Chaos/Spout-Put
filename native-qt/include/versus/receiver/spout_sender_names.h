#pragma once

#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace versus::receiver {

// Read-only, non-purging read of Spout's shared sender-name set.
//
// Spout's own GetSenderCount()/GetSenderList() are destructive enumerators: for every name they call
// getSharedInfo() and, if it fails even momentarily (a sender recreating its shared texture on a
// resolution change, an access mutex held, a process mid-restart), they call ReleaseSenderName().
// A live Warudo or VTube Studio sender then disappears from the registry for every consumer, OBS
// included, until it republishes. This reads the 256-byte slot table and never deletes anything;
// a torn read at worst misses one poll.
inline std::vector<std::string> readSpoutSenderNames()
{
    std::vector<std::string> names;
#ifdef _WIN32
    HANDLE mapping = OpenFileMappingA(FILE_MAP_READ, FALSE, "SpoutSenderNames");
    if (mapping == nullptr) {
        return names;
    }
    const char *view = static_cast<const char *>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
    if (view != nullptr) {
        // The mapping is maxSenders * 256 bytes. bound the scan by the mapped region rather than
        // assuming the configured maximum. ("slots" is a Qt macro in the GUI translation unit.)
        std::size_t slotCount = 256;
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(view, &mbi, sizeof(mbi)) != 0 && mbi.RegionSize >= 256) {
            slotCount = mbi.RegionSize / 256;
            if (slotCount > 256) {
                slotCount = 256;
            }
        }
        for (std::size_t i = 0; i < slotCount; ++i) {
            const char *slot = view + (i * 256);
            if (slot[0] == '\0') {
                break;
            }
            std::string name;
            for (std::size_t n = 0; n < 256 && slot[n] != '\0'; ++n) {
                name.push_back(slot[n]);
            }
            if (!name.empty()) {
                names.push_back(std::move(name));
            }
        }
        UnmapViewOfFile(view);
    }
    CloseHandle(mapping);
#endif
    return names;
}

}  // namespace versus::receiver
