# Receiver component: the worker process core (plan Task 10a skeleton, 10b video path).
#
# Component fragment: native-qt/CMakeLists.txt globs cmake/receiver/*.cmake, so a new component owns
# its target and its test without editing the shared list.
#
# The worker is Qt-free by design, so it links the receiver component libraries and the signalling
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

if(NOT TARGET spout-put-receiver)
    message(STATUS "Receiver worker component skipped: no spout-put-receiver target")
    return()
endif()

# The viewer session's production port wraps versus::signaling::VdoSignaling. That source is Qt-free
# (nlohmann, libdatachannel, spdlog, mbedtls), so the worker compiles it directly instead of linking
# versus-lib, which would pull Qt Widgets into a Qt-free process.
set(_worker_signaling_source src/signaling/vdo_signaling.cpp)
if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${_worker_signaling_source}")
    message(STATUS "Receiver worker component skipped: signalling source missing")
    return()
endif()

target_sources(spout-put-receiver PRIVATE
    src/receiver/receiver_worker.cpp
    include/versus/receiver/receiver_worker.h
    ${_worker_signaling_source})
target_include_directories(spout-put-receiver PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${libdatachannel_SOURCE_DIR}/deps/json/include)
# d3d11: the device and the ring. dxgi: the adapter description the diagnostics report later.
# The receiver components supply the session, the decoder, the unpack and the Spout sender; each is
# defined by its own fragment, so this list must stay free of sources another fragment owns.
target_link_libraries(spout-put-receiver PRIVATE
    d3d11
    dxgi
    versus-receiver-protocol
    versus-receiver-viewer
    versus-receiver-decoder
    versus-sbs-unpack
    versus-receiver-spout-sender
    versus-receiver-audio
    versus-receiver-opus)

if(NOT VERSUS_BUILD_TESTS)
    return()
endif()

add_executable(test_receiver_worker_integration tests/test_receiver_worker_integration.cpp
    src/receiver/receiver_worker.cpp
    ${_worker_signaling_source})
set_target_properties(test_receiver_worker_integration PROPERTIES AUTOMOC ON)
target_include_directories(test_receiver_worker_integration PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${libdatachannel_SOURCE_DIR}/deps/json/include)
# The worker translation unit owns the Spout sink, so the test link needs that component too even
# though the test publishes through a stub: the symbols must resolve.
target_link_libraries(test_receiver_worker_integration PRIVATE
    versus-receiver-protocol
    versus-receiver-viewer
    versus-receiver-decoder
    versus-sbs-unpack
    versus-receiver-spout-sender
    versus-receiver-audio
    versus-receiver-opus
    # versus-lib supplies the shipped OpusEncoder, so the audio slot encodes a real packet rather than
    # a hand-built byte string.
    versus-lib
    Qt6::Test
    d3d11
    dxgi)
add_test(NAME ReceiverWorkerIntegrationTest COMMAND test_receiver_worker_integration)
versus_set_qt_test_environment(ReceiverWorkerIntegrationTest)
