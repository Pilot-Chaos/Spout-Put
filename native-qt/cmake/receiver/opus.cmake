# Receive-side Opus decoder (receiver Task F3).
#
# Component fragment: native-qt/CMakeLists.txt globs cmake/receiver/*.cmake and includes each one, so
# this file owns its library and its test without touching the shared list.
#
# The decoder is Qt-free on purpose: the worker executable has no Qt on PATH, and the wrapper is
# shared with the test that pairs it against the shipped encoder. versus-lib is linked only by the
# test target, never by the decoder library.

foreach(_versus_opus_source
        src/receiver/opus_decoder.cpp
        include/versus/receiver/opus_decoder.h
        tests/test_opus_decoder.cpp)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${_versus_opus_source}")
        message(STATUS "Opus decoder component skipped until ${_versus_opus_source} exists")
        return()
    endif()
endforeach()

if(NOT TARGET opus)
    message(STATUS "Opus decoder component skipped: the opus target is unavailable")
    return()
endif()

add_library(versus-receiver-opus STATIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/receiver/opus_decoder.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/include/versus/receiver/opus_decoder.h)
target_include_directories(versus-receiver-opus PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(versus-receiver-opus PUBLIC opus)
if(DEFINED opus_SOURCE_DIR)
    target_include_directories(versus-receiver-opus PRIVATE ${opus_SOURCE_DIR}/include)
endif()

if(VERSUS_BUILD_TESTS)
    add_executable(test_opus_decoder tests/test_opus_decoder.cpp)
    set_target_properties(test_opus_decoder PROPERTIES AUTOMOC ON)
    # versus-lib supplies the shipped OpusEncoder the round-trip test pairs the decoder with.
    target_link_libraries(test_opus_decoder PRIVATE versus-receiver-opus versus-lib Qt6::Test)
    add_test(NAME OpusDecoderTest COMMAND test_opus_decoder)
    versus_set_qt_test_environment(OpusDecoderTest)
endif()
