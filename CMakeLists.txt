cmake_minimum_required(VERSION 3.21 FATAL_ERROR)

project(milkdrop
        LANGUAGES C
        VERSION 0.1.0)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED YES)
set(CMAKE_C_EXTENSIONS NO)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

set(CMAKE_VISIBILITY_INLINES_HIDDEN YES)
set(CMAKE_C_VISIBILITY_PRESET hidden)

# ---------------------------------------------------------------------------
# Dependencies
# ---------------------------------------------------------------------------

find_package(PkgConfig REQUIRED)

pkg_check_modules(WAYLAND_CLIENT REQUIRED wayland-client)
pkg_check_modules(WAYLAND_PROTOCOLS REQUIRED wayland-protocols)
pkg_check_modules(EGL REQUIRED egl)
# wayland-egl provides wl_egl_window, the bridge between a wl_surface and an
# EGL window surface.
pkg_check_modules(WAYLAND_EGL REQUIRED wayland-egl)
pkg_check_modules(PIPEWIRE REQUIRED libpipewire-0.3)
# xkbcommon supplies the keysym constants used for keyboard handling. Only
# the header is needed; no keymap translation happens at runtime.
pkg_check_modules(XKBCOMMON REQUIRED xkbcommon)

find_library(M_LIBRARY m)
find_library(DL_LIBRARY dl)
find_library(PTHREAD_LIBRARY pthread)

find_package(projectM4 REQUIRED CONFIG)

# ---------------------------------------------------------------------------
# Wayland protocol code generation
# ---------------------------------------------------------------------------

# wayland-protocols ships its XML under pkgdatadir, not under a prefix-relative
# path, so query the variable directly rather than guessing.
execute_process(
    COMMAND pkg-config --variable=pkgdatadir wayland-protocols
    OUTPUT_VARIABLE WAYLAND_PROTOCOLS_DATA_DIR
    OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE PKGCONF_RESULT)

if(NOT PKGCONF_RESULT EQUAL 0 OR NOT WAYLAND_PROTOCOLS_DATA_DIR)
    message(FATAL_ERROR "could not determine the wayland-protocols data directory")
endif()

message(STATUS "wayland-protocols data: ${WAYLAND_PROTOCOLS_DATA_DIR}")

set(PROTOCOLS_DIR "${WAYLAND_PROTOCOLS_DATA_DIR}" CACHE PATH "Location of the installed wayland-protocols data")

set(STABLE_DIR "${PROTOCOLS_DIR}/stable")
set(STAGING_DIR "${PROTOCOLS_DIR}/staging")
set(UNSTABLE_DIR "${PROTOCOLS_DIR}/unstable")

find_program(WAYLAND_SCANNER_EXECUTABLE wayland-scanner REQUIRED)

set(GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${GENERATED_DIR}")

# xdg-shell and viewporter are stable; the rest are staging/unstable.
set(WL_PROTOCOL_SOURCES
    "${STABLE_DIR}/xdg-shell/xdg-shell.xml"
    "${STABLE_DIR}/viewporter/viewporter.xml"
    "${STAGING_DIR}/fractional-scale/fractional-scale-v1.xml"
    "${UNSTABLE_DIR}/xdg-decoration/xdg-decoration-unstable-v1.xml"
    "${UNSTABLE_DIR}/idle-inhibit/idle-inhibit-unstable-v1.xml")

set(WL_CLIENT_HEADERS "")
set(WL_PRIVATE_HEADERS "")
set(WL_CODE_SOURCES "")

foreach(xml_file IN LISTS WL_PROTOCOL_SOURCES)
    get_filename_component(xml_name "${xml_file}" NAME_WE)

    set(header "${GENERATED_DIR}/${xml_name}-client-protocol.h")
    set(code   "${GENERATED_DIR}/${xml_name}-protocol.c")

    add_custom_command(
        OUTPUT "${header}"
        COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" client-header "${xml_file}" "${header}"
        DEPENDS "${xml_file}"
        COMMENT "wayland-scanner client-header ${xml_name}")

    add_custom_command(
        OUTPUT "${code}"
        COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" private-code "${xml_file}" "${code}"
        DEPENDS "${xml_file}"
        COMMENT "wayland-scanner private-code ${xml_name}")

    list(APPEND WL_CLIENT_HEADERS "${header}")
    list(APPEND WL_CODE_SOURCES "${code}")
endforeach()

# ---------------------------------------------------------------------------
# Target
# ---------------------------------------------------------------------------

add_executable(milkdrop
    src/main.c
    src/gloader.c
    src/egl_window.c
    src/ring.c
    src/audio.c
    src/presets.c
    src/config.c
    src/util.c
    ${WL_CLIENT_HEADERS}
    ${WL_CODE_SOURCES})

target_include_directories(milkdrop PRIVATE
    src
    "${GENERATED_DIR}")

target_include_directories(milkdrop SYSTEM PRIVATE
    ${WAYLAND_CLIENT_INCLUDE_DIRS}
    ${WAYLAND_EGL_INCLUDE_DIRS}
    ${EGL_INCLUDE_DIRS}
    ${PIPEWIRE_INCLUDE_DIRS}
    ${XKBCOMMON_INCLUDE_DIRS})

target_link_libraries(milkdrop PRIVATE
    libprojectM::projectM
    ${WAYLAND_CLIENT_LIBRARIES}
    ${WAYLAND_EGL_LIBRARIES}
    ${EGL_LIBRARIES}
    ${PIPEWIRE_LIBRARIES}
    ${XKBCOMMON_LIBRARIES}
    ${M_LIBRARY}
    ${DL_LIBRARY}
    ${PTHREAD_LIBRARY})

target_compile_options(milkdrop PRIVATE
    -Wall -Wextra -Wshadow -Wpointer-arith -Wstrict-prototypes
    -Wmissing-prototypes)

# ---------------------------------------------------------------------------
# Install
# ---------------------------------------------------------------------------

include(GNUInstallDirs)
install(TARGETS milkdrop RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")