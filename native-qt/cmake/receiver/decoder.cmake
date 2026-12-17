# Receiver component: hardware decoder backends (plan Task 6).
#
# MF first (only a D3D11-aware decoder MFT), FFmpeg D3D11VA second, never a CPU decoder. FFmpeg is
# loaded from the staged bundle with LoadLibraryEx + GetProcAddress rather than linked: the bundle
# lives in <bin>/ffmpeg, never on PATH, and an import-library link would make every consumer fail at
# process start when that directory is absent (measured, not assumed — see the Task 4 notes).
#
# The fragment needs FFmpeg's headers at compile time, which the fetch script now stages alongside
# the DLLs.

if(NOT WIN32)
    message(STATUS "Decoder component skipped: Windows only")
    return()
endif()

set(VERSUS_FFMPEG_SDK "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ffmpeg-win64/include"
    CACHE PATH "FFmpeg headers staged by native-qt/tools/fetch-ffmpeg-lgpl.ps1")
if(NOT EXISTS "${VERSUS_FFMPEG_SDK}/libavcodec/avcodec.h")
    message(WARNING
        "FFmpeg headers are missing at ${VERSUS_FFMPEG_SDK}; the decoder component is skipped "
        "until native-qt/tools/fetch-ffmpeg-lgpl.ps1 stages them. This must not break other targets.")
    return()
endif()

foreach(_decoder_source
        src/receiver/mf_decoder.cpp
        src/receiver/ffmpeg_decoder.cpp
        src/receiver/decoder_factory.cpp
        include/versus/receiver/video_decoder.h
        tests/test_decoder_selection.cpp)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${_decoder_source}")
        message(STATUS "Decoder component skipped until ${_decoder_source} exists")
        return()
    endif()
endforeach()

add_library(versus-receiver-decoder STATIC
    src/receiver/mf_decoder.cpp
    src/receiver/ffmpeg_decoder.cpp
    src/receiver/decoder_factory.cpp
    include/versus/receiver/video_decoder.h)

target_include_directories(versus-receiver-decoder PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
# The FFmpeg headers are C; the backend is C++.
target_include_directories(versus-receiver-decoder PRIVATE "${VERSUS_FFMPEG_SDK}")
target_compile_definitions(versus-receiver-decoder PRIVATE
    VERSUS_FFMPEG_SDK_INCLUDE="${VERSUS_FFMPEG_SDK}")
target_link_libraries(versus-receiver-decoder PUBLIC d3d11 dxgi mfplat mfuuid mf)

if(VERSUS_BUILD_TESTS)
    add_executable(test_decoder_selection tests/test_decoder_selection.cpp)
    set_target_properties(test_decoder_selection PROPERTIES AUTOMOC ON)
    target_link_libraries(test_decoder_selection PRIVATE versus-receiver-decoder Qt6::Test)
    add_test(NAME DecoderSelectionTest COMMAND test_decoder_selection)
    versus_set_qt_test_environment(DecoderSelectionTest)
endif()
