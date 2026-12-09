cmake_minimum_required(VERSION 3.16)
project(cascara VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(GTKMM REQUIRED IMPORTED_TARGET gtkmm-4.0)
# GStreamer core is the only hard audio dependency: the pipeline is
# filesrc → decodebin → audioconvert → [rgvolume !] volume → autoaudiosink,
# and decodebin resolves decoders from whatever plugins are installed at
# *runtime*. Nothing here links libav, so the build works on minimal
# systems; the optional-plugin check below only warns.
pkg_check_modules(GSTREAMER REQUIRED IMPORTED_TARGET gstreamer-1.0)
# Direct Xlib calls for window geometry (RELEASE_GOALS §2); GTK4's own X11
# backend does not re-export libX11 on the link line.
pkg_check_modules(X11 IMPORTED_TARGET x11)
# metadata.cpp pulls in glib (GString helpers); the test harnesses link it too.
pkg_check_modules(GLIB2 REQUIRED IMPORTED_TARGET glib-2.0)
pkg_check_modules(GIO2 REQUIRED IMPORTED_TARGET gio-2.0)

# Optional runtime decoders (RELEASE_GOALS §6 "Optional dependencies"): the
# .desktop entry claims M4A/AAC/WMA, but decoding those needs a libav-based
# plugin (gstreamer1.0-libav on Debian/Ubuntu, gstreamer1-libav on Fedora).
# MP3/OGG/FLAC/WAV come from plugins-base/good and are unaffected. Probe
# with gst-inspect when it exists and warn — never fail — so a minimal
# system builds and runs with a visible note about the formats it lacks.
# The check reflects the *build* machine's plugins; on a desktop app that
# is the machine that runs it.
find_program(GST_INSPECT NAMES gst-inspect-1.0)
if(GST_INSPECT)
  set(CASCARA_MISSING_DECODERS "")
  foreach(_plugin avdec_aac avdec_wmav2)
    execute_process(COMMAND ${GST_INSPECT} ${_plugin}
                    RESULT_VARIABLE _probe OUTPUT_QUIET ERROR_QUIET)
    if(NOT _probe EQUAL 0)
      list(APPEND CASCARA_MISSING_DECODERS ${_plugin})
    endif()
  endforeach()
  if(CASCARA_MISSING_DECODERS)
    message(WARNING
      "Optional GStreamer libav decoders not found: ${CASCARA_MISSING_DECODERS}. "
      "M4A/AAC/WMA files will not play; MP3/OGG/FLAC/WAV are unaffected. "
      "Install gstreamer1.0-libav (Debian/Ubuntu) or gstreamer1-libav "
      "(Fedora) for full format support. The build continues without them.")
  endif()
else()
  message(STATUS "gst-inspect-1.0 not found; skipping optional-plugin check")
endif()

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
  src/m3u.c
  src/favorites.c
  src/notify.c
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
foreach(suite album cover wave replaygain)
  add_executable(test_${suite} testaudio/test_${suite}.cpp src/metadata.cpp)
  target_include_directories(test_${suite} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(test_${suite} PRIVATE PkgConfig::GLIB2)
  add_test(NAME metadata_${suite}
           WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
           COMMAND test_${suite})
endforeach()

# M3U import/export (RELEASE_GOALS 0.2.0 §1): pure-GLib module, standalone
# test over a committed fixture plus generated round-trip files.
add_executable(test_m3u testaudio/test_m3u.c src/m3u.c)
target_include_directories(test_m3u PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_m3u PRIVATE PkgConfig::GLIB2 PkgConfig::GIO2)
add_test(NAME m3u
         WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
         COMMAND test_m3u)

# Favorites store (RELEASE_GOALS 0.2.0 §1): pure-GLib/GIO module over
# favorites.kf; standalone CTest suite (the AppWin wiring in playlist.c is
# not part of this harness, exactly like m3u.c vs. its UI callers).
add_executable(test_favorites testaudio/test_favorites.c src/favorites.c)
target_include_directories(test_favorites PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_favorites PRIVATE PkgConfig::GLIB2 PkgConfig::GIO2)
add_test(NAME favorites
         WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
         COMMAND test_favorites)

# Track-change notifications (RELEASE_GOALS 0.2.0 §3): pure body assembly +
# send safety over GIO; the live session-bus path is covered by the CI
# notification E2E step (tests/notify_probe.c), like the MPRIS regression.
add_executable(test_notify testaudio/test_notify.c src/notify.c)
target_include_directories(test_notify PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_notify PRIVATE PkgConfig::GLIB2 PkgConfig::GIO2)
add_test(NAME notify
         WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
         COMMAND test_notify)
