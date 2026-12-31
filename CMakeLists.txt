cmake_minimum_required(VERSION 4.5)
project(hyprworks VERSION 2.0.1 LANGUAGES C CXX)

set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
add_compile_options(-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion)
set(CMAKE_INSTALL_LIBEXECDIR "lib/hyprworks" CACHE STRING "Private helper directory")
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
find_package(Cups 2.4 REQUIRED)
pkg_check_modules(HYPRWORKS_NATIVE REQUIRED IMPORTED_TARGET
    libarchive gdk-pixbuf-2.0
    json-c>=0.19 libsystemd>=262 wayland-client>=1.26.0
    gio-unix-2.0>=2.90.1 libsecret-1>=0.21.8 libpulse>=17.0 polkit-agent-1>=128 pam>=1.7.1 gpg-error)
pkg_check_modules(HYPRWORKS_LUA REQUIRED IMPORTED_TARGET
    lua>=5.5.1 wayland-client>=1.26.0 xkbcommon>=1.13.2
    cairo pangocairo libpng librsvg-2.0 libturbojpeg>=3.0 libwebp atspi-2
    libpipewire-0.3>=1.4 libeis-1.0>=1.4 gio-unix-2.0>=2.90.1
    json-c>=0.19 libsystemd>=262)
pkg_check_modules(RECORDING REQUIRED IMPORTED_TARGET
    lua>=5.5.1 cairo libpulse libavcodec libavformat libavutil libswscale)
pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-unix-2.0>=2.90.1)
pkg_check_modules(WAYLAND REQUIRED IMPORTED_TARGET wayland-client)
pkg_check_modules(WAYLAND_SCANNER REQUIRED wayland-scanner>=1.26.0)
pkg_check_modules(WAYLAND_PROTOCOLS REQUIRED wayland-protocols>=1.50)
pkg_get_variable(WAYLAND_SCANNER_EXECUTABLE wayland-scanner wayland_scanner)
pkg_get_variable(WAYLAND_PROTOCOLS_DIR wayland-protocols pkgdatadir)

function(generate_protocol protocol)
    get_filename_component(name "${protocol}" NAME_WE)
    add_custom_command(OUTPUT "${name}-client.h" "${name}-protocol.c"
        COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" client-header "${protocol}" "${name}-client.h"
        COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" private-code "${protocol}" "${name}-protocol.c"
        DEPENDS "${protocol}" VERBATIM)
endfunction()

generate_protocol("${CMAKE_CURRENT_SOURCE_DIR}/protocols/hyprland-global-shortcuts-v1.xml")
add_library(hyprworks SHARED
    src/native/hyprland/windows.cpp src/native/applications.cpp
    src/native/system.cpp src/native/gsettings.cpp src/native/printers.cpp src/native/monitor.cpp
    src/native/archive.cpp src/native/thumbnail.cpp
    src/native/hyprland/workspaces.cpp src/native/hyprland/protocol.cpp src/native/hyprland/shortcuts.cpp
    src/native/host.cpp src/native/files.cpp src/native/filesystem.cpp src/native/operation.cpp
    src/native/launch.cpp src/native/dbus.cpp src/native/dbusmenu.cpp src/native/mime.cpp
    src/native/audio.cpp src/native/connectivity.cpp src/native/keyring.cpp src/native/authentication.cpp src/native/desktop.cpp src/native/mpris.cpp
    src/native/notifications.cpp src/native/polkit.cpp src/native/pinentry.cpp src/native/logind.cpp src/native/storage.cpp
    src/native/power_profiles.cpp src/native/brightness.cpp src/native/tray.cpp src/native/upower.cpp
    "${CMAKE_CURRENT_BINARY_DIR}/hyprland-global-shortcuts-v1-protocol.c")
add_library(hyprworks::hyprworks ALIAS hyprworks)
target_compile_features(hyprworks PUBLIC cxx_std_23)
target_include_directories(hyprworks PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
    PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(hyprworks PRIVATE PkgConfig::HYPRWORKS_NATIVE Threads::Threads ${CMAKE_DL_LIBS})
file(RELATIVE_PATH HYPRWORKS_HELPER_FROM_LIBRARY "${CMAKE_INSTALL_FULL_LIBDIR}" "${CMAKE_INSTALL_FULL_LIBEXECDIR}")
file(RELATIVE_PATH HYPRWORKS_LIBRARY_FROM_HELPER "${CMAKE_INSTALL_FULL_LIBEXECDIR}" "${CMAKE_INSTALL_FULL_LIBDIR}")
set(HYPRWORKS_BUILD_ROOT "${CMAKE_CURRENT_BINARY_DIR}/runtime/$<CONFIG>")
target_compile_definitions(hyprworks PRIVATE
    HYPRWORKS_VERSION="${PROJECT_VERSION}"
    HYPRWORKS_HELPER_FROM_LIBRARY="${HYPRWORKS_HELPER_FROM_LIBRARY}")

add_executable(hyprworks-launch src/native/launch_helper.cpp)
target_include_directories(hyprworks-launch PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(hyprworks-launch PRIVATE PkgConfig::GIO)

add_executable(hyprworks-print src/native/printing_helper.cpp)
target_link_libraries(hyprworks-print PRIVATE Cups::Cups)
add_dependencies(hyprworks hyprworks-launch hyprworks-print)
set_target_properties(hyprworks-launch hyprworks-print PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${HYPRWORKS_BUILD_ROOT}${CMAKE_INSTALL_FULL_LIBEXECDIR}")

set(GUI_PROTOCOLS
    "${WAYLAND_PROTOCOLS_DIR}/stable/xdg-shell/xdg-shell.xml"
    "${WAYLAND_PROTOCOLS_DIR}/unstable/xdg-foreign/xdg-foreign-unstable-v2.xml"
    "${WAYLAND_PROTOCOLS_DIR}/staging/xdg-activation/xdg-activation-v1.xml"
    "${WAYLAND_PROTOCOLS_DIR}/staging/xdg-dialog/xdg-dialog-v1.xml"
    "${WAYLAND_PROTOCOLS_DIR}/unstable/xdg-output/xdg-output-unstable-v1.xml"
    "${WAYLAND_PROTOCOLS_DIR}/stable/viewporter/viewporter.xml"
    "${WAYLAND_PROTOCOLS_DIR}/staging/fractional-scale/fractional-scale-v1.xml"
    "${WAYLAND_PROTOCOLS_DIR}/staging/cursor-shape/cursor-shape-v1.xml"
    "${WAYLAND_PROTOCOLS_DIR}/stable/tablet/tablet-v2.xml"
    "${WAYLAND_PROTOCOLS_DIR}/unstable/text-input/text-input-unstable-v3.xml"
    "${WAYLAND_PROTOCOLS_DIR}/staging/ext-data-control/ext-data-control-v1.xml"
    "${WAYLAND_PROTOCOLS_DIR}/staging/ext-foreign-toplevel-list/ext-foreign-toplevel-list-v1.xml"
    "${WAYLAND_PROTOCOLS_DIR}/staging/ext-image-capture-source/ext-image-capture-source-v1.xml"
    "${WAYLAND_PROTOCOLS_DIR}/staging/ext-image-copy-capture/ext-image-copy-capture-v1.xml"
    "${WAYLAND_PROTOCOLS_DIR}/staging/ext-workspace/ext-workspace-v1.xml"
    "${WAYLAND_PROTOCOLS_DIR}/staging/ext-session-lock/ext-session-lock-v1.xml"
    "${WAYLAND_PROTOCOLS_DIR}/staging/ext-idle-notify/ext-idle-notify-v1.xml"
    "${WAYLAND_PROTOCOLS_DIR}/unstable/idle-inhibit/idle-inhibit-unstable-v1.xml"
    "${CMAKE_CURRENT_SOURCE_DIR}/protocols/wlr-output-power-management-unstable-v1.xml"
    "${CMAKE_CURRENT_SOURCE_DIR}/protocols/wlr-output-management-unstable-v1.xml"
    "${CMAKE_CURRENT_SOURCE_DIR}/protocols/virtual-keyboard-unstable-v1.xml"
    "${CMAKE_CURRENT_SOURCE_DIR}/protocols/wlr-virtual-pointer-unstable-v1.xml"
    "${CMAKE_CURRENT_SOURCE_DIR}/protocols/hyprland-workspace-image-capture-source-v1.xml"
    "${CMAKE_CURRENT_SOURCE_DIR}/protocols/wlr-layer-shell-unstable-v1.xml"
    "${CMAKE_CURRENT_SOURCE_DIR}/protocols/hyprland-focus-grab-v1.xml"
    "${CMAKE_CURRENT_SOURCE_DIR}/protocols/hyprland-input-capture-v1.xml")
foreach(protocol IN LISTS GUI_PROTOCOLS)
    get_filename_component(name "${protocol}" NAME_WE)
    generate_protocol("${protocol}")
    list(APPEND GUI_PROTOCOL_SOURCES "${CMAKE_CURRENT_BINARY_DIR}/${name}-protocol.c")
endforeach()
add_executable(hyprworks-clipboard src/clipboard.cpp "${CMAKE_CURRENT_BINARY_DIR}/ext-data-control-v1-protocol.c")
target_include_directories(hyprworks-clipboard PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(hyprworks-clipboard PRIVATE PkgConfig::WAYLAND)

add_library(hyprworks-record MODULE src/gui/record.cpp src/gui/record_audio.cpp)
target_link_libraries(hyprworks-record PRIVATE hyprworks::hyprworks PkgConfig::RECORDING Threads::Threads)
set_target_properties(hyprworks-record PROPERTIES
    PREFIX "" OUTPUT_NAME "hyprworks-record-${PROJECT_VERSION}"
    LIBRARY_OUTPUT_DIRECTORY "${HYPRWORKS_BUILD_ROOT}${CMAKE_INSTALL_FULL_LIBEXECDIR}"
    INSTALL_RPATH "$ORIGIN/${HYPRWORKS_LIBRARY_FROM_HELPER}")

add_library(hyprworks-lua SHARED
    src/lua/hyprland/commands.cpp src/lua/system.cpp src/lua/gsettings.cpp
    src/lua/operation.cpp src/lua/filesystem.cpp
    src/runtime/invocation.cpp src/runtime/signals.cpp src/runtime/event_loop.cpp src/lua/host.cpp src/lua/hyprland/workspaces.cpp src/lua/hyprland/shortcuts.cpp
    src/lua/audio.cpp src/lua/connectivity.cpp src/lua/keyring.cpp src/lua/dbus.cpp src/lua/desktop.cpp src/lua/mpris.cpp
    src/lua/notifications.cpp src/lua/polkit.cpp src/lua/pinentry.cpp src/lua/logind.cpp src/lua/storage.cpp
    src/lua/power_profiles.cpp src/lua/brightness.cpp src/lua/tray.cpp src/lua/upower.cpp
    src/gui/gui.cpp src/gui/surface.cpp src/gui/session_lock.cpp src/gui/idle.cpp src/gui/displays.cpp src/gui/input.cpp src/gui/render.cpp src/gui/images.cpp
    src/gui/icons.cpp src/gui/windows.cpp src/gui/media.cpp src/gui/image_lua.cpp
    src/gui/portal.cpp src/gui/portal_lua.cpp src/gui/portal_dialog.cpp src/gui/portal_stream.cpp
    src/gui/portal_clipboard.cpp src/gui/portal_remote.cpp src/gui/printing.cpp src/gui/screenshots.cpp src/gui/accessibility.cpp
    ${GUI_PROTOCOL_SOURCES})
add_library(hyprworks::lua ALIAS hyprworks-lua)
add_dependencies(hyprworks-lua hyprworks-record)
target_link_libraries(hyprworks-lua PUBLIC hyprworks::hyprworks
    PRIVATE PkgConfig::HYPRWORKS_LUA Threads::Threads ${CMAKE_DL_LIBS})
target_compile_definitions(hyprworks-lua PRIVATE HYPRWORKS_VERSION="${PROJECT_VERSION}")
target_include_directories(hyprworks-lua PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
set_target_properties(hyprworks-lua PROPERTIES EXPORT_NAME lua INSTALL_RPATH "$ORIGIN")
foreach(target IN ITEMS hyprworks hyprworks-lua)
    set_target_properties(${target} PROPERTIES VERSION ${PROJECT_VERSION} SOVERSION ${PROJECT_VERSION}
        LIBRARY_OUTPUT_DIRECTORY "${HYPRWORKS_BUILD_ROOT}${CMAKE_INSTALL_FULL_LIBDIR}")
endforeach()

add_executable(hyprworks-cli src/runner.cpp)
target_link_libraries(hyprworks-cli PRIVATE hyprworks::lua)
target_compile_definitions(hyprworks-cli PRIVATE HYPRWORKS_VERSION="${PROJECT_VERSION}")
file(RELATIVE_PATH HYPRWORKS_LIBRARY_FROM_BINARY "${CMAKE_INSTALL_FULL_BINDIR}" "${CMAKE_INSTALL_FULL_LIBDIR}")
set_target_properties(hyprworks-cli PROPERTIES OUTPUT_NAME hyprworks INSTALL_RPATH "$ORIGIN/${HYPRWORKS_LIBRARY_FROM_BINARY}")

install(TARGETS hyprworks hyprworks-lua EXPORT hyprworks-targets
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}")
install(TARGETS hyprworks-cli hyprworks-clipboard RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
install(TARGETS hyprworks-launch hyprworks-print RUNTIME DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}")
install(TARGETS hyprworks-record LIBRARY DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}")
install(FILES share/hyprworks.portal DESTINATION "${CMAKE_INSTALL_DATADIR}/xdg-desktop-portal/portals")
install(FILES share/hyprworks.pam DESTINATION "${CMAKE_INSTALL_SYSCONFDIR}/pam.d" RENAME hyprworks)
install(DIRECTORY include/hyprworks DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
install(FILES LICENSE DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/hyprworks")
install(DIRECTORY protocols/ DESTINATION "${CMAKE_INSTALL_DATADIR}/hyprworks/protocols")
install(FILES README.md API.md DESTINATION "${CMAKE_INSTALL_DOCDIR}")
install(EXPORT hyprworks-targets NAMESPACE hyprworks:: DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/hyprworks")
configure_package_config_file(cmake/hyprworksConfig.cmake.in "${CMAKE_CURRENT_BINARY_DIR}/hyprworksConfig.cmake"
    INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/hyprworks")
write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/hyprworksConfigVersion.cmake"
    VERSION ${PROJECT_VERSION} COMPATIBILITY ExactVersion)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/hyprworksConfig.cmake" "${CMAKE_CURRENT_BINARY_DIR}/hyprworksConfigVersion.cmake"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/hyprworks")
