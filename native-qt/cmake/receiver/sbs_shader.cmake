# SBS alpha unpack: the reference math and the D3D11 compute pass (receiver plan Task 7).
#
# Component fragment: native-qt/CMakeLists.txt globs cmake/receiver/*.cmake, so this file owns both
# targets and both tests and the shared list is never edited.

if(NOT WIN32)
    message(STATUS "Receiver SBS unpack component skipped: Windows only")
    return()
endif()

add_library(versus-sbs-unpack STATIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/receiver/unpack_reference.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/receiver/sbs_unpacker.cpp)
target_include_directories(versus-sbs-unpack PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
# D3DCompile for the cs_5_0 source, D3D11 for the device and the textures.
target_link_libraries(versus-sbs-unpack PUBLIC d3d11 d3dcompiler)

if(VERSUS_BUILD_TESTS)
    add_executable(test_unpack_reference tests/test_unpack_reference.cpp)
    set_target_properties(test_unpack_reference PROPERTIES AUTOMOC ON)
    target_link_libraries(test_unpack_reference PRIVATE versus-sbs-unpack Qt6::Test)
    add_test(NAME UnpackReferenceTest COMMAND test_unpack_reference)
    versus_set_qt_test_environment(UnpackReferenceTest)

    add_executable(test_sbs_unpacker tests/test_sbs_unpacker.cpp)
    set_target_properties(test_sbs_unpacker PROPERTIES AUTOMOC ON)
    target_link_libraries(test_sbs_unpacker PRIVATE versus-sbs-unpack Qt6::Test)
    add_test(NAME SbsUnpackerTest COMMAND test_sbs_unpacker)
    versus_set_qt_test_environment(SbsUnpackerTest)
endif()
