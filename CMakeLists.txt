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

add_executable(cascara
  src/main.c
  src/mpris.c
  src/metadata.cpp
)

target_link_libraries(cascara PRIVATE
  PkgConfig::GTKMM
  PkgConfig::GSTREAMER
)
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
