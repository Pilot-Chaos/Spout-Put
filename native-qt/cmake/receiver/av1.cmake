# AV1 RTP depacketizer (receiver Task 5).
#
# Component fragment: native-qt/CMakeLists.txt globs cmake/receiver/*.cmake and includes each one,
# so this file owns its own sources and test without touching the shared list. See README.md in this
# directory for the rules.

add_library(versus-receiver-av1 STATIC
    src/receiver/av1_depacketizer.cpp
    include/versus/receiver/av1_depacketizer.h)
target_include_directories(versus-receiver-av1 PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)

if(VERSUS_BUILD_TESTS)
    add_executable(test_av1_depacketizer tests/test_av1_depacketizer.cpp)
    set_target_properties(test_av1_depacketizer PROPERTIES AUTOMOC ON)
    target_link_libraries(test_av1_depacketizer PRIVATE versus-receiver-av1 Qt6::Test)
    add_test(NAME Av1DepacketizerTest COMMAND test_av1_depacketizer)
    versus_set_qt_test_environment(Av1DepacketizerTest)
endif()
