# Make libdatachannel's answer m-lines usable when the local ICE candidate is resolved but carries
# port 0.
#
# Description::generateSdp takes ONE port from the local description's default candidate and writes it
# into every m-line (src/description.cpp); Entry::generateSdp emits `m=<media> <port>`. On this machine
# the default candidate is resolved with a real host address and port 0, so every section of the
# viewer's answer went out as `m=video 0` / `m=audio 0`. Port 0 in an answer is a rejection (RFC 8843
# bundle-only reading), so a VDO.Ninja publisher stops sending - measured in t105, with the answer's
# `c=IN IP4 <real address>` proving the candidate was resolved rather than unresolved.
#
# The change is one expression: fall back to the discard port (9) when the candidate port is 0, the
# same fallback the code already uses when there is no resolved candidate at all. The pinned source
# remains MPL-2.0; this script is the complete, reproducible source modification, and it fails loudly
# if the file is neither the pinned original nor the patched result.
function(game_capture_patch_datachannel_answer_port source_dir)
    set(path "${source_dir}/src/description.cpp")
    if(NOT EXISTS "${path}")
        message(FATAL_ERROR "libdatachannel description.cpp is missing at ${path}")
    endif()
    file(READ "${path}" source)
    string(REPLACE "\r\n" "\n" source "${source}")
    string(SHA256 digest "${source}")
    set(original "4015053a43865aff388de4b12d542188ec94c9e8fbae25b481175bb30b6afc10")
    set(patched "5a679d8bca614dac0b2de96836ab74746b832593b602364b058eb27774b6b53f")
    if(digest STREQUAL patched)
        return()
    endif()
    if(NOT digest STREQUAL original)
        message(FATAL_ERROR
            "libdatachannel description.cpp differs from the pinned source; review the answer-port "
            "fallback before updating the dependency")
    endif()
    string(REPLACE
        "\t    cand && cand->isResolved() ? *cand->port() : 9; // Port 9 is the discard protocol"
        "\t    cand && cand->isResolved() && *cand->port() != 0 ? *cand->port()\n\t        : 9; // Port 9 is the discard protocol, and a resolved candidate with port 0 is not usable"
        source "${source}")
    string(SHA256 digest "${source}")
    if(NOT digest STREQUAL patched)
        message(FATAL_ERROR "libdatachannel answer-port fallback did not produce the expected source")
    endif()
    file(WRITE "${path}" "${source}")
    message(STATUS "Applied libdatachannel answer-port fallback (resolved candidate port 0 -> 9)")
endfunction()
