# Receiver component: receive page, cards and per-card settings (plan Task 11).
#
# This fragment is picked up by the glob in native-qt/CMakeLists.txt (cmake/receiver/*.cmake), so the
# shared file list is not edited for a new component. It guards every source it needs: the build must
# keep working while other tasks land parts of the UI.

# The UI lives in versus-lib when that library exists (tests build) and inside game-capture otherwise
# (a release configure defines only the app). A tree with neither target must not fail here.
if(NOT TARGET versus-lib AND NOT TARGET game-capture)
    message(STATUS "Receive UI component skipped: no app target")
    return()
endif()
#
# The tab owns the receiver supervisor (created on first activation; cards hold neither the supervisor
# nor a worker process): it renders card state, edits the per-card settings blob, and routes
# activate/stop/restart requests through the supervisor.

foreach(_receive_ui_source
        include/versus/ui/receive_tab.h
        src/ui/receive_tab.cpp
        include/versus/ui/receive_card.h
        src/ui/receive_card.cpp
        include/versus/receiver/receive_settings.h
        src/receiver/receive_settings.cpp
        tests/test_receive_ui.cpp
        tests/test_receive_settings.cpp)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${_receive_ui_source}")
        message(STATUS "Receive UI component skipped until ${_receive_ui_source} exists")
        return()
    endif()
endforeach()

# The page, the card and the settings store are part of the app's UI library: MainWindow embeds the
# tab, so versus-lib is where they belong.
# The audio device list comes from the renderer's MMDevice enumeration; the tab is the only caller.
if(TARGET versus-lib AND TARGET versus-receiver-audio)
    target_link_libraries(versus-lib PRIVATE versus-receiver-audio)
endif()
if(TARGET game-capture AND TARGET versus-receiver-audio)
    target_link_libraries(game-capture PRIVATE versus-receiver-audio)
endif()

if(TARGET versus-lib)
    target_sources(versus-lib PRIVATE
        src/ui/receive_tab.cpp
        src/ui/receive_card.cpp
        src/receiver/receive_settings.cpp
        include/versus/ui/receive_tab.h
        include/versus/ui/receive_card.h
        include/versus/receiver/receive_settings.h)
endif()

# The application target compiles its own source list and does not link versus-lib, so the same three
# sources have to be added there explicitly - otherwise main_window.cpp references ReceiveTab and the
# link fails with LNK2019. This is the trap t15 hit with versus_app.cpp; the fragment owns it now.
if(TARGET game-capture)
    # The headers are listed too: AUTOMOC builds the moc for a Q_OBJECT class from the headers a
    # target is given, so without them the tab's metaObject is undefined at link time.
    target_sources(game-capture PRIVATE
        src/ui/receive_tab.cpp
        src/ui/receive_card.cpp
        src/receiver/receive_settings.cpp
        include/versus/ui/receive_tab.h
        include/versus/ui/receive_card.h
        include/versus/receiver/receive_settings.h)
endif()

if(NOT VERSUS_BUILD_TESTS)
    return()
endif()

add_executable(test_receive_ui tests/test_receive_ui.cpp)
set_target_properties(test_receive_ui PROPERTIES AUTOMOC ON)
target_link_libraries(test_receive_ui PRIVATE versus-lib Qt6::Test Qt6::Widgets)
add_test(NAME ReceiveUiTest COMMAND test_receive_ui)
versus_set_qt_test_environment(ReceiveUiTest)

add_executable(test_receive_settings tests/test_receive_settings.cpp)
set_target_properties(test_receive_settings PROPERTIES AUTOMOC ON)
target_link_libraries(test_receive_settings PRIVATE versus-lib Qt6::Test)
add_test(NAME ReceiveSettingsTest COMMAND test_receive_settings)
versus_set_qt_test_environment(ReceiveSettingsTest)
