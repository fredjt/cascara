cmake_minimum_required(VERSION 3.16)
project(cascara VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(GTKMM REQUIRED IMPORTED_TARGET gtkmm-4.0)
pkg_check_modules(GSTREAMER REQUIRED IMPORTED_TARGET gstreamer-1.0)
# Direct Xlib calls for window geometry (RELEASE_GOALS §2); GTK4's own X11
# backend does not re-export libX11 on the link line.
pkg_check_modules(X11 IMPORTED_TARGET x11)
# metadata.cpp pulls in glib (GString helpers); the test harnesses link it too.
pkg_check_modules(GLIB2 REQUIRED IMPORTED_TARGET glib-2.0)

# App icon set (RELEASE_GOALS §2): compiled into the binary as a GResource so
# the icon resolves from the executable itself, dev build or installed.
find_program(GLIB_COMPILE_RESOURCES NAMES glib-compile-resources REQUIRED)
file(GLOB_RECURSE CASCARA_ICONS ${CMAKE_CURRENT_SOURCE_DIR}/data/icons/hicolor/*/apps/*.png)
add_custom_command(
  OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/cascara_resources.c
  COMMAND ${GLIB_COMPILE_RESOURCES}
          --target=${CMAKE_CURRENT_BINARY_DIR}/cascara_resources.c
          --generate-source
          --sourcedir=${CMAKE_CURRENT_SOURCE_DIR}/data
          ${CMAKE_CURRENT_SOURCE_DIR}/data/cascara.gresource.xml
  DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/data/cascara.gresource.xml ${CASCARA_ICONS}
  VERBATIM)

add_executable(cascara
  src/main.c
  src/player.c
  src/playlist.c
  src/ui.c
  src/mpris.c
  src/metadata.cpp
  ${CMAKE_CURRENT_BINARY_DIR}/cascara_resources.c
)

target_link_libraries(cascara PRIVATE
  PkgConfig::GTKMM
  PkgConfig::GSTREAMER
)
if(X11_FOUND)
  target_link_libraries(cascara PRIVATE PkgConfig::X11)
endif()
target_include_directories(cascara PRIVATE src)

# Ship the stylesheet next to the binary.
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/ui.css ${CMAKE_CURRENT_BINARY_DIR}/ui.css COPYONLY)

# Desktop integration (RELEASE_GOALS §4): the .desktop entry claims the audio
# MIME types so "Open With" offers Cascara, and its StartupWMClass matches the
# GApplication ID so the window groups correctly in the taskbar.
include(GNUInstallDirs)
install(TARGETS cascara RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/data/org.cascara.Player.desktop
        DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/data/icons/hicolor
        DESTINATION ${CMAKE_INSTALL_DATADIR}/icons)

# Unit tests (RELEASE_GOALS §5 "Test suite"): the metadata readers are plain
# C++ over the fixtures in testaudio/ (ID3v2.3/.4, Vorbis comments, FLAC and
# WAV duration). Each harness prints PASS/FAIL per assertion and exits with
# its failure count, which is what CTest gates on. Harnesses address fixtures
# relative to the repo root, hence the working directory.
enable_testing()
foreach(suite album cover wave)
  add_executable(test_${suite} testaudio/test_${suite}.cpp src/metadata.cpp)
  target_include_directories(test_${suite} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(test_${suite} PRIVATE PkgConfig::GLIB2)
  add_test(NAME metadata_${suite}
           WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
           COMMAND test_${suite})
endforeach()
