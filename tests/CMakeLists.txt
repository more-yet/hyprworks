add_executable(hyprworks-invocation-core invocation_core.cpp)
target_link_libraries(hyprworks-invocation-core PRIVATE hyprworks-lua PkgConfig::HYPRWORKS_lua Threads::Threads)
target_compile_definitions(hyprworks-invocation-core PRIVATE $<$<BOOL:${HYPRWORKS_BUILD_GUI}>:HYPRWORKS_HAS_GUI>)
add_test(NAME invocation-core COMMAND hyprworks-invocation-core)
add_test(NAME host-io COMMAND $<TARGET_FILE:hyprworks-cli> --headless --no-watch --entry host.lua)

if(HYPRWORKS_BUILD_DBUS OR HYPRWORKS_BUILD_POLKIT)
    find_program(DBUS_RUN_SESSION_EXECUTABLE dbus-run-session REQUIRED)
endif()

foreach(feature IN ITEMS DBUS CONNECTIVITY SESSION)
    if(HYPRWORKS_BUILD_${feature})
        string(TOLOWER "${feature}" name)
        add_executable(hyprworks-${name}-core "${name}_core.cpp")
        target_link_libraries(hyprworks-${name}-core PRIVATE hyprworks PkgConfig::HYPRWORKS_libsystemd)
        add_test(NAME ${name}-core COMMAND "${DBUS_RUN_SESSION_EXECUTABLE}" -- $<TARGET_FILE:hyprworks-${name}-core>)
    endif()
endforeach()

if(HYPRWORKS_BUILD_DBUS)
    add_test(NAME dbus-service COMMAND "${DBUS_RUN_SESSION_EXECUTABLE}" --
        $<TARGET_FILE:hyprworks-cli> --headless --no-watch --entry dbus_service.lua)
    add_test(NAME job-reconnect COMMAND "${DBUS_RUN_SESSION_EXECUTABLE}" --
        sh "${CMAKE_CURRENT_SOURCE_DIR}/job.sh" $<TARGET_FILE:hyprworks-cli>)
endif()

if(HYPRWORKS_BUILD_POLKIT)
    add_executable(hyprworks-polkit-core polkit_core.cpp "${PROJECT_SOURCE_DIR}/src/native/polkit.cpp")
    target_link_libraries(hyprworks-polkit-core PRIVATE hyprworks-lua
        PkgConfig::HYPRWORKS_lua PkgConfig::HYPRWORKS_polkit-agent-1 PkgConfig::HYPRWORKS_libsystemd Threads::Threads)
    target_compile_definitions(hyprworks-polkit-core PRIVATE $<$<BOOL:${HYPRWORKS_BUILD_GUI}>:HYPRWORKS_HAS_GUI>)
    target_link_options(hyprworks-polkit-core PRIVATE
        -Wl,--wrap=polkit_agent_session_initiate -Wl,--wrap=polkit_agent_session_response -Wl,--wrap=polkit_agent_session_cancel)
    add_test(NAME polkit-core COMMAND "${DBUS_RUN_SESSION_EXECUTABLE}" -- $<TARGET_FILE:hyprworks-polkit-core>)
endif()

if(HYPRWORKS_BUILD_PORTAL)
    add_executable(hyprworks-printing-core printing_core.cpp)
    target_link_libraries(hyprworks-printing-core PRIVATE hyprworks-lua)
    add_test(NAME printing-core COMMAND hyprworks-printing-core)
    add_executable(hyprworks-pipewire-capture pipewire_capture.cpp)
    target_link_libraries(hyprworks-pipewire-capture PRIVATE hyprworks PkgConfig::HYPRWORKS_libpipewire-0.3)
endif()

if(HYPRWORKS_BUILD_GUI)
    add_executable(hyprworks-media-core media_core.cpp)
    target_link_libraries(hyprworks-media-core PRIVATE hyprworks-lua ${HYPRWORKS_LUA_LIBRARIES})
    target_compile_definitions(hyprworks-media-core PRIVATE $<$<BOOL:${HYPRWORKS_BUILD_RECORDING}>:HYPRWORKS_HAS_RECORDING>)
    add_test(NAME media-core COMMAND hyprworks-media-core)

    add_executable(hyprworks-gui-core gui_core.cpp
        "${PROJECT_BINARY_DIR}/xdg-shell-protocol.c"
        "${PROJECT_BINARY_DIR}/xdg-foreign-unstable-v2-protocol.c"
        "${PROJECT_BINARY_DIR}/xdg-activation-v1-protocol.c"
        "${PROJECT_BINARY_DIR}/ext-data-control-v1-protocol.c"
        "${PROJECT_BINARY_DIR}/xdg-dialog-v1-protocol.c")
    target_link_libraries(hyprworks-gui-core PRIVATE hyprworks-lua ${HYPRWORKS_LUA_LIBRARIES})
    target_include_directories(hyprworks-gui-core PRIVATE "${PROJECT_BINARY_DIR}")
    target_compile_definitions(hyprworks-gui-core PRIVATE HYPRWORKS_HAS_GUI)
    add_test(NAME gui-core COMMAND hyprworks-gui-core)
    add_test(NAME image-worker COMMAND hyprworks-gui-core --images)
endif()

get_directory_property(targets BUILDSYSTEM_TARGETS)
foreach(target IN LISTS targets)
    target_compile_options(${target} PRIVATE -UNDEBUG -Wall -Wextra -Wpedantic)
endforeach()
get_directory_property(checks TESTS)
set_tests_properties(${checks} PROPERTIES TIMEOUT 15 ENVIRONMENT "HYPRWORKS_CONFIG_DIR=${CMAKE_CURRENT_SOURCE_DIR}")
if(HYPRWORKS_BUILD_CONNECTIVITY)
    set_tests_properties(connectivity-core PROPERTIES TIMEOUT 20)
endif()
