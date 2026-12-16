cmake_minimum_required(VERSION 3.27)

project(omarchy-hyprland-ambient
  DESCRIPTION "Tells Omarchy Ambient where its live background can be seen"
  VERSION 0.1.3
  LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 23)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# Built as ambient.so (no lib prefix). Omarchy loads it from the fixed path
# /usr/lib/omarchy-hyprland-ambient/ambient.so.
add_library(ambient SHARED main.cpp)
set_target_properties(ambient PROPERTIES PREFIX "")
# Hyprland exposes inline globals through its headers, so whole-library hidden
# visibility breaks the host API. -fno-gnu-unique lets the library unload.
target_compile_options(ambient PRIVATE -fno-gnu-unique -Wall -Wextra)
target_link_options(ambient PRIVATE -Wl,--as-needed)

find_package(PkgConfig REQUIRED)
pkg_check_modules(deps REQUIRED IMPORTED_TARGET
  hyprland
  libdrm
  libinput
  libudev
  pixman-1
  wayland-server
  xkbcommon
)
target_link_libraries(ambient PRIVATE PkgConfig::deps)

# The Hyprland commit the plugin is built against, installed beside it.
# Ambient compares it with the running Hyprland before loading the plugin, so
# a session started before a Hyprland upgrade never tries the new build.
# hyprland.pc names its include root "prefix".
pkg_get_variable(HYPRLAND_INCLUDEDIR hyprland prefix)
file(STRINGS "${HYPRLAND_INCLUDEDIR}/hyprland/src/version.h" HYPRLAND_COMMIT_LINE REGEX "GIT_COMMIT_HASH")
string(REGEX MATCH "[0-9a-f]+\"$" HYPRLAND_COMMIT "${HYPRLAND_COMMIT_LINE}")
string(REPLACE "\"" "" HYPRLAND_COMMIT "${HYPRLAND_COMMIT}")
if(NOT HYPRLAND_COMMIT)
  message(FATAL_ERROR "Could not read the Hyprland commit from version.h")
endif()
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/hyprland-commit" "${HYPRLAND_COMMIT}\n")

install(TARGETS ambient LIBRARY DESTINATION lib/omarchy-hyprland-ambient)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/hyprland-commit" DESTINATION lib/omarchy-hyprland-ambient)
