# Stage the FFmpeg bundle into the build tree only when it is not already there.
#
# Replacing the directory on every link deletes ffmpeg.exe while tests or fixture
# generation are running it, which fails the unrelated link and leaves stale test
# binaries behind. The runtime bundle is immutable for a given build; refresh it by
# deleting build/bin/ffmpeg or reconfiguring with a new source.
if(NOT DEFINED VERSUS_FFMPEG_SOURCE OR NOT DEFINED VERSUS_FFMPEG_DEST)
    message(FATAL_ERROR "stage-ffmpeg.cmake requires VERSUS_FFMPEG_SOURCE and VERSUS_FFMPEG_DEST")
endif()

if(NOT EXISTS "${VERSUS_FFMPEG_DEST}/bin/ffmpeg.exe")
    file(REMOVE_RECURSE "${VERSUS_FFMPEG_DEST}")
    file(COPY "${VERSUS_FFMPEG_SOURCE}/" DESTINATION "${VERSUS_FFMPEG_DEST}")
endif()
