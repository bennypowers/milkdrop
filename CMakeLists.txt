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

# GTK4 + libadwaita provide the window, the GL area, and the header bar.
pkg_check_modules(GTK4 REQUIRED gtk4)
pkg_check_modules(LIBADWAITA REQUIRED libadwaita-1)

# EGL is still needed: gloader.c resolves GL entry points through
# eglGetProcAddress before handing the resolver to projectM.
pkg_check_modules(EGL REQUIRED egl)

pkg_check_modules(PIPEWIRE REQUIRED libpipewire-0.3)

find_library(M_LIBRARY m)
find_library(DL_LIBRARY dl)
find_library(PTHREAD_LIBRARY pthread)

find_package(projectM4 REQUIRED CONFIG)

# ---------------------------------------------------------------------------
# Target
# ---------------------------------------------------------------------------

add_executable(milkdrop
    src/main.c
    src/gloader.c
    src/ring.c
    src/audio.c
    src/presets.c
    src/config.c
    src/util.c)

target_include_directories(milkdrop PRIVATE
    src)

target_include_directories(milkdrop SYSTEM PRIVATE
    ${GTK4_INCLUDE_DIRS}
    ${LIBADWAITA_INCLUDE_DIRS}
    ${EGL_INCLUDE_DIRS}
    ${PIPEWIRE_INCLUDE_DIRS})

target_link_libraries(milkdrop PRIVATE
    libprojectM::projectM
    ${GTK4_LIBRARIES}
    ${LIBADWAITA_LIBRARIES}
    ${EGL_LIBRARIES}
    ${PIPEWIRE_LIBRARIES}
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

# Desktop entry + app icon, both named after the application id. The icon
# SVG is generated separately; this rule is wired up now so packaging picks
# it up as soon as the file lands.
install(FILES dev.bennypowers.Milkdrop.desktop
        DESTINATION "${CMAKE_INSTALL_DATADIR}/applications")
install(FILES dev.bennypowers.Milkdrop.svg
        DESTINATION "${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps")