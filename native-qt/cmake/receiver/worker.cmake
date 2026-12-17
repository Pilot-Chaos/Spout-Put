# Receiver component: the worker process core (plan Tasks 10a-10c: skeleton, video path, audio path).
#
# Component fragment: native-qt/CMakeLists.txt globs cmake/receiver/*.cmake, so a new component owns
# its target and its test without editing the shared list.
#
# The worker is Qt-free by design and plays the stream's audio itself (Task 10c: WASAPI output through
# versus-receiver-audio), so it links the receiver component libraries and the signalling
# source directly rather than versus-lib (which drags Qt Widgets in). vdo_signaling.cpp is Qt-free -
# nlohmann, libdatachannel, spdlog and mbedtls only - and it is compiled here so the viewer session's
# production signalling port resolves without the app library.
if(NOT WIN32)
    message(STATUS "Receiver worker component skipped: Windows only")
    return()
endif()

foreach(_worker_source
        include/versus/receiver/receiver_worker.h
        src/receiver/receiver_worker.cpp
        src/receiver/receiver_main.cpp
        tests/test_receiver_worker_integration.cpp)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${_worker_source}")
        message(STATUS "Receiver worker component skipped until ${_worker_source} exists")
        return()
    endif()
endforeach()

# Every component below is owned by its own fragment, and those fragments skip themselves on a
# missing precondition (no FFmpeg headers, no Opus, VERSUS_USE_SPOUT=OFF). A skipped name in
# target_link_libraries is not "nothing to link": CMake forwards it to the linker as a raw
# `versus-receiver-decoder.lib`, which fails with a file-not-found far from the cause. Require the
# targets up front and skip the worker with a message that names the missing component instead.
set(_worker_component_targets
    versus-receiver-viewer
    versus-receiver-decoder
    versus-receiver-av1
    versus-sbs-unpack
    versus-receiver-spout-sender
    versus-receiver-audio
    versus-receiver-opus)
foreach(_worker_component IN LISTS _worker_component_targets)
    if(NOT TARGET ${_worker_component})
        message(STATUS "Receiver worker component skipped: ${_worker_component} is not built")
        return()
    endif()
endforeach()

# The viewer session's production port wraps versus::signaling::VdoSignaling. That source is Qt-free
# (nlohmann, libdatachannel, spdlog, mbedtls), so the worker compiles it directly instead of linking
# versus-lib, which would pull Qt Widgets into a Qt-free process.
set(_worker_signaling_source src/signaling/vdo_signaling.cpp)
if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${_worker_signaling_source}")
    message(STATUS "Receiver worker component skipped: signalling source missing")
    return()
endif()

add_executable(spout-put-receiver
    src/receiver/receiver_main.cpp
    src/receiver/receiver_worker.cpp
    include/versus/receiver/receiver_worker.h
    ${_worker_signaling_source}
    ${CMAKE_CURRENT_SOURCE_DIR}/resources/app.rc)
target_include_directories(spout-put-receiver PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${libdatachannel_SOURCE_DIR}/deps/json/include)
# d3d11: the device and the ring. dxgi: the adapter description the diagnostics report later.
# The receiver components supply the session, the decoder, the unpack and the Spout sender; each is
# defined by its own fragment, so this list must stay free of sources another fragment owns.
target_link_libraries(spout-put-receiver PRIVATE
    d3d11
    dxgi
    winmm
    versus-receiver-protocol
    ${_worker_component_targets})

if(NOT VERSUS_BUILD_TESTS)
    return()
endif()

# vdo_signaling.cpp is NOT compiled here: this target links versus-lib below, which already owns
# that translation unit. Two copies would be two definitions of the same symbols with whatever
# PUBLIC definitions versus-lib carries - the ODR hazard the component README forbids.
add_executable(test_receiver_worker_integration tests/test_receiver_worker_integration.cpp
    src/receiver/receiver_worker.cpp)
set_target_properties(test_receiver_worker_integration PROPERTIES AUTOMOC ON)
target_include_directories(test_receiver_worker_integration PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${libdatachannel_SOURCE_DIR}/deps/json/include)
# The worker translation unit owns the Spout sink, so the test link needs that component too even
# though the test publishes through a stub: the symbols must resolve.
target_link_libraries(test_receiver_worker_integration PRIVATE
    versus-receiver-protocol
    ${_worker_component_targets}
    # versus-lib supplies the shipped OpusEncoder, so the audio slot encodes a real packet rather than
    # a hand-built byte string.
    versus-lib
    Qt6::Test
    d3d11
    dxgi
    winmm)
add_test(NAME ReceiverWorkerIntegrationTest COMMAND test_receiver_worker_integration)
versus_set_qt_test_environment(ReceiverWorkerIntegrationTest)