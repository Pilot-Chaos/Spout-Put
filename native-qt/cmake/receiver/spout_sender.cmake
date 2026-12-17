# Receiver component: SpoutDX sender and clear frame (receiver plan Task 8).
#
# Component fragment: native-qt/CMakeLists.txt globs cmake/receiver/*.cmake with CONFIGURE_DEPENDS,
# so this file owns its target and its test and the shared list is never edited.
#
# The sender is SpoutDX, not SpoutLibrary: SpoutLibrary has no ID3D11Texture2D send, so a decoded
# frame would pay a readback. SpoutDX_static comes from the pinned Spout2 fetch
# (SPOUT_BUILD_SPOUTDX ON in native-qt/CMakeLists.txt).

if(NOT WIN32 OR NOT TARGET SpoutDX_static)
    message(STATUS "Spout sender component skipped: SpoutDX_static is not available")
    return()
endif()

foreach(_sender_source
        src/receiver/spout_receiver_sender.cpp
        include/versus/receiver/spout_receiver_sender.h
        tests/test_spout_receiver_sender.cpp)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${_sender_source}")
        message(STATUS "Spout sender component skipped until ${_sender_source} exists")
        return()
    endif()
endforeach()

add_library(versus-receiver-spout-sender STATIC
    src/receiver/spout_receiver_sender.cpp
    include/versus/receiver/spout_receiver_sender.h)
target_include_directories(versus-receiver-spout-sender PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(versus-receiver-spout-sender PUBLIC SpoutDX_static d3d11)

if(MSVC)
    # Spout headers include the full windows.h; this is the same define the Spout targets get.
    target_compile_options(versus-receiver-spout-sender PRIVATE /UWIN32_LEAN_AND_MEAN)
endif()

if(VERSUS_BUILD_TESTS)
    add_executable(test_spout_receiver_sender tests/test_spout_receiver_sender.cpp)
    set_target_properties(test_spout_receiver_sender PROPERTIES AUTOMOC ON)
    target_link_libraries(test_spout_receiver_sender PRIVATE versus-receiver-spout-sender Qt6::Test)
    if(MSVC)
        target_compile_options(test_spout_receiver_sender PRIVATE /UWIN32_LEAN_AND_MEAN)
    endif()
    add_test(NAME SpoutReceiverSenderTest COMMAND test_spout_receiver_sender)
    # The test publishes real Spout senders, so it must not run from a tree that blocks the sender
    # registry; the build directory lives outside <outside-restricted-tree> and the test names its own senders.
    versus_set_qt_test_environment(SpoutReceiverSenderTest)
endif()
