# Automatic scene setup (OBS WebSocket 5.x, Streamlabs Desktop SockJS/JSON-RPC, Settings tab,
# and bundled static OBS Lua script).

if(NOT TARGET versus-lib AND NOT TARGET game-capture)
    message(STATUS "Scene setup component skipped: no app target")
    return()
endif()

foreach(_scene_setup_source
        include/versus/receiver/scene_setup_client.h
        src/receiver/scene_setup_client.cpp
        include/versus/receiver/scene_setup_settings.h
        src/receiver/scene_setup_settings.cpp
        include/versus/ui/settings_tab.h
        src/ui/settings_tab.cpp)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${_scene_setup_source}")
        message(STATUS "Scene setup component skipped until ${_scene_setup_source} exists")
        return()
    endif()
endforeach()

if(TARGET versus-lib)
    target_sources(versus-lib PRIVATE
        src/receiver/scene_setup_client.cpp
        src/receiver/scene_setup_settings.cpp
        src/ui/settings_tab.cpp
        include/versus/receiver/scene_setup_client.h
        include/versus/receiver/scene_setup_settings.h
        include/versus/ui/settings_tab.h)
endif()

if(TARGET game-capture)
    target_sources(game-capture PRIVATE
        src/receiver/scene_setup_client.cpp
        src/receiver/scene_setup_settings.cpp
        src/ui/settings_tab.cpp
        include/versus/receiver/scene_setup_client.h
        include/versus/receiver/scene_setup_settings.h
        include/versus/ui/settings_tab.h)

    # Stage the static Lua script beside the built executable so "Open Script Folder" works in dev builds.
    set(_lua_script_src "${CMAKE_CURRENT_SOURCE_DIR}/../receiver/obs/setup-receiver-spout.lua")
    if(EXISTS "${_lua_script_src}")
        add_custom_command(TARGET game-capture POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:game-capture>/obs-scripts"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${_lua_script_src}"
                "$<TARGET_FILE_DIR:game-capture>/obs-scripts/setup-receiver-spout.lua"
            COMMENT "Staging setup-receiver-spout.lua")
    endif()
endif()

if(NOT VERSUS_BUILD_TESTS)
    return()
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_scene_setup_client.cpp")
    add_executable(test_scene_setup_client tests/test_scene_setup_client.cpp)
    set_target_properties(test_scene_setup_client PROPERTIES AUTOMOC ON)
    target_link_libraries(test_scene_setup_client PRIVATE versus-lib Qt6::Test)
    add_test(NAME SceneSetupClientTest COMMAND test_scene_setup_client)
    versus_set_qt_test_environment(SceneSetupClientTest)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_settings_tab.cpp")
    add_executable(test_settings_tab tests/test_settings_tab.cpp)
    set_target_properties(test_settings_tab PROPERTIES AUTOMOC ON)
    target_link_libraries(test_settings_tab PRIVATE versus-lib Qt6::Test Qt6::Widgets)
    add_test(NAME SettingsTabTest COMMAND test_settings_tab)
    versus_set_qt_test_environment(SettingsTabTest)
endif()
