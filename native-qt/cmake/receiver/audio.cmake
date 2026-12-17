# Per-stream WASAPI renderer and the Streamlabs capture window (receiver plan Task 9).
#
# Component fragment: native-qt/CMakeLists.txt globs cmake/receiver/*.cmake and includes each one, so
# this file owns its library, its test and its system libraries without touching the shared list.
#
# The renderer is Windows-only (WASAPI + Win32 window); other platforms skip the component entirely.
# audio_format_converter.cpp is deliberately NOT listed: it already compiles into versus-lib, and a
# second copy inside this archive risks duplicate symbols when the app links both.
if(NOT WIN32)
    message(STATUS "Audio renderer component skipped: Windows only")
    return()
endif()

set(_versus_audio_renderer_sources
    src/receiver/audio_renderer.cpp
    src/receiver/receiver_audio_window.cpp
    include/versus/receiver/audio_renderer.h
    include/versus/receiver/receiver_audio_window.h)
foreach(_versus_audio_source IN LISTS _versus_audio_renderer_sources)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${_versus_audio_source}")
        message(STATUS "Audio renderer component skipped until ${_versus_audio_source} exists")
        return()
    endif()
endforeach()

add_library(versus-receiver-audio STATIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/receiver/audio_renderer.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/receiver/receiver_audio_window.cpp)
target_include_directories(versus-receiver-audio PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
# ole32: CoInitializeEx, CoCreateInstance, CoTaskMemFree. user32: the capture window. uuid: the
# PKEY_Device_FriendlyName property key. No mmdevapi: this module never calls
# ActivateAudioInterfaceAsync for the process-loopback virtual device (that is the capture path).
target_link_libraries(versus-receiver-audio PUBLIC ole32 user32 uuid)

if(VERSUS_BUILD_TESTS)
    add_executable(test_audio_renderer tests/test_audio_renderer.cpp)
    set_target_properties(test_audio_renderer PROPERTIES AUTOMOC ON)
    target_link_libraries(test_audio_renderer PRIVATE versus-receiver-audio Qt6::Test)
    add_test(NAME AudioRendererTest COMMAND test_audio_renderer)
    versus_set_qt_test_environment(AudioRendererTest)
endif()
