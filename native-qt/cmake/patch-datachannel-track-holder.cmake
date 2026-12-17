# Keep an emplaced local track strongly alive for the lifetime of its connection.
#
# PeerConnection::emplaceTrack stores the track in mTracks / mTrackLines as weak_ptr, and the public
# addTrack hands the caller a SECOND rtc::Track that wraps the emplaced one. Nothing then owns the
# emplaced track, so its weak entry expires as soon as addTrack returns. populateLocalDescription()
# looks the mid up, finds the entry dead, reciprocates the remote media and calls markRemoved(), and
# Entry::generateSdp writes `m=<media> 0`: the answer rejects the section.
#
# Measured in t107 with temporary instrumentation:
#   LD-DIAG create pc=…8B080 mid=[video] removed=0 track=…95D0
#   LD-DIAG remote mid=[video] found=1
#   LD-DIAG lock alive=0 trackmid=[]
#
# Two source files change: a strong holder beside mTrackLines (impl/peerconnection.hpp) and the
# emplaceTrack create branch pushing into it while pruning closed entries (impl/peerconnection.cpp).
# The pinned source remains MPL-2.0; this script is the complete, reproducible source modification and
# fails loudly if either file is neither the pinned original nor the patched result.
function(game_capture_patch_datachannel_track_holder source_dir)
    set(hpp "${source_dir}/src/impl/peerconnection.hpp")
    set(cpp "${source_dir}/src/impl/peerconnection.cpp")
    if(NOT EXISTS "${hpp}" OR NOT EXISTS "${cpp}")
        message(FATAL_ERROR "libdatachannel impl/peerconnection sources are missing under ${source_dir}")
    endif()

    set(hpp_original "5d68fff588d20cf3e46cfa15a1c9d6cd6b65ceb494abcfe420c6ffe1c067b62c")
    set(hpp_patched "34d94582b54aa923ed6abaeed3fb5874d5ca753872149208752e39b5fc51bd33")
    set(cpp_original "dec7f1ab0a44a2797cff9f43bc606cd3e3c50e0ddcb25c778448052fe24b4647")
    set(cpp_patched "53597726ff0e5821f43c6dd9f3301b044b0751390a5fff2991bb67d195cb2e2f")

    file(READ "${hpp}" header)
    string(REPLACE "\r\n" "\n" header "${header}")
    file(READ "${cpp}" source)
    string(REPLACE "\r\n" "\n" source "${source}")
    string(SHA256 header_digest "${header}")
    string(SHA256 source_digest "${source}")

    if(header_digest STREQUAL hpp_patched AND source_digest STREQUAL cpp_patched)
        return()
    endif()
    if(NOT header_digest STREQUAL hpp_original OR NOT source_digest STREQUAL cpp_original)
        message(FATAL_ERROR
            "libdatachannel impl/peerconnection.{hpp,cpp} differ from the pinned source; review the "
            "track holder before updating the dependency")
    endif()

    string(REPLACE
        "\tstd::vector<weak_ptr<Track>> mTrackLines;                    // by SDP order"
        "\tstd::vector<weak_ptr<Track>> mTrackLines;                    // by SDP order\n\tstd::vector<shared_ptr<Track>> mTrackHolders;                // strong: keeps an emplaced local track alive"
        header "${header}")
    string(REPLACE
        "\t\ttrack = std::make_shared<Track>(weak_from_this(), std::move(description));\n\t\tmTracks.emplace(std::make_pair(track->mid(), track));\n\t\tmTrackLines.emplace_back(track);"
        "\t\ttrack = std::make_shared<Track>(weak_from_this(), std::move(description));\n\t\tmTracks[track->mid()] = track;\n\t\tmTrackLines.emplace_back(track);\n\t\t// mTracks holds tracks weakly by design and addTrack hands the caller a second facade\n\t\t// handle, so nothing else keeps an emplaced local track alive: without this hold the\n\t\t// entry expires and populateLocalDescription() marks the answer section removed.\n\t\tmTrackHolders.erase(std::remove_if(mTrackHolders.begin(), mTrackHolders.end(),\n\t\t                                   [](const shared_ptr<Track> &held) {\n\t\t\t                                   return !held || held->isClosed();\n\t\t                                   }),\n\t\t                    mTrackHolders.end());\n\t\tmTrackHolders.emplace_back(track);"
        source "${source}")

    string(SHA256 header_digest "${header}")
    string(SHA256 source_digest "${source}")
    if(NOT header_digest STREQUAL hpp_patched OR NOT source_digest STREQUAL cpp_patched)
        message(FATAL_ERROR "libdatachannel track holder did not produce the expected sources")
    endif()
    file(WRITE "${hpp}" "${header}")
    file(WRITE "${cpp}" "${source}")
    message(STATUS "Applied libdatachannel track holder (the connection owns its emplaced tracks)")
endfunction()
