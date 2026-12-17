cmake_minimum_required(VERSION 3.24)
project(game-capture-native-qt VERSION 0.2.95 LANGUAGES CXX)

# CMake 4 removed compatibility modes older than 3.5. Opus 1.4 still
# declares a 3.1 minimum, so give bundled dependencies the modern floor
# without requiring developers to pass an extra configure flag.
if(CMAKE_VERSION VERSION_GREATER_EQUAL "4.0")
    set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

if(WIN32)
    add_definitions(-DUNICODE -D_UNICODE -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_COROUTINE_ABI=1)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

option(VERSUS_USE_NVENC "Enable NVIDIA NVENC hardware encoding" ON)
option(VERSUS_USE_GRAPHICS_CAPTURE "Enable Windows Graphics Capture API (requires WinRT)" ON)
option(VERSUS_USE_SPOUT "Enable Spout2 source support on Windows" ON)

find_package(Threads REQUIRED)
find_package(Qt6 REQUIRED COMPONENTS Widgets Network)

include(FetchContent)

FetchContent_Declare(
    mbedtls
    GIT_REPOSITORY https://github.com/Mbed-TLS/mbedtls.git
    GIT_TAG v3.6.7
)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
set(CMAKE_POSITION_INDEPENDENT_CODE ON CACHE BOOL "" FORCE)
add_compile_definitions(MBEDTLS_SSL_DTLS_SRTP)
FetchContent_MakeAvailable(mbedtls)

set(MbedTLS_INCLUDE_DIR "${mbedtls_SOURCE_DIR}/include" CACHE PATH "" FORCE)
set(MbedTLS_LIBRARY mbedtls CACHE STRING "" FORCE)
set(MbedX509_LIBRARY mbedx509 CACHE STRING "" FORCE)
set(MbedCrypto_LIBRARY mbedcrypto CACHE STRING "" FORCE)
set(MBEDTLS_INCLUDE_DIRS "${mbedtls_SOURCE_DIR}/include" CACHE PATH "" FORCE)
set(MBEDTLS_LIBRARIES mbedtls mbedx509 mbedcrypto CACHE STRING "" FORCE)
set(MbedTLS_FOUND TRUE CACHE BOOL "" FORCE)
set(MBEDTLS_FOUND TRUE CACHE BOOL "" FORCE)
if(NOT TARGET MbedTLS::mbedtls)
    add_library(MbedTLS::mbedtls ALIAS mbedtls)
endif()
if(NOT TARGET MbedTLS::mbedx509)
    add_library(MbedTLS::mbedx509 ALIAS mbedx509)
endif()
if(NOT TARGET MbedTLS::mbedcrypto)
    add_library(MbedTLS::mbedcrypto ALIAS mbedcrypto)
endif()

FetchContent_Declare(
    libdatachannel
    GIT_REPOSITORY https://github.com/paullouisageneau/libdatachannel.git
    # v0.24.3 plus the upstream Mbed TLS fragmented-ClientHello datagram-length fix.
    GIT_TAG 8a495c3523c4ecd52cd4ae4796ab9718b83bb0cb
)
set(NO_MEDIA OFF CACHE BOOL "" FORCE)
set(USE_MBEDTLS ON CACHE BOOL "" FORCE)
set(NO_WEBSOCKET OFF CACHE BOOL "" FORCE)
set(PREFER_SYSTEM_LIB OFF CACHE BOOL "" FORCE)
set(USE_SYSTEM_SRTP OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_INSTALL OFF CACHE BOOL "" FORCE)
set(LIBSRTP_INSTALL_CMAKE OFF CACHE BOOL "" FORCE)
set(CMAKE_SKIP_INSTALL_RULES ON CACHE BOOL "" FORCE)
set(NO_EXAMPLES ON CACHE BOOL "" FORCE)
set(NO_TESTS ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(libdatachannel)
include(cmake/patch-libjuice.cmake)
game_capture_patch_libjuice("${libdatachannel_SOURCE_DIR}")
include(cmake/patch-relay-policy.cmake)
game_capture_patch_relay_policy("${libdatachannel_SOURCE_DIR}")
# A resolved local candidate with port 0 made every answer m-line `m=<media> 0`, i.e. rejected.
include(cmake/patch-datachannel-answer-port.cmake)
game_capture_patch_datachannel_answer_port("${libdatachannel_SOURCE_DIR}")
# The connection held its emplaced tracks only weakly and addTrack returns a facade, so the entry
# expired and every locally added track's answer section was marked removed (also port 0).
include(cmake/patch-datachannel-track-holder.cmake)
game_capture_patch_datachannel_track_holder("${libdatachannel_SOURCE_DIR}")

# Exclude shared library target from default build
if(TARGET datachannel)
    set_target_properties(datachannel PROPERTIES EXCLUDE_FROM_ALL TRUE)
endif()

# Fix mbedtls library search path for datachannel-static
if(TARGET datachannel-static)
    target_link_directories(datachannel-static PUBLIC ${CMAKE_BINARY_DIR}/lib)
endif()
if(TARGET juice-static)
    target_link_directories(juice-static PUBLIC ${CMAKE_BINARY_DIR}/lib)
endif()

FetchContent_Declare(
    spdlog
    GIT_REPOSITORY https://github.com/gabime/spdlog.git
    GIT_TAG v1.13.0
)
FetchContent_MakeAvailable(spdlog)

# spdlog opens a sink by spdlog::filename_t. Our log paths are UTF-8 std::string (the wide
# environment read produces them), and a narrow open converts through the ANSI codepage, so a profile
# folder outside it loses its log. Define wide filenames for every consumer at the one place the
# dependency is available, instead of repeating the definition on each target.
if(WIN32)
    # spdlog::spdlog is an ALIAS and cannot carry a definition, so the real target gets it PUBLIC:
    # spdlog's own objects and every consumer then agree on filename_t, and nothing has to repeat it.
    if(TARGET spdlog)
        target_compile_definitions(spdlog PUBLIC SPDLOG_WCHAR_FILENAMES)
    endif()
endif()

FetchContent_Declare(
    cxxopts
    GIT_REPOSITORY https://github.com/jarro2783/cxxopts.git
    GIT_TAG v3.1.1
)
FetchContent_MakeAvailable(cxxopts)

FetchContent_Declare(
    opus
    GIT_REPOSITORY https://github.com/xiph/opus.git
    GIT_TAG v1.4
)
set(OPUS_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_TESTING OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(opus)

if(WIN32 AND VERSUS_USE_SPOUT)
    set(SPOUT_BUILD_LIBRARY ON CACHE BOOL "" FORCE)
    set(SPOUT_BUILD_SPOUTDX ON CACHE BOOL "" FORCE)
    set(SPOUT_BUILD_CMT OFF CACHE BOOL "" FORCE)
    set(SPOUT_NO_GLOBAL_WARNING ON CACHE BOOL "" FORCE)
    set(SKIP_INSTALL_ALL ON CACHE BOOL "" FORCE)
    FetchContent_Declare(
        spout2
        GIT_REPOSITORY https://github.com/leadedge/Spout2.git
        GIT_TAG 2.007.017
    )
    FetchContent_MakeAvailable(spout2)
    if(MSVC)
        foreach(SPOUT_TARGET Spout_static SpoutLibrary_static Spout SpoutLibrary
                SpoutDX_static SpoutDX SpoutDX9_static SpoutDX9)
            if(TARGET ${SPOUT_TARGET})
                target_compile_options(${SPOUT_TARGET} PRIVATE /UWIN32_LEAN_AND_MEAN)
            endif()
        endforeach()
    endif()
    if(TARGET Spout)
        set_target_properties(Spout PROPERTIES EXCLUDE_FROM_ALL TRUE)
    endif()
    if(TARGET SpoutLibrary)
        set_target_properties(SpoutLibrary PROPERTIES EXCLUDE_FROM_ALL TRUE)
    endif()
    # SpoutDX9 is unused and its object paths exceed the MSVC path limit in this
    # worktree; keep it out of the default build.
    foreach(SPOUT_DX9_TARGET SpoutDX9 SpoutDX9_static)
        if(TARGET ${SPOUT_DX9_TARGET})
            set_target_properties(${SPOUT_DX9_TARGET} PROPERTIES EXCLUDE_FROM_ALL TRUE)
        endif()
    endforeach()
endif()

set(VERSUS_SOURCES
    src/main.cpp
    src/app/alpha_frame_pairer.cpp
    src/app/peer_operation_executor.cpp
    src/app/versus_app.cpp
    src/app/dual_stream_policy.cpp
    src/control/local_control_server.cpp
    src/diagnostics/crash_reporter.cpp
    src/diagnostics/codec_probe.cpp
    src/sender/sender_worker.cpp
    src/sender/sender_supervisor.cpp
    src/ui/main_window.cpp
    src/ui/send_tab.cpp
    src/ui/update_checker.cpp
    src/ui/window_list_widget.cpp
    src/ui/stats_panel.cpp
    src/ui/preset_store.cpp
    src/ui/collapsible_section.cpp
    src/ui/share_link.cpp
    src/signaling/vdo_signaling.cpp
    src/webrtc/webrtc_client.cpp
    src/output/output_config.cpp
    src/output/output_session.cpp
    src/webrtc/ice_config.cpp
    src/webrtc/send_pacer.cpp
    src/video/camera_capture.cpp
    src/video/spout_capture.cpp
    src/video/window_capture.cpp
    src/video/encoder_selection.cpp
    src/video/video_encoder.cpp
    src/video/gpu_alpha_packer.cpp
    src/audio/audio_format_converter.cpp
    src/audio/opus_encoder.cpp
    src/audio/window_audio_capture_core.cpp
)

set(VERSUS_HEADERS
    include/versus/app/alpha_frame_pairer.h
    include/versus/app/peer_operation_executor.h
    include/versus/app/keyframe_request_policy.h
    include/versus/app/versus_app.h
    include/versus/app/dual_stream_policy.h
    include/versus/control/local_control_server.h
    include/versus/diagnostics/crash_reporter.h
    include/versus/ui/main_window.h
    include/versus/ui/send_tab.h
    include/versus/ui/source_enumerator.h
    include/versus/sender/sender_worker.h
    include/versus/sender/sender_supervisor.h
    include/versus/diagnostics/codec_probe.h
    include/versus/ui/update_checker.h
    include/versus/ui/window_list_widget.h
    include/versus/ui/stats_panel.h
    include/versus/ui/preset_store.h
    include/versus/ui/collapsible_section.h
    include/versus/ui/share_link.h
    include/versus/signaling/vdo_signaling.h
    include/versus/webrtc/webrtc_client.h
    include/versus/output/output_session.h
    include/versus/webrtc/ice_config.h
    include/versus/webrtc/round_trip_time_policy.h
    include/versus/webrtc/pacing_policy.h
    include/versus/webrtc/send_pacer.h
    include/versus/video/aspect_fit.h
    include/versus/video/camera_capture.h
    include/versus/video/spout_capture.h
    include/versus/video/window_capture.h
    include/versus/video/encoder_selection.h
    include/versus/video/video_encoder.h
    include/versus/video/pipeline_diag.h
    include/versus/video/gpu_alpha_packer.h
    include/versus/audio/audio_format_converter.h
    include/versus/audio/opus_encoder.h
    include/versus/audio/window_audio_capture_core.h
)

# Qt resource files
qt6_add_resources(VERSUS_RESOURCES resources/resources.qrc)

# Windows resource file for application icon
if(WIN32)
    set(APP_ICON_RC ${CMAKE_CURRENT_SOURCE_DIR}/resources/app.rc)
endif()

add_executable(game-capture WIN32 ${VERSUS_SOURCES} ${VERSUS_HEADERS} ${VERSUS_RESOURCES} ${APP_ICON_RC}
    # The support bundle is Qt; the app compiles its own sources rather than linking versus-lib,
    # so it needs this file directly.
    src/diagnostics/support_bundle.cpp)

set_target_properties(game-capture PROPERTIES AUTOMOC ON OUTPUT_NAME "spout-put")

target_compile_definitions(game-capture PRIVATE
    APP_VERSION="${PROJECT_VERSION}"
)

target_include_directories(game-capture PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(game-capture PRIVATE
    Threads::Threads
    Qt6::Widgets
    Qt6::Network
    spdlog::spdlog
    cxxopts::cxxopts
    datachannel-static
    mbedtls
    mbedx509
    mbedcrypto
    opus
    # The publisher announces packed-sbs-v1 from versus_app.cpp, so the application target needs
    # the same Qt-free token codec the tests link.
    versus-receiver-protocol
)

target_include_directories(game-capture PRIVATE
    ${opus_SOURCE_DIR}/include
    ${libdatachannel_SOURCE_DIR}/deps/json/include
)

if(WIN32 AND VERSUS_USE_SPOUT AND TARGET SpoutLibrary_static)
    target_link_libraries(game-capture PRIVATE SpoutLibrary_static)
    target_include_directories(game-capture PRIVATE ${spout2_SOURCE_DIR}/SPOUTSDK/SpoutLibrary)
    target_compile_definitions(game-capture PRIVATE VERSUS_USE_SPOUT)
endif()

if(WIN32)
    target_link_libraries(game-capture PRIVATE
        ole32
        crypt32
        oleaut32
        uuid
        user32
        gdi32
        shlwapi
        winmm
        dwmapi
        d3d11
        dxgi
        d3dcompiler
        dbghelp
        winhttp
        runtimeobject
        mf
        mfplat
        mfreadwrite
        mfuuid
    )

    set(VERSUS_FFMPEG_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ffmpeg-win64" CACHE PATH "Optional staged FFmpeg bundle root; expected to contain bin/ffmpeg.exe")
    set(VERSUS_BUNDLE_FFMPEG "" CACHE FILEPATH "Legacy optional ffmpeg.exe override copied to ffmpeg/bin/ffmpeg.exe")
    # Staging is its own target, not a POST_BUILD step on game-capture: every target that loads the
    # DLLs from <bin>/ffmpeg/bin (the receiver worker, the decoder/worker/CLI/diagnostics tests)
    # must stage them too, and a POST_BUILD on the app runs only when somebody builds the app.
    # Dependencies on this target are added after the fragments below define those targets.
    if(EXISTS "${VERSUS_FFMPEG_ROOT}/bin/ffmpeg.exe")
        message(STATUS "Staging FFmpeg bundle from ${VERSUS_FFMPEG_ROOT}")
        set(_versus_ffmpeg_stage_source "${VERSUS_FFMPEG_ROOT}")
        set(_versus_ffmpeg_stage_legacy FALSE)
    elseif(VERSUS_BUNDLE_FFMPEG AND EXISTS "${VERSUS_BUNDLE_FFMPEG}")
        message(STATUS "Staging legacy ffmpeg.exe from ${VERSUS_BUNDLE_FFMPEG}")
        set(_versus_ffmpeg_stage_source "${VERSUS_BUNDLE_FFMPEG}")
        set(_versus_ffmpeg_stage_legacy TRUE)
    else()
        set(_versus_ffmpeg_stage_source "")
    endif()

    if(_versus_ffmpeg_stage_source)
        if(CMAKE_CONFIGURATION_TYPES)
            set(_versus_ffmpeg_stage_dest "${CMAKE_CURRENT_BINARY_DIR}/bin/$<CONFIG>/ffmpeg")
        else()
            set(_versus_ffmpeg_stage_dest "${CMAKE_CURRENT_BINARY_DIR}/bin/ffmpeg")
        endif()
        if(_versus_ffmpeg_stage_legacy)
            add_custom_target(stage-ffmpeg
                COMMAND ${CMAKE_COMMAND} -E make_directory "${_versus_ffmpeg_stage_dest}/bin"
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${_versus_ffmpeg_stage_source}"
                    "${_versus_ffmpeg_stage_dest}/bin/ffmpeg.exe"
                COMMENT "Staging legacy ffmpeg.exe")
        else()
            add_custom_target(stage-ffmpeg
                COMMAND ${CMAKE_COMMAND}
                    -DVERSUS_FFMPEG_SOURCE="${_versus_ffmpeg_stage_source}"
                    -DVERSUS_FFMPEG_DEST="${_versus_ffmpeg_stage_dest}"
                    -DVERSUS_FFMPEG_STAMP="${_versus_ffmpeg_stage_dest}/.staged-source"
                    -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/stage-ffmpeg.cmake"
                COMMENT "Staging the FFmpeg bundle")
        endif()
    else()
        message(STATUS "FFmpeg bundle not staged; release packaging will fail unless native-qt/tools/fetch-ffmpeg-lgpl.ps1 is run or missing FFmpeg is explicitly allowed")
    endif()
endif()

if(VERSUS_USE_NVENC)
    target_compile_definitions(game-capture PRIVATE VERSUS_USE_NVENC)
endif()

if(VERSUS_USE_GRAPHICS_CAPTURE)
    target_compile_definitions(game-capture PRIVATE VERSUS_USE_GRAPHICS_CAPTURE)
endif()

# WebSocket test executable
add_executable(test-websocket src/test_websocket.cpp)
target_link_libraries(test-websocket PRIVATE
    Threads::Threads
    datachannel-static
    mbedtls
    mbedx509
    mbedcrypto
)
if(WIN32)
    target_link_libraries(test-websocket PRIVATE ws2_32 bcrypt)
endif()

# Stream test executable (minimal WebRTC signaling test)
add_executable(test-stream src/test_stream.cpp)
target_link_libraries(test-stream PRIVATE
    Threads::Threads
    datachannel-static
    mbedtls
    mbedx509
    mbedcrypto
)
target_include_directories(test-stream PRIVATE
    ${libdatachannel_SOURCE_DIR}/deps/json/include
)
if(WIN32)
    target_link_libraries(test-stream PRIVATE ws2_32 bcrypt)
endif()

# Receiver worker protocol and supervisor.
#
# versus-receiver-protocol is Qt-free on purpose: spout-put-receiver.exe is a Qt-free process, so
# the codec compiles into both the parent and the child and neither can drift from the other.
add_library(versus-receiver-protocol STATIC
    src/receiver/worker_protocol.cpp
    src/receiver/receive_url.cpp
    src/receiver/packed_alpha_protocol.cpp
    src/receiver/rtp_reorder.cpp
    src/receiver/receive_media_pipeline.cpp
    src/receiver/receiver_log.cpp
    src/receiver/receiver_diagnostics.cpp
    src/receiver/congestion_monitor.cpp
    include/versus/receiver/worker_protocol.h
    include/versus/receiver/receive_url.h
    include/versus/receiver/receiver_log.h
    include/versus/receiver/receiver_diagnostics.h
    include/versus/receiver/congestion_monitor.h
    include/versus/receiver/packed_alpha_protocol.h
    include/versus/receiver/rtp_reorder.h
    include/versus/receiver/receive_media_pipeline.h)
target_include_directories(versus-receiver-protocol PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${libdatachannel_SOURCE_DIR}/deps/json/include)
# receive_url derives the six-hex salt suffix (sha256), so the Qt-free codec and URL module need
# the same mbedtls the parent already links. The media pipeline additionally drives libdatachannel's
# own RTP depacketizers, which exist because datachannel-static publishes RTC_ENABLE_MEDIA=1 as its
# own PUBLIC definition; this target does not set that macro itself, it only links the target that
# does.
target_link_libraries(versus-receiver-protocol PUBLIC mbedtls mbedx509 mbedcrypto datachannel-static spdlog::spdlog)
# The hardware report asks DXGI for the adapter and Media Foundation for its decoder MFTs; both are
# Windows system libraries, so every consumer gets them from here.
if(WIN32)
    target_link_libraries(versus-receiver-protocol PUBLIC dxgi mfplat mfuuid ole32)
endif()

add_library(versus-receiver STATIC
    src/receiver/receiver_supervisor.cpp
    include/versus/receiver/receiver_supervisor.h)
set_target_properties(versus-receiver PROPERTIES AUTOMOC ON)
target_link_libraries(versus-receiver PUBLIC versus-receiver-protocol Qt6::Core)

add_library(versus-sender-protocol STATIC
    src/sender/sender_worker_protocol.cpp
    include/versus/sender/sender_worker_protocol.h)
target_include_directories(versus-sender-protocol PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${libdatachannel_SOURCE_DIR}/deps/json/include)
target_link_libraries(versus-sender-protocol PUBLIC datachannel-static spdlog::spdlog Qt6::Gui)

# The headless --receive path in main.cpp drives ReceiverSupervisor, so the app links the
# receiver library instead of owning a second process manager.
if(TARGET game-capture)
    target_link_libraries(game-capture PRIVATE versus-receiver versus-sender-protocol)
endif()

# Testing
option(VERSUS_BUILD_TESTS "Build tests" OFF)

if(VERSUS_BUILD_TESTS)
    enable_testing()
    find_package(Qt6 REQUIRED COMPONENTS Test Network)

    # Ensure Qt runtime DLLs and platform plugins are found when running tests via ctest.
    set(QT_PLUGIN_PATH_FOR_TESTS "")
    set(QT_RUNTIME_PATH_FOR_TESTS "")
    foreach(QT6_ROOT_CANDIDATE "${Qt6_DIR}/../.." "${Qt6_DIR}/../../..")
        get_filename_component(QT6_PACKAGE_ROOT "${QT6_ROOT_CANDIDATE}" ABSOLUTE)
        if(EXISTS "${QT6_PACKAGE_ROOT}/Qt6/plugins")
            set(QT_PLUGIN_PATH_FOR_TESTS "${QT6_PACKAGE_ROOT}/Qt6/plugins")
            if(EXISTS "${QT6_PACKAGE_ROOT}/bin")
                set(QT_RUNTIME_PATH_FOR_TESTS "${QT6_PACKAGE_ROOT}/bin")
            endif()
            break()
        endif()
        if(EXISTS "${QT6_PACKAGE_ROOT}/plugins")
            set(QT_PLUGIN_PATH_FOR_TESTS "${QT6_PACKAGE_ROOT}/plugins")
            if(EXISTS "${QT6_PACKAGE_ROOT}/bin")
                set(QT_RUNTIME_PATH_FOR_TESTS "${QT6_PACKAGE_ROOT}/bin")
            endif()
            break()
        endif()
    endforeach()
    if(QT_PLUGIN_PATH_FOR_TESTS STREQUAL "")
        set(QT_PLUGIN_PATH_FOR_TESTS "${Qt6_DIR}")
    endif()
    set(VERSUS_QT_TEST_ENVIRONMENT
        "QT_PLUGIN_PATH=${QT_PLUGIN_PATH_FOR_TESTS}"
        "QT_QPA_PLATFORM=offscreen")
    function(versus_set_qt_test_environment TEST_NAME)
        set_tests_properties(${TEST_NAME} PROPERTIES
            ENVIRONMENT "${VERSUS_QT_TEST_ENVIRONMENT}")
        if(NOT QT_RUNTIME_PATH_FOR_TESTS STREQUAL "")
            set_tests_properties(${TEST_NAME} PROPERTIES
                ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${QT_RUNTIME_PATH_FOR_TESTS}")
        endif()
    endfunction()

    # Library target for testable code (without main.cpp)
    set(VERSUS_LIB_SOURCES
        src/app/alpha_frame_pairer.cpp
        src/app/peer_operation_executor.cpp
        src/app/versus_app.cpp
        src/app/dual_stream_policy.cpp
        src/control/local_control_server.cpp
        src/diagnostics/crash_reporter.cpp
        src/diagnostics/support_bundle.cpp
        src/diagnostics/codec_probe.cpp
        src/ui/main_window.cpp
        src/ui/send_tab.cpp
        src/sender/sender_worker.cpp
        src/sender/sender_supervisor.cpp
        src/ui/update_checker.cpp
        src/ui/window_list_widget.cpp
        src/ui/stats_panel.cpp
        src/ui/preset_store.cpp
        src/ui/collapsible_section.cpp
        src/ui/share_link.cpp
        src/signaling/vdo_signaling.cpp
        src/webrtc/webrtc_client.cpp
        src/output/output_config.cpp
        src/output/output_session.cpp
        src/webrtc/ice_config.cpp
    src/webrtc/send_pacer.cpp
        src/video/camera_capture.cpp
        src/video/spout_capture.cpp
        src/video/window_capture.cpp
        src/video/encoder_selection.cpp
        src/video/video_encoder.cpp
        src/video/gpu_alpha_packer.cpp
        src/audio/audio_format_converter.cpp
        src/audio/opus_encoder.cpp
        src/audio/window_audio_capture_core.cpp
    )

    add_library(versus-lib STATIC ${VERSUS_LIB_SOURCES} ${VERSUS_HEADERS} ${VERSUS_RESOURCES})
    set_target_properties(versus-lib PROPERTIES AUTOMOC ON)
    target_compile_definitions(versus-lib PUBLIC
        APP_VERSION="${PROJECT_VERSION}"
    )
    target_include_directories(versus-lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
    # The receive UI owns a ReceiverSupervisor (ReceiveTab), so the UI library links the same runtime
    # the app links: one supervisor implementation, no second process manager.
    if(TARGET versus-receiver)
        target_link_libraries(versus-lib PUBLIC versus-receiver versus-sender-protocol)
    endif()
    target_link_libraries(versus-lib PUBLIC
        Threads::Threads
        Qt6::Widgets
        Qt6::Network
        spdlog::spdlog
        datachannel-static
        mbedtls
        mbedx509
        mbedcrypto
        opus
        # packed-sbs-v1 handshake tokens: the publisher announces through this codec, so the parent
        # and the Qt-free worker encode the same bytes.
        versus-receiver-protocol
    )
    target_include_directories(versus-lib PUBLIC
        ${opus_SOURCE_DIR}/include
        ${libdatachannel_SOURCE_DIR}/deps/json/include
    )
    if(WIN32 AND VERSUS_USE_SPOUT AND TARGET SpoutLibrary_static)
        target_link_libraries(versus-lib PUBLIC SpoutLibrary_static)
        target_include_directories(versus-lib PUBLIC ${spout2_SOURCE_DIR}/SPOUTSDK/SpoutLibrary)
        target_compile_definitions(versus-lib PUBLIC VERSUS_USE_SPOUT)
    endif()
    if(WIN32)
        target_link_libraries(versus-lib PUBLIC
            ole32 crypt32 oleaut32 uuid user32 gdi32 shlwapi winmm dwmapi d3d11 dxgi d3dcompiler winhttp
            dbghelp runtimeobject mf mfplat mfreadwrite mfuuid
        )
    endif()
    if(VERSUS_USE_NVENC)
        target_compile_definitions(versus-lib PUBLIC VERSUS_USE_NVENC)
    endif()
    if(VERSUS_USE_GRAPHICS_CAPTURE)
        target_compile_definitions(versus-lib PUBLIC VERSUS_USE_GRAPHICS_CAPTURE)
    endif()

    add_executable(test_video_control_snapshot
        tests/test_video_control_snapshot.cpp src/app/peer_operation_executor.cpp)
    target_include_directories(test_video_control_snapshot PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include ${libdatachannel_SOURCE_DIR}/deps/json/include)
    target_link_libraries(test_video_control_snapshot PRIVATE spdlog::spdlog Threads::Threads)
    add_test(NAME VideoControlSnapshotTest COMMAND test_video_control_snapshot)

    add_executable(test_update_checker tests/test_update_checker.cpp
        src/ui/update_checker.cpp include/versus/ui/update_checker.h)
    set_target_properties(test_update_checker PROPERTIES AUTOMOC ON)
    target_include_directories(test_update_checker PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(test_update_checker PRIVATE Qt6::Test Qt6::Network)
    add_test(NAME UpdateCheckerTest COMMAND test_update_checker)
    versus_set_qt_test_environment(UpdateCheckerTest)

    # Test: WindowListWidget
    add_executable(test_window_list_widget tests/test_window_list_widget.cpp)
    set_target_properties(test_window_list_widget PROPERTIES AUTOMOC ON)
    target_link_libraries(test_window_list_widget PRIVATE versus-lib Qt6::Test)
    add_test(NAME WindowListWidgetTest COMMAND test_window_list_widget)
    versus_set_qt_test_environment(WindowListWidgetTest)

    # Test: WindowCapture
    add_executable(test_window_capture tests/test_window_capture.cpp)
    set_target_properties(test_window_capture PROPERTIES AUTOMOC ON)
    target_link_libraries(test_window_capture PRIVATE versus-lib Qt6::Test)
    add_test(NAME WindowCaptureTest COMMAND test_window_capture)
    versus_set_qt_test_environment(WindowCaptureTest)

    add_executable(test_camera_capture tests/test_camera_capture.cpp)
    set_target_properties(test_camera_capture PROPERTIES AUTOMOC ON)
    target_link_libraries(test_camera_capture PRIVATE versus-lib Qt6::Test)
    add_test(NAME CameraCaptureTest COMMAND test_camera_capture)
    versus_set_qt_test_environment(CameraCaptureTest)

    # Gate: per-thread COM apartments. A revert to a process-static CoInitializeEx leaves the
    # second worker thread without an apartment, so this test fails instead of silently passing.
    if(WIN32)
        add_executable(test_com_apartment tests/test_com_apartment.cpp)
        set_target_properties(test_com_apartment PROPERTIES AUTOMOC ON)
        target_include_directories(test_com_apartment PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
        target_link_libraries(test_com_apartment PRIVATE Qt6::Test ole32)
        add_test(NAME ComApartmentTest COMMAND test_com_apartment)
        versus_set_qt_test_environment(ComApartmentTest)
    endif()

    add_executable(test_audio_format_converter tests/test_audio_format_converter.cpp)
    set_target_properties(test_audio_format_converter PROPERTIES AUTOMOC ON)
    target_link_libraries(test_audio_format_converter PRIVATE versus-lib Qt6::Test)
    add_test(NAME AudioFormatConverterTest COMMAND test_audio_format_converter)
    versus_set_qt_test_environment(AudioFormatConverterTest)

    # Test: OpusEncoder
    add_executable(test_opus_encoder tests/test_opus_encoder.cpp)
    set_target_properties(test_opus_encoder PROPERTIES AUTOMOC ON)
    target_link_libraries(test_opus_encoder PRIVATE versus-lib Qt6::Test)
    add_test(NAME OpusEncoderTest COMMAND test_opus_encoder)
    versus_set_qt_test_environment(OpusEncoderTest)

    # Test: Dual-stream policy
    add_executable(test_dual_stream_policy tests/test_dual_stream_policy.cpp)
    set_target_properties(test_dual_stream_policy PROPERTIES AUTOMOC ON)
    target_link_libraries(test_dual_stream_policy PRIVATE versus-lib Qt6::Test)
    add_test(NAME DualStreamPolicyTest COMMAND test_dual_stream_policy)
    versus_set_qt_test_environment(DualStreamPolicyTest)

    # Gate: external-encoder keyframe dispatch and pending-request policy
    add_executable(test_keyframe_request_policy tests/test_keyframe_request_policy.cpp)
    set_target_properties(test_keyframe_request_policy PROPERTIES AUTOMOC ON)
    target_link_libraries(test_keyframe_request_policy PRIVATE versus-lib Qt6::Test)
    add_test(NAME KeyframeRequestPolicyTest COMMAND test_keyframe_request_policy)
    versus_set_qt_test_environment(KeyframeRequestPolicyTest)

    # Gate: software encoder recovery and anonymous-viewer control policy
    add_executable(test_runtime_recovery_policy tests/test_runtime_recovery_policy.cpp)
    set_target_properties(test_runtime_recovery_policy PROPERTIES AUTOMOC ON)
    target_link_libraries(test_runtime_recovery_policy PRIVATE versus-lib Qt6::Test)
    add_test(NAME RuntimeRecoveryPolicyTest COMMAND test_runtime_recovery_policy)
    versus_set_qt_test_environment(RuntimeRecoveryPolicyTest)

    # Gate: remote-control token authorization (director flag must not authorize)
    add_executable(test_remote_control_policy tests/test_remote_control_policy.cpp)
    set_target_properties(test_remote_control_policy PROPERTIES AUTOMOC ON)
    target_link_libraries(test_remote_control_policy PRIVATE versus-lib Qt6::Test)
    add_test(NAME RemoteControlPolicyTest COMMAND test_remote_control_policy)
    versus_set_qt_test_environment(RemoteControlPolicyTest)

    # Gate: pure send-pacing budget arithmetic (credit accrual, cap, queue bound)
    add_executable(test_pacing_policy tests/test_pacing_policy.cpp)
    set_target_properties(test_pacing_policy PROPERTIES AUTOMOC ON)
    target_link_libraries(test_pacing_policy PRIVATE versus-lib Qt6::Test)
    add_test(NAME PacingPolicyTest COMMAND test_pacing_policy)
    versus_set_qt_test_environment(PacingPolicyTest)

    # Gate: send-pacer queue, budget, overflow and failure accounting (no thread)
    add_executable(test_send_pacer tests/test_send_pacer.cpp)
    set_target_properties(test_send_pacer PROPERTIES AUTOMOC ON)
    target_link_libraries(test_send_pacer PRIVATE versus-lib Qt6::Test)
    add_test(NAME SendPacerTest COMMAND test_send_pacer)
    versus_set_qt_test_environment(SendPacerTest)
    # A scheduler that deadlocks blocks a join, and the test's own QElapsedTimer guards
    # cannot fire while that join is blocked, so only ctest can end the run.
    set_tests_properties(SendPacerTest PROPERTIES TIMEOUT 30)

    # Gate: Round-trip latency sampling and worst-viewer aggregation
    add_executable(test_round_trip_time_policy tests/test_round_trip_time_policy.cpp)
    set_target_properties(test_round_trip_time_policy PROPERTIES AUTOMOC ON)
    target_link_libraries(test_round_trip_time_policy PRIVATE versus-lib Qt6::Test)
    add_test(NAME RoundTripTimePolicyTest COMMAND test_round_trip_time_policy)
    versus_set_qt_test_environment(RoundTripTimePolicyTest)

    # Gate: Room Quality request/effect policy and runtime state integrity
    add_executable(test_room_quality_runtime tests/test_room_quality_runtime.cpp)
    set_target_properties(test_room_quality_runtime PROPERTIES AUTOMOC ON)
    target_link_libraries(test_room_quality_runtime PRIVATE versus-lib Qt6::Test)
    add_test(NAME RoomQualityRuntimeTest COMMAND test_room_quality_runtime)
    versus_set_qt_test_environment(RoomQualityRuntimeTest)
    # 15s was under-provisioned on this machine: the suite takes ~20.5s and timed
    # out at 15.05s on the pristine pre-merge tree too, so this is the budget, not
    # a regression. 60s leaves headroom without hiding a hang.
    set_tests_properties(RoomQualityRuntimeTest PROPERTIES TIMEOUT 60)

    # Gate: exact temporal pairing for independently encoded primary/alpha media
    add_executable(test_alpha_frame_pairer tests/test_alpha_frame_pairer.cpp)
    set_target_properties(test_alpha_frame_pairer PROPERTIES AUTOMOC ON)
    target_link_libraries(test_alpha_frame_pairer PRIVATE versus-lib Qt6::Test)
    add_test(NAME AlphaFramePairerTest COMMAND test_alpha_frame_pairer)
    versus_set_qt_test_environment(AlphaFramePairerTest)
    set_tests_properties(AlphaFramePairerTest PROPERTIES TIMEOUT 15)

    # Gate: side-by-side alpha packing layout for the packed output mode
    add_executable(test_sbs_alpha_pack tests/test_sbs_alpha_pack.cpp)
    set_target_properties(test_sbs_alpha_pack PROPERTIES AUTOMOC ON)
    target_link_libraries(test_sbs_alpha_pack PRIVATE versus-lib Qt6::Test)
    add_test(NAME SbsAlphaPackTest COMMAND test_sbs_alpha_pack)
    versus_set_qt_test_environment(SbsAlphaPackTest)

    # Gate: fused pack-and-convert arithmetic, compared byte for byte against
    # the shipped two-pass path (packStraightAlphaSideBySideBgra plus the
    # encoder's own convertBGRAtoNV12, reached through the test-only oracle
    # hook in video_encoder.cpp)
    add_executable(test_nv12_kernel tests/test_nv12_kernel.cpp)
    set_target_properties(test_nv12_kernel PROPERTIES AUTOMOC ON)
    target_link_libraries(test_nv12_kernel PRIVATE versus-lib Qt6::Test)
    add_test(NAME Nv12KernelTest COMMAND test_nv12_kernel)
    versus_set_qt_test_environment(Nv12KernelTest)

    # Gate: the D3D11 compute packer, held byte for byte to Nv12Kernel.
    # QSKIPs rather than claims a pass where no D3D11 device exists, so a
    # skip here is unverified shader output, not a green run.
    add_executable(test_gpu_alpha_packer tests/test_gpu_alpha_packer.cpp)
    set_target_properties(test_gpu_alpha_packer PROPERTIES AUTOMOC ON)
    target_link_libraries(test_gpu_alpha_packer PRIVATE versus-lib Qt6::Test)
    add_test(NAME GpuAlphaPackerTest COMMAND test_gpu_alpha_packer)
    versus_set_qt_test_environment(GpuAlphaPackerTest)

    # Gate: per-phase pipeline counters (pack vs convert split, size invariant,
    # and the residual rule that separates an idle slot from an untimed gap)
    add_executable(test_pipeline_diag tests/test_pipeline_diag.cpp)
    set_target_properties(test_pipeline_diag PROPERTIES AUTOMOC ON)
    target_link_libraries(test_pipeline_diag PRIVATE versus-lib Qt6::Test)
    add_test(NAME PipelineDiagTest COMMAND test_pipeline_diag)
    versus_set_qt_test_environment(PipelineDiagTest)

    # Gate: the encoder ingest decision for a fused picked NV12 frame - the
    # passthrough predicate and the geometry invariant the fused kernel
    # cannot resample across. A green run here proves the DECISION only:
    # whether a real frame takes it is measured live as ingestFrames=.
    add_executable(test_nv12_passthrough tests/test_nv12_passthrough.cpp)
    set_target_properties(test_nv12_passthrough PROPERTIES AUTOMOC ON)
    target_link_libraries(test_nv12_passthrough PRIVATE versus-lib Qt6::Test)
    add_test(NAME Nv12PassthroughTest COMMAND test_nv12_passthrough)
    versus_set_qt_test_environment(Nv12PassthroughTest)

    # Gate: encoder-config derivation, and packing applied exactly once
    add_executable(test_encoder_output_config tests/test_encoder_output_config.cpp)
    set_target_properties(test_encoder_output_config PROPERTIES AUTOMOC ON)
    target_link_libraries(test_encoder_output_config PRIVATE versus-lib Qt6::Test)
    add_test(NAME EncoderOutputConfigTest COMMAND test_encoder_output_config)
    versus_set_qt_test_environment(EncoderOutputConfigTest)

    # Gate: external-FFmpeg argument vector (latency flags, spatial AQ, pixel
    # format, and the rate-control buffer depth at both ends of its range)
    add_executable(test_external_ffmpeg_args tests/test_external_ffmpeg_args.cpp)
    set_target_properties(test_external_ffmpeg_args PROPERTIES AUTOMOC ON)
    target_link_libraries(test_external_ffmpeg_args PRIVATE versus-lib Qt6::Test)
    add_test(NAME ExternalFfmpegArgsTest COMMAND test_external_ffmpeg_args)
    versus_set_qt_test_environment(ExternalFfmpegArgsTest)

    # Gate: AMD/multi-vendor encoder selection policy and AMF FFmpeg arguments
    add_executable(test_encoder_selection tests/test_encoder_selection.cpp)
    set_target_properties(test_encoder_selection PROPERTIES AUTOMOC ON)
    target_link_libraries(test_encoder_selection PRIVATE versus-lib Qt6::Test)
    add_test(NAME EncoderSelectionTest COMMAND test_encoder_selection)
    versus_set_qt_test_environment(EncoderSelectionTest)

    # Test: VDO signaling helpers
    add_executable(test_vdo_signaling tests/test_vdo_signaling.cpp)
    set_target_properties(test_vdo_signaling PROPERTIES AUTOMOC ON)
    target_link_libraries(test_vdo_signaling PRIVATE versus-lib Qt6::Test)
    add_test(NAME VdoSignalingTest COMMAND test_vdo_signaling)
    versus_set_qt_test_environment(VdoSignalingTest)

    # Gate: callback-safe WebSocket retirement and reconnect lifecycle. This
    # compiles the production signaling source against a contract-faithful
    # test transport instead of linking the normal datachannel target.
    add_executable(test_vdo_signaling_lifecycle
        tests/test_vdo_signaling_lifecycle.cpp
        tests/signaling_lifecycle/fake_websocket.cpp
        src/signaling/vdo_signaling.cpp
        include/versus/signaling/vdo_signaling.h)
    target_include_directories(test_vdo_signaling_lifecycle BEFORE PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/signaling_lifecycle)
    target_include_directories(test_vdo_signaling_lifecycle PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${libdatachannel_SOURCE_DIR}/deps/json/include)
    target_link_libraries(test_vdo_signaling_lifecycle PRIVATE
        Qt6::Core
        Threads::Threads
        spdlog::spdlog
        mbedtls
        mbedx509
        mbedcrypto)
    add_test(NAME VdoSignalingLifecycleGate COMMAND test_vdo_signaling_lifecycle)
    versus_set_qt_test_environment(VdoSignalingLifecycleGate)
    # The child finish bounds total 25.4s when every deliberately broken
    # scenario hangs. Startup and post-kill waits can add another 28s, so keep
    # CTest outside the full supervisor bound and preserve its final summary.
    set_tests_properties(VdoSignalingLifecycleGate PROPERTIES TIMEOUT 65)

    # Test: WebRTC client ordering helpers
    add_executable(test_webrtc_client tests/test_webrtc_client.cpp)
    set_target_properties(test_webrtc_client PROPERTIES AUTOMOC ON)
    target_link_libraries(test_webrtc_client PRIVATE versus-lib Qt6::Test)
    add_test(NAME WebRtcClientTest COMMAND test_webrtc_client)
    versus_set_qt_test_environment(WebRtcClientTest)
    # Concurrency regressions must fail the gate instead of hanging ctest/CI
    # indefinitely if a future is blocked by a real transport deadlock. 30s was
    # too close to the runtime: the suite measures ~29.6s on this machine even
    # before the v0.2.65 merge, so it timed out on noise. 120s keeps the
    # deadlock guard meaningful while leaving that headroom.
    set_tests_properties(WebRtcClientTest PROPERTIES TIMEOUT 120)

    # Gate: app-level send-pacing plumbing, metrics, health and diagnostics
    add_executable(test_send_pacing_runtime tests/test_send_pacing_runtime.cpp)
    set_target_properties(test_send_pacing_runtime PROPERTIES AUTOMOC ON)
    target_link_libraries(test_send_pacing_runtime PRIVATE versus-lib Qt6::Test)
    add_test(NAME SendPacingRuntimeTest COMMAND test_send_pacing_runtime)
    versus_set_qt_test_environment(SendPacingRuntimeTest)
    # The paced-loopback cases negotiate a real DTLS pair; keep a hang bounded.
    set_tests_properties(SendPacingRuntimeTest PROPERTIES TIMEOUT 60)

    # Test: ICE config helpers
    add_executable(test_ice_config tests/test_ice_config.cpp)
    set_target_properties(test_ice_config PROPERTIES AUTOMOC ON)
    target_link_libraries(test_ice_config PRIVATE versus-lib Qt6::Test)
    # Force textual QtTest output even when CTest is launched from a hidden
    # Windows process so the release instrument can verify exact case totals.
    add_test(NAME IceConfigTest COMMAND test_ice_config -txt)
    versus_set_qt_test_environment(IceConfigTest)

    # Test: StatsPanel
    add_executable(test_stats_panel tests/test_stats_panel.cpp)
    set_target_properties(test_stats_panel PROPERTIES AUTOMOC ON)
    target_link_libraries(test_stats_panel PRIVATE versus-lib Qt6::Test)
    add_test(NAME StatsPanelTest COMMAND test_stats_panel)
    versus_set_qt_test_environment(StatsPanelTest)

    # Test: preset store (JSON, DPAPI protection, slot growth, provenance)
    add_executable(test_preset_store tests/test_preset_store.cpp)
    set_target_properties(test_preset_store PROPERTIES AUTOMOC ON)
    target_link_libraries(test_preset_store PRIVATE versus-lib Qt6::Test)
    add_test(NAME PresetStoreTest COMMAND test_preset_store)
    versus_set_qt_test_environment(PresetStoreTest)

    # Test: collapsible section persistence
    add_executable(test_collapsible_section tests/test_collapsible_section.cpp)
    set_target_properties(test_collapsible_section PROPERTIES AUTOMOC ON)
    target_link_libraries(test_collapsible_section PRIVATE versus-lib Qt6::Test)
    add_test(NAME CollapsibleSectionTest COMMAND test_collapsible_section)
    versus_set_qt_test_environment(CollapsibleSectionTest)

    # Test: share-link parsing and URL construction
    add_executable(test_share_link tests/test_share_link.cpp)
    set_target_properties(test_share_link PROPERTIES AUTOMOC ON)
    target_link_libraries(test_share_link PRIVATE versus-lib Qt6::Test)
    add_test(NAME ShareLinkTest COMMAND test_share_link)
    versus_set_qt_test_environment(ShareLinkTest)

    # Test: MainWindow
    add_executable(test_main_window tests/test_main_window.cpp)
    set_target_properties(test_main_window PROPERTIES AUTOMOC ON)
    target_link_libraries(test_main_window PRIVATE versus-lib Qt6::Test)
    add_test(NAME MainWindowTest COMMAND test_main_window)
    versus_set_qt_test_environment(MainWindowTest)

    # Sender: multistream worker protocol, supervisor, UI, codec probe, and hardware fallback ladder.
    add_executable(fake_sender_worker tests/fake_sender_worker.cpp)
    target_link_libraries(fake_sender_worker PRIVATE versus-sender-protocol)

    add_executable(test_sender_worker_protocol tests/test_sender_worker_protocol.cpp)
    set_target_properties(test_sender_worker_protocol PROPERTIES AUTOMOC ON)
    target_link_libraries(test_sender_worker_protocol PRIVATE versus-lib Qt6::Test)
    add_test(NAME SenderWorkerProtocolTest COMMAND test_sender_worker_protocol)
    versus_set_qt_test_environment(SenderWorkerProtocolTest)

    add_executable(test_sender_supervisor tests/test_sender_supervisor.cpp)
    set_target_properties(test_sender_supervisor PROPERTIES AUTOMOC ON)
    target_link_libraries(test_sender_supervisor PRIVATE versus-lib Qt6::Test)
    add_dependencies(test_sender_supervisor fake_sender_worker)
    add_test(NAME SenderSupervisorTest COMMAND test_sender_supervisor)
    versus_set_qt_test_environment(SenderSupervisorTest)

    add_executable(test_multistream_send_ui tests/test_multistream_send_ui.cpp)
    set_target_properties(test_multistream_send_ui PROPERTIES AUTOMOC ON)
    target_link_libraries(test_multistream_send_ui PRIVATE versus-lib Qt6::Test)
    add_test(NAME MultistreamSendUiTest COMMAND test_multistream_send_ui)
    versus_set_qt_test_environment(MultistreamSendUiTest)

    add_executable(test_codec_probe tests/test_codec_probe.cpp)
    set_target_properties(test_codec_probe PROPERTIES AUTOMOC ON)
    target_link_libraries(test_codec_probe PRIVATE versus-lib Qt6::Test)
    add_test(NAME CodecProbeTest COMMAND test_codec_probe)
    versus_set_qt_test_environment(CodecProbeTest)

    add_executable(test_codec_fallback_ladder tests/test_codec_fallback_ladder.cpp)
    set_target_properties(test_codec_fallback_ladder PROPERTIES AUTOMOC ON)
    target_link_libraries(test_codec_fallback_ladder PRIVATE versus-lib versus-receiver-viewer Qt6::Test)
    add_test(NAME CodecFallbackLadderTest COMMAND test_codec_fallback_ladder)
    versus_set_qt_test_environment(CodecFallbackLadderTest)

    # Test: LocalControlServer
    add_executable(test_local_control_server tests/test_local_control_server.cpp)
    set_target_properties(test_local_control_server PROPERTIES AUTOMOC ON)
    target_link_libraries(test_local_control_server PRIVATE versus-lib Qt6::Test Qt6::Network)
    add_test(NAME LocalControlServerTest COMMAND test_local_control_server)
    versus_set_qt_test_environment(LocalControlServerTest)

    # Test: crash reporter child-process artifact writing
    if(WIN32)
        add_executable(test_crash_reporter
            tests/test_crash_reporter.cpp
            src/diagnostics/crash_reporter.cpp
            include/versus/diagnostics/crash_reporter.h)
        target_include_directories(test_crash_reporter PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
        target_link_libraries(test_crash_reporter PRIVATE spdlog::spdlog dbghelp)
        add_test(NAME CrashReporterTest COMMAND test_crash_reporter)
    endif()

    # Receiver: worker JSON-lines protocol and the QProcess supervisor.
    # The fake worker is the same Qt-free binary shape as spout-put-receiver, so the supervisor
    # tests drive a real child process rather than a stub object.
    add_executable(fake_receiver_worker tests/fake_receiver_worker.cpp)
    target_link_libraries(fake_receiver_worker PRIVATE versus-receiver-protocol)

    add_executable(test_worker_protocol tests/test_worker_protocol.cpp)
    set_target_properties(test_worker_protocol PROPERTIES AUTOMOC ON)
    target_link_libraries(test_worker_protocol PRIVATE versus-receiver-protocol Qt6::Test)
    add_test(NAME WorkerProtocolTest COMMAND test_worker_protocol)
    versus_set_qt_test_environment(WorkerProtocolTest)

    add_executable(test_receiver_supervisor tests/test_receiver_supervisor.cpp)
    set_target_properties(test_receiver_supervisor PROPERTIES AUTOMOC ON)
    target_compile_definitions(test_receiver_supervisor PRIVATE
        "FAKE_RECEIVER_WORKER_PATH=\"$<TARGET_FILE:fake_receiver_worker>\"")
    target_link_libraries(test_receiver_supervisor PRIVATE versus-receiver Qt6::Test)
    add_dependencies(test_receiver_supervisor fake_receiver_worker)
    add_test(NAME ReceiverSupervisorTest COMMAND test_receiver_supervisor)
    versus_set_qt_test_environment(ReceiverSupervisorTest)

    add_executable(test_congestion_monitor tests/test_congestion_monitor.cpp)
    set_target_properties(test_congestion_monitor PROPERTIES AUTOMOC ON)
    target_link_libraries(test_congestion_monitor PRIVATE versus-receiver Qt6::Test)
    add_test(NAME CongestionMonitorTest COMMAND test_congestion_monitor)
    versus_set_qt_test_environment(CongestionMonitorTest)

    # The receive CLI is tested by running the built app: the flags exist to be typed, and only
    # the process exit code and stderr prove what they do.
    add_executable(test_receive_cli tests/test_receive_cli.cpp)
    set_target_properties(test_receive_cli PROPERTIES AUTOMOC ON)
    target_link_libraries(test_receive_cli PRIVATE Qt6::Test Qt6::Core Qt6::Network)
    # The headless reader gate and the worker process's stop/pump sequencing are header-only seams
    # shared with the app, so this test can pin them without a second copy.
    target_include_directories(test_receive_cli PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_dependencies(test_receive_cli game-capture)
    add_test(NAME ReceiveCliTest COMMAND test_receive_cli)
    versus_set_qt_test_environment(ReceiveCliTest)

    # Receiver: strict receive-URL parsing and de-salting (Qt-free module, Qt test harness), then
    # the viewer-role signalling additions on the existing VdoSignaling.
    add_executable(test_receive_url tests/test_receive_url.cpp)
    set_target_properties(test_receive_url PROPERTIES AUTOMOC ON)
    target_link_libraries(test_receive_url PRIVATE versus-receiver-protocol Qt6::Test)
    add_test(NAME ReceiveUrlTest COMMAND test_receive_url)
    versus_set_qt_test_environment(ReceiveUrlTest)

    add_executable(test_receive_signaling tests/test_receive_signaling.cpp)
    set_target_properties(test_receive_signaling PROPERTIES AUTOMOC ON)
    target_link_libraries(test_receive_signaling PRIVATE versus-lib Qt6::Test)
    add_test(NAME ReceiveSignalingTest COMMAND test_receive_signaling)
    versus_set_qt_test_environment(ReceiveSignalingTest)

    # Receiver: per-card rotating logs, hardware report and support bundle.
    add_executable(test_receiver_log tests/test_receiver_log.cpp)
    set_target_properties(test_receiver_log PROPERTIES AUTOMOC ON)
    target_link_libraries(test_receiver_log PRIVATE versus-receiver-protocol Qt6::Test)
    add_test(NAME ReceiverLogTest COMMAND test_receiver_log)
    versus_set_qt_test_environment(ReceiverLogTest)

    add_executable(test_receiver_diagnostics tests/test_receiver_diagnostics.cpp)
    set_target_properties(test_receiver_diagnostics PROPERTIES AUTOMOC ON)
    target_link_libraries(test_receiver_diagnostics PRIVATE versus-receiver versus-lib Qt6::Test)
    add_test(NAME ReceiverDiagnosticsTest COMMAND test_receiver_diagnostics)
    versus_set_qt_test_environment(ReceiverDiagnosticsTest)

    # Receiver: the packed-sbs-v1 handshake token (send/ack/withdraw plus the optional alpha_meta).
    add_executable(test_packed_alpha_protocol tests/test_packed_alpha_protocol.cpp)
    set_target_properties(test_packed_alpha_protocol PROPERTIES AUTOMOC ON)
    target_link_libraries(test_packed_alpha_protocol PRIVATE versus-receiver-protocol Qt6::Test)
    add_test(NAME PackedAlphaProtocolTest COMMAND test_packed_alpha_protocol)
    versus_set_qt_test_environment(PackedAlphaProtocolTest)

    # Receiver: RTP reordering, NACK/RTX and H.264/H.265 access-unit emission. The pipeline links
    # datachannel-static because it drives libdatachannel's own depacketizers.
    add_executable(test_rtp_reorder tests/test_rtp_reorder.cpp)
    set_target_properties(test_rtp_reorder PROPERTIES AUTOMOC ON)
    target_link_libraries(test_rtp_reorder PRIVATE versus-receiver-protocol Qt6::Test)
    add_test(NAME RtpReorderTest COMMAND test_rtp_reorder)
    versus_set_qt_test_environment(RtpReorderTest)

    # Benchmark helper: Video encoder real-time throughput/stability probe
    add_executable(bench_video_encoder tests/bench_video_encoder.cpp)
    target_link_libraries(bench_video_encoder PRIVATE versus-lib)

    # Spout validation helper: deterministic RGBA sender for manual and E2E workflows.
    if(WIN32 AND VERSUS_USE_SPOUT AND TARGET SpoutLibrary_static)
        add_executable(test_spout_capture tests/test_spout_capture.cpp)
        set_target_properties(test_spout_capture PROPERTIES AUTOMOC ON)
        target_link_libraries(test_spout_capture PRIVATE versus-lib Qt6::Test SpoutLibrary_static)
        target_include_directories(test_spout_capture PRIVATE ${spout2_SOURCE_DIR}/SPOUTSDK/SpoutLibrary)
        add_test(NAME SpoutCaptureTest COMMAND test_spout_capture)
        versus_set_qt_test_environment(SpoutCaptureTest)

        add_executable(spout_test_sender tests/spout_test_sender.cpp)
        target_link_libraries(spout_test_sender PRIVATE SpoutLibrary_static)
        target_include_directories(spout_test_sender PRIVATE ${spout2_SOURCE_DIR}/SPOUTSDK/SpoutLibrary ${CMAKE_CURRENT_SOURCE_DIR}/include)

        # Reference recorder: captures a real transparent Spout sender to a
        # lossless alpha-preserving file. Links only SpoutLibrary_static so it
        # runs without Qt on PATH.
        add_executable(spout_record tests/spout_record.cpp)
        target_link_libraries(spout_record PRIVATE SpoutLibrary_static)
        target_include_directories(spout_record PRIVATE ${spout2_SOURCE_DIR}/SPOUTSDK/SpoutLibrary)

        add_executable(ffmpeg_probe_hang_helper tests/ffmpeg_probe_hang_helper.cpp)
        add_executable(ffmpeg_encoder_stall_helper tests/ffmpeg_encoder_stall_helper.cpp)
        add_dependencies(test_spout_capture
            spout_test_sender
            ffmpeg_probe_hang_helper
            ffmpeg_encoder_stall_helper)

        # Sender worker startup/teardown: drives the real spout-put.exe --sender-worker with a
        # real VersusApp and the Spout fixture above, so the runtime-event startup reason and the
        # fatal-exit stdin reader teardown are exercised through the actual worker process.
        add_executable(test_sender_worker_startup tests/test_sender_worker_startup.cpp)
        set_target_properties(test_sender_worker_startup PROPERTIES AUTOMOC ON)
        target_link_libraries(test_sender_worker_startup PRIVATE versus-lib Qt6::Test)
        add_dependencies(test_sender_worker_startup game-capture spout_test_sender)
        add_test(NAME SenderWorkerStartupTest COMMAND test_sender_worker_startup)
        versus_set_qt_test_environment(SenderWorkerStartupTest)
    endif()

endif()

# Receiver component build fragments. Each component owns one file here so
# parallel work does not edit this shared list. CONFIGURE_DEPENDS re-runs CMake
# when a component adds its fragment.
file(GLOB _versus_component_fragments CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_LIST_DIR}/cmake/receiver/*.cmake")
foreach(_versus_component_fragment IN LISTS _versus_component_fragments)
    include("${_versus_component_fragment}")
endforeach()

if(TARGET versus-receiver-av1)
    target_link_libraries(versus-receiver-protocol PUBLIC versus-receiver-av1)
endif()

if(TARGET versus-receiver-decoder)
    if(TARGET game-capture)
        target_compile_definitions(game-capture PRIVATE VERSUS_HAVE_RECEIVER_DECODER=1)
        target_link_libraries(game-capture PRIVATE versus-receiver-decoder)
    endif()
    if(TARGET versus-lib)
        target_compile_definitions(versus-lib PUBLIC VERSUS_HAVE_RECEIVER_DECODER=1)
        target_link_libraries(versus-lib PUBLIC versus-receiver-decoder)
    endif()
endif()

# The worker is a second process, not a library: spout-put.exe spawns spout-put-receiver.exe
# from its own directory and test_receive_cli drives `spout-put.exe --receive`. Building either
# target alone on a clean tree therefore has to build the worker as well, or the app starts and
# exits with code 2 because its child is missing, and an incremental build can leave a stale
# worker next to a rebuilt app. Guarded because the worker fragment skips itself on non-Windows
# hosts or when its sources are absent.
if(TARGET game-capture AND TARGET spout-put-receiver)
    add_dependencies(game-capture spout-put-receiver)
endif()

# Targets that load the FFmpeg DLLs from <bin>/ffmpeg/bin have to stage them themselves: building one
# of them alone on a fresh build directory used to leave the directory empty, because staging hung
# off game-capture's POST_BUILD step. Every name here is optional, so a configure that skips a
# fragment (or a non-Windows host) still configures.
if(TARGET stage-ffmpeg)
    foreach(_versus_ffmpeg_consumer IN ITEMS
        game-capture
        spout-put-receiver
        test_decoder_selection
        test_receiver_worker_integration
        test_main_window
        test_receiver_diagnostics
        test_spout_capture
        bench_video_encoder
        spout_record)
        if(TARGET ${_versus_ffmpeg_consumer})
            add_dependencies(${_versus_ffmpeg_consumer} stage-ffmpeg)
        endif()
    endforeach()
endif()
