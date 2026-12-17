# Viewer peer-connection session (receiver Task F2).
#
# Component fragment: native-qt/CMakeLists.txt globs cmake/receiver/*.cmake and includes each one, so
# this file owns its own sources and test without touching the shared list.

set(VERSUS_VIEWER_SOURCES
    src/receiver/viewer_session.cpp
    include/versus/receiver/viewer_session.h)

if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/receiver/viewer_session.cpp")
    message(WARNING "viewer_session.cpp is missing; the viewer session component is skipped")
    return()
endif()

add_library(versus-receiver-viewer STATIC ${VERSUS_VIEWER_SOURCES})
target_include_directories(versus-receiver-viewer PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
# versus-receiver-protocol carries the packed-alpha codec and ReceiveCodec; datachannel-static is the
# peer connection. RtcpReceivingSession needs RTC_ENABLE_MEDIA, which the protocol target already
# requests for the pipeline.
target_link_libraries(versus-receiver-viewer
    PUBLIC versus-receiver-protocol
    PRIVATE datachannel-static)

if(VERSUS_BUILD_TESTS)
    add_executable(test_viewer_session tests/test_viewer_session.cpp)
    set_target_properties(test_viewer_session PROPERTIES AUTOMOC ON)
    # versus-lib supplies versus::signaling::VdoSignaling, which the production port wraps. Only the
    # executable needs it resolved; the library itself stays free of the app and the worker decides
    # in Task 10 how it links signalling (versus-lib, or the signalling sources alone, to stay
    # Qt-free).
    target_link_libraries(test_viewer_session PRIVATE versus-receiver-viewer versus-lib Qt6::Test)
    add_test(NAME ViewerSessionTest COMMAND test_viewer_session)
    versus_set_qt_test_environment(ViewerSessionTest)
endif()
