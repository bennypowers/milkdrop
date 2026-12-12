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
# Options
# ---------------------------------------------------------------------------

option(MILKDROP_BUILD_APP "Build the milkdrop application (needs GTK4, libadwaita, EGL, PipeWire, projectM4)" ON)
option(MILKDROP_TESTS "Build the unit test suite" ON)

# Comma-separated sanitizer list applied to every target, e.g.
# "address,undefined" or "thread". Empty disables.
set(MILKDROP_SANITIZERS "" CACHE STRING "Sanitizers to enable, e.g. 'address,undefined' or 'thread'")

if(MILKDROP_SANITIZERS)
    string(REPLACE "," ";" _milkdrop_san_list "${MILKDROP_SANITIZERS}")
    set(_milkdrop_san_flags "")
    foreach(_san IN LISTS _milkdrop_san_list)
        list(APPEND _milkdrop_san_flags "-fsanitize=${_san}"
             "-fno-omit-frame-pointer" "-fno-optimize-sibling-calls" "-g")
    endforeach()
    message(STATUS "milkdrop: sanitizers enabled: ${MILKDROP_SANITIZERS}")
    add_compile_options(${_milkdrop_san_flags})
    add_link_options(${_milkdrop_san_flags})
endif()

# ---------------------------------------------------------------------------
# Core library: the parts with no GTK/GL/PipeWire dependencies, shared by the
# application and the unit tests.
# ---------------------------------------------------------------------------

add_library(milkdrop_core OBJECT
    src/util.c
    src/config.c
    src/presets.c
    src/ring.c)

target_include_directories(milkdrop_core PUBLIC src)

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------

if(MILKDROP_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# ---------------------------------------------------------------------------
# Application
# ---------------------------------------------------------------------------

if(MILKDROP_BUILD_APP)
    find_package(PkgConfig REQUIRED)

    # GTK4 + libadwaita provide the window, the GL area, and the header bar.
    pkg_check_modules(GTK4 REQUIRED gtk4)
    pkg_check_modules(LIBADWAITA REQUIRED libadwaita-1)

    # EGL is still needed: gloader.c resolves GL entry points through
    # eglGetProcAddress before handing the resolver to projectM.
    pkg_check_modules(EGL REQUIRED egl)

    pkg_check_modules(PIPEWIRE REQUIRED libpipewire-0.3)

    # Thumbnail PNG writing (pulled in by GTK anyway, but link it
    # explicitly since we call gdk_pixbuf_* directly).
    pkg_check_modules(GDK_PIXBUF REQUIRED gdk-pixbuf-2.0)

    # glib-compile-resources for the embedded heart icons.
    find_program(GLIB_COMPILE_RESOURCES NAMES glib-compile-resources REQUIRED)

    set(GRESOURCE_XML "${CMAKE_CURRENT_SOURCE_DIR}/data/milkdrop.gresource.xml")
    set(GRESOURCE_C "${CMAKE_CURRENT_BINARY_DIR}/milkdrop.gresource.c")
    add_custom_command(
        OUTPUT "${GRESOURCE_C}"
        COMMAND "${GLIB_COMPILE_RESOURCES}"
                --generate-source
                --sourcedir=${CMAKE_CURRENT_SOURCE_DIR}/data
                --target=${GRESOURCE_C}
                ${GRESOURCE_XML}
        DEPENDS "${GRESOURCE_XML}"
                "${CMAKE_CURRENT_SOURCE_DIR}/data/icons/heart-filled-symbolic.svg"
                "${CMAKE_CURRENT_SOURCE_DIR}/data/icons/heart-outline-symbolic.svg"
                "${CMAKE_CURRENT_SOURCE_DIR}/data/icons/ATTRIBUTION.md"
        VERBATIM)

    find_library(M_LIBRARY m)
    find_library(DL_LIBRARY dl)
    find_library(PTHREAD_LIBRARY pthread)

    find_package(projectM4 REQUIRED CONFIG)

    add_executable(milkdrop
        src/main.c
        src/gloader.c
        src/audio.c
        src/thumbnails.c
        "${GRESOURCE_C}"
        $<TARGET_OBJECTS:milkdrop_core>)

    target_include_directories(milkdrop PRIVATE
        src)

    target_include_directories(milkdrop SYSTEM PRIVATE
        ${GTK4_INCLUDE_DIRS}
        ${LIBADWAITA_INCLUDE_DIRS}
        ${EGL_INCLUDE_DIRS}
        ${PIPEWIRE_INCLUDE_DIRS}
        ${GDK_PIXBUF_INCLUDE_DIRS})

    target_link_libraries(milkdrop PRIVATE
        libprojectM::projectM
        ${GTK4_LIBRARIES}
        ${LIBADWAITA_LIBRARIES}
        ${EGL_LIBRARIES}
        ${PIPEWIRE_LIBRARIES}
        ${GDK_PIXBUF_LIBRARIES}
        ${M_LIBRARY}
        ${DL_LIBRARY}
        ${PTHREAD_LIBRARY})

    target_compile_options(milkdrop PRIVATE
        -Wall -Wextra -Wshadow -Wpointer-arith -Wstrict-prototypes
        -Wmissing-prototypes)

    target_compile_definitions(milkdrop PRIVATE
        APP_VERSION="${PROJECT_VERSION}")

    # -----------------------------------------------------------------------
    # Install
    # -----------------------------------------------------------------------

    include(GNUInstallDirs)
    install(TARGETS milkdrop RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")

    # Desktop entry + app icon, both named after the application id.
    install(FILES dev.bennypowers.Milkdrop.desktop
            DESTINATION "${CMAKE_INSTALL_DATADIR}/applications")
    install(FILES dev.bennypowers.Milkdrop.svg
            DESTINATION "${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps")
endif()