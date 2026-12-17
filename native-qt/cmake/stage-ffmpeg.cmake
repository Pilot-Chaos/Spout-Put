# Stage the FFmpeg bundle into the build tree when it is not already there, or when the configured
# source changed.
#
# Replacing the directory on every build deletes ffmpeg.exe while tests or fixture generation are
# running it, which fails the unrelated link and leaves stale test binaries behind. The runtime
# bundle is immutable for a given build, so the copy is skipped unless the destination is missing or
# the recorded source moved: the stamp file holds the source path that was staged, and a reconfigure
# with a new VERSUS_FFMPEG_ROOT re-stages instead of silently keeping the old bundle.
if(NOT DEFINED VERSUS_FFMPEG_SOURCE OR NOT DEFINED VERSUS_FFMPEG_DEST)
    message(FATAL_ERROR "stage-ffmpeg.cmake requires VERSUS_FFMPEG_SOURCE and VERSUS_FFMPEG_DEST")
endif()

set(_staged_stamp "")
if(DEFINED VERSUS_FFMPEG_STAMP AND EXISTS "${VERSUS_FFMPEG_STAMP}")
    file(READ "${VERSUS_FFMPEG_STAMP}" _staged_stamp)
    string(STRIP "${_staged_stamp}" _staged_stamp)
endif()

set(_source_digest "")
if(EXISTS "${VERSUS_FFMPEG_SOURCE}/bundle-manifest.json")
    file(SHA256 "${VERSUS_FFMPEG_SOURCE}/bundle-manifest.json" _source_digest)
elseif(EXISTS "${VERSUS_FFMPEG_SOURCE}/SHA256SUMS.txt")
    file(SHA256 "${VERSUS_FFMPEG_SOURCE}/SHA256SUMS.txt" _source_digest)
elseif(EXISTS "${VERSUS_FFMPEG_SOURCE}/bin/ffmpeg.exe")
    file(SHA256 "${VERSUS_FFMPEG_SOURCE}/bin/ffmpeg.exe" _source_digest)
endif()
set(_expected_stamp "${VERSUS_FFMPEG_SOURCE}|${_source_digest}")

# Any avcodec major is acceptable: ffmpeg_decoder.cpp derives the DLL names it loads from the
# LIBAVCODEC_VERSION_MAJOR and LIBAVUTIL_VERSION_MAJOR headers it was built against, so a hardcoded
# major would delete and recopy a valid bundle on every build. Require both DLL families to exist.
file(GLOB _staged_avcodec "${VERSUS_FFMPEG_DEST}/bin/avcodec-*.dll")
file(GLOB _staged_avutil "${VERSUS_FFMPEG_DEST}/bin/avutil-*.dll")
list(LENGTH _staged_avcodec _staged_avcodec_count)
list(LENGTH _staged_avutil _staged_avutil_count)
set(_restage FALSE)
if(NOT EXISTS "${VERSUS_FFMPEG_DEST}/bin/ffmpeg.exe" OR _staged_avcodec_count EQUAL 0 OR _staged_avutil_count EQUAL 0)
    set(_restage TRUE)
elseif(NOT "${_staged_stamp}" STREQUAL "${_expected_stamp}")
    set(_restage TRUE)
endif()

if(_restage)
    file(REMOVE_RECURSE "${VERSUS_FFMPEG_DEST}")
    file(COPY "${VERSUS_FFMPEG_SOURCE}/" DESTINATION "${VERSUS_FFMPEG_DEST}")
    if(DEFINED VERSUS_FFMPEG_STAMP)
        file(WRITE "${VERSUS_FFMPEG_STAMP}" "${_expected_stamp}")
    endif()
endif()