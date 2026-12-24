cmake_minimum_required(VERSION 3.16)
project(cascara VERSION 0.3.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(PkgConfig REQUIRED)
# The app speaks GTK4's C API directly (src/*.c are C; metadata.cpp is C++
# over glib only). gtkmm-4.0 was a pkg-config proxy for gtk4 that also put
# libgtkmm-4.0 on the link line for nothing; the plain gtk4 module is what
# the Flatpak build needs too (the GNOME SDK ships GTK4 but not gtkmm).
pkg_check_modules(GTK4 REQUIRED IMPORTED_TARGET gtk4)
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
# Persistent library store (RELEASE_GOALS 0.4.0 §1 "Track index store"):
# SQLite — the first dependency beyond GTK/GStreamer/GLib. Native builds and
# the .deb get libsqlite3-dev from debian/control and the CI install steps;
# the Flatpak side is verified by the CI flatpak job against org.gnome.Sdk
# 51 (0.4.0 scope note: if the SDK lacks sqlite3, a small sqlite module goes
# into the manifest).
pkg_check_modules(SQLITE3 REQUIRED IMPORTED_TARGET sqlite3)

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
  src/smart.c
  src/notify.c
  src/nameguess.c
  src/crossfade.c
  src/library.c
  src/libmon.c
  src/browser.c
  src/metadata.cpp
  src/tagwrite.cpp
  ${CMAKE_CURRENT_BINARY_DIR}/cascara_resources.c
)

target_link_libraries(cascara PRIVATE
  PkgConfig::GTK4
  PkgConfig::GSTREAMER
  PkgConfig::SQLITE3
)
if(X11_FOUND)
  target_link_libraries(cascara PRIVATE PkgConfig::X11)
  # ui.c compiles the Xlib geometry path only with libX11 present; without
  # it the position code falls back to inert stubs (Wayland-like) so a SDK
  # without libx11-dev — the Flatpak case — still links.
  target_compile_definitions(cascara PRIVATE CASCARA_HAVE_X11)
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
# AppStream metadata (Flatpak, RELEASE_GOALS 0.2.0 §3): installed for both
# the .deb and the bundle; the id matches the Flatpak app-id.
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/data/io.github.fredjt.cascara.metainfo.xml
        DESTINATION ${CMAKE_INSTALL_DATADIR}/metainfo)

# Dev convenience only: installs the testaudio fixtures into the bundle.
# Off by default so released bundles stay lean. The CI flatpak smoke plays
# from the xdg-music bind and asserts it (the runner is given a
# user-dirs.dirs so the bind lands), so the bundle does not need to carry
# fixtures.
option(CASCARA_INSTALL_TEST_FIXTURES
       "Install the testaudio fixtures into the bundle (CI smoke use)" OFF)
if(CASCARA_INSTALL_TEST_FIXTURES)
  install(FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/testaudio/alb_v23.mp3
    ${CMAKE_CURRENT_SOURCE_DIR}/testaudio/alb_ogg.ogg
    ${CMAKE_CURRENT_SOURCE_DIR}/testaudio/alb_flac.flac
    ${CMAKE_CURRENT_SOURCE_DIR}/testaudio/alpha.wav
    DESTINATION ${CMAKE_INSTALL_DATADIR}/cascara/test-fixtures)
endif()

# i18n groundwork (RELEASE_GOALS 0.2.0 §7): user-visible strings go through
# _()/N_() (src/i18n.h); the `pot` target regenerates the message template
# from po/POTFILES.in (`cmake --build <dir> --target pot`). No catalogs ship
# this release: ENABLE_NLS stays off, so _() is the identity and English is
# byte-identical with no gettext call at runtime. A translation build flips
# CASCARA_ENABLE_NLS; main() then binds the "cascara" domain at
# CASCARA_LOCALEDIR (with no installed catalog, dgettext still returns the
# msgid — English again).
option(CASCARA_ENABLE_NLS
       "Compile in gettext translation support (needs po/ catalogs to do anything)"
       OFF)
if(CASCARA_ENABLE_NLS)
  target_compile_definitions(cascara PRIVATE ENABLE_NLS)
endif()
target_compile_definitions(cascara PRIVATE
  CASCARA_LOCALEDIR="${CMAKE_INSTALL_FULL_LOCALEDIR}")

find_program(XGETTEXT NAMES xgettext)
if(XGETTEXT)
  add_custom_target(pot
    COMMAND ${XGETTEXT}
            --language=C --from-code=UTF-8
            --package-name=cascara
            --package-version=${PROJECT_VERSION}
            --copyright-holder="Trent Tanchin"
            --msgid-bugs-address=https://github.com/fredjt/cascara/issues
            --keyword=_ --keyword=N_
            --add-location=file
            --sort-by-file --no-git
            --files-from=po/POTFILES.in
            --output=po/cascara.pot
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    VERBATIM
    COMMENT "Regenerating po/cascara.pot")
else()
  message(STATUS "xgettext not found: the pot target is unavailable")
endif()

# Unit tests (RELEASE_GOALS §5 "Test suite"): the metadata readers are plain
# C++ over the fixtures in testaudio/ (ID3v2.3/.4, Vorbis comments, FLAC,
# WAV duration and the 0.3.0 genre field). Each harness prints PASS/FAIL per assertion and exits with
# its failure count, which is what CTest gates on. Harnesses address fixtures
# relative to the repo root, hence the working directory.
enable_testing()
foreach(suite album cover genre wave replaygain)
  add_executable(test_${suite} testaudio/test_${suite}.cpp src/metadata.cpp)
  target_include_directories(test_${suite} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(test_${suite} PRIVATE PkgConfig::GLIB2)
  add_test(NAME metadata_${suite}
           WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
           COMMAND test_${suite})
endforeach()

# Tag writer (RELEASE_GOALS 0.3.0 §1): links the reader AND writer modules;
# exercises meta_write_tags on fixture copies — round-trips through
# meta_read_tags, byte-level preservation of unknown frames / blocks /
# pictures, refusal of exotic or corrupt tags, and the atomic-write failure
# paths (read-only directory, mode preservation, no temp litter).
add_executable(test_tagwrite testaudio/test_tagwrite.cpp src/metadata.cpp
                src/tagwrite.cpp)
target_include_directories(test_tagwrite PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_tagwrite PRIVATE PkgConfig::GLIB2)
add_test(NAME metadata_tagwrite
         WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
         COMMAND test_tagwrite)

# Cover-art write (RELEASE_GOALS 0.3.0 §2 "Cover-art management"):
# meta_write_cover() set/remove on fixture copies — verbatim byte
# round-trips per format (ID3v2.3/.4, Vorbis, Opus, FLAC), picture-set
# replacement, text-tag and unknown-frame preservation, the as-is
# set->remove->set DoD round-trip, refusals of non-JPEG/PNG input, and the
# atomic-write failure paths (read-only directory, no temp litter).
add_executable(test_coverwrite testaudio/test_coverwrite.cpp src/metadata.cpp
                src/tagwrite.cpp)
target_include_directories(test_coverwrite PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_coverwrite PRIVATE PkgConfig::GLIB2)
add_test(NAME cover_write
         WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
         COMMAND test_coverwrite)

# Filename guessing (RELEASE_GOALS 0.3.0 §2 "Filename guessing
# (review-first)"): the pure pattern parser and the blanks-only rule over
# nameguess.c, plus the approve path's round-trip through the §1 writers on
# fixture copies — a rejected row's file is verified byte-identical, and no
# suggestion ever overwrites a field the file already carries. The C harness
# links the C++ writer modules exactly like test_fuzz links the reader.
add_executable(test_nameguess testaudio/test_nameguess.c src/nameguess.c
                src/metadata.cpp src/tagwrite.cpp)
target_include_directories(test_nameguess PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_nameguess PRIVATE PkgConfig::GLIB2)
add_test(NAME filename_guess
         WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
         COMMAND test_nameguess)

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
# not part of this harness, exactly like m3u.c vs. its UI callers). The
# 0.4.0 §3 migration links src/library.c into the suite: the kf module now
# borrows library.h's write API for favorites_migrate().
add_executable(test_favorites testaudio/test_favorites.c src/favorites.c
                                         src/library.c)
target_include_directories(test_favorites PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_favorites PRIVATE PkgConfig::GLIB2 PkgConfig::GIO2
                                              PkgConfig::SQLITE3)
add_test(NAME favorites
         WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
         COMMAND test_favorites)

# Library store (RELEASE_GOALS 0.4.0 §1 "Track index store"): the pure
# GLib + SQLite module — full-field round-trips, state preservation across
# re-upserts, prefix and browse-aggregation queries, corrupt/future-store
# refusals, the forked mid-write kills (uncommitted transactions never land;
# committed data always survives), and the 10k-entry insert+query benchmark
# the DoD asks to have measured (--bench mode, own CTest entry).
add_executable(test_library testaudio/test_library.c src/library.c)
target_include_directories(test_library PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_library PRIVATE PkgConfig::GLIB2 PkgConfig::SQLITE3)
add_test(NAME library
         WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
         COMMAND test_library)
add_test(NAME library_bench
         WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
         COMMAND test_library --bench)
set_tests_properties(library_bench PROPERTIES TIMEOUT 300)

# Library browser aggregation (RELEASE_GOALS 0.4.0 §2 "Library browser"):
# the pure Artists/Albums/Genres/Years tree, its match predicate and the
# node playback order — checked against fixture rows and a seeded store.
add_executable(test_browser testaudio/test_browser.c src/browser.c src/library.c)
target_include_directories(test_browser PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_browser PRIVATE PkgConfig::GLIB2 PkgConfig::SQLITE3)
add_test(NAME browser
         WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
         COMMAND test_browser)

# Live folder monitoring (RELEASE_GOALS 0.4.0 §1 "Live folder monitoring"):
# the watch tree, the debounced change callback, tree maintenance and
# teardown. inotify is the point, so the suite is loop-driven over fixture
# directories rather than pure logic — real GFileMonitors, real events.
add_executable(test_libmon testaudio/test_libmon.c src/libmon.c)
target_include_directories(test_libmon PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_libmon PRIVATE PkgConfig::GLIB2 PkgConfig::GIO2)
add_test(NAME libmon
         WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
         COMMAND test_libmon)
set_tests_properties(libmon PROPERTIES TIMEOUT 60)

# Scale & robustness pass (RELEASE_GOALS 0.4.0 §4): the measurement
# instrument — cold-index / warm-start / query-latency / store-size over the
# generated fixture library (tests/make_fixture_library.py). Not a ctest
# gate: the CI bench job runs it with a 5k fixture and the numbers are
# recorded with the commit, so a slow machine still produces honest
# numbers instead of a red suite.
add_executable(test_scale tests/bench_scale.cpp src/library.c src/metadata.cpp)
target_include_directories(test_scale PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_scale PRIVATE PkgConfig::GLIB2 PkgConfig::GIO2
                                            PkgConfig::SQLITE3)

# Library store CLI (RELEASE_GOALS 0.4.0 §1 "Folder registration"):
# register/unregister/list/dump/count a store from the command line.
# tests/library_e2e.sh seeds and inspects the store around real app runs
# with it; it doubles as a debugging aid for a user's library.db.
add_executable(library_tool tests/library_tool.c src/library.c)
target_include_directories(library_tool PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(library_tool PRIVATE PkgConfig::GLIB2 PkgConfig::SQLITE3)

# Crossfade rules (RELEASE_GOALS 0.3.0 §4): pure decision logic, no GTK/GStreamer.
add_executable(test_crossfade testaudio/test_crossfade.c src/crossfade.c)
target_include_directories(test_crossfade PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_crossfade PRIVATE PkgConfig::GLIB2)
add_test(NAME crossfade
         WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
         COMMAND test_crossfade)

add_executable(test_smart testaudio/test_smart.c src/smart.c)
target_include_directories(test_smart PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
# cascara.h (home of Track) pulls gtk/gtk.h and gst/gst.h, so the suite
# needs those include dirs even though it never opens a window or a pipeline.
target_link_libraries(test_smart PRIVATE PkgConfig::GLIB2 PkgConfig::GIO2
                      PkgConfig::GTK4 PkgConfig::GSTREAMER)
add_test(NAME smart
         WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
         COMMAND test_smart)

# Genre rules over the reader's mapping (RELEASE_GOALS 0.4.0 §3 DoD: "genre
# rule matches the 0.3.0 reader's mapping (numeric ID3v1 TCON resolved to
# names)"): the seam between metadata.cpp and smart.c — the genre fixtures
# read through the real reader, Tracks built the ingest way, genre (and a
# play_count AND) rules evaluated over them. Same link line as test_smart:
# cascara.h needs the GTK/GStreamer include dirs, the reader needs glib.
add_executable(test_genrerule testaudio/test_genrerule.c src/smart.c
                src/metadata.cpp)
target_include_directories(test_genrerule PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_genrerule PRIVATE PkgConfig::GLIB2 PkgConfig::GIO2
                      PkgConfig::GTK4 PkgConfig::GSTREAMER)
add_test(NAME genre_rule
         WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
         COMMAND test_genrerule)

# Metadata & parser fuzz pass (RELEASE_GOALS 0.2.0 §4) extended with the
# writer pass (0.3.0 §3): in-process mutation fuzzer over the pure parser
# modules — metadata.cpp through its C ABI, m3u.c and favorites.c — plus
# the tag writers (tagwrite.cpp: meta_write_tags/meta_write_cover over the
# same mutants, into a scratch copy), the untrusted-input surfaces
# reachable without GTK. Under the sanitizers build any memory error
# aborts, and the driver records the exact mutant + target before every
# call ($FUZZ_TMP/fuzz_last.txt + fuzz_slot.bin), so a crashing run leaves
# a reproducible input behind. The config/session loaders behind
# playlist.c are fuzzed through the real binary by tests/fuzz_config.sh;
# the Fuzz workflow (workflow_dispatch + weekly cron) runs both with a
# minutes budget. CTest gets the same binary as a smoke suite: a small
# iteration count, seconds long, catching regressions on every push.
# src/library.c rides along because favorites.c's §3 migration writes
# through the store API (the fuzz driver itself only exercises the kf half).
add_executable(test_fuzz tests/fuzz_driver.c src/metadata.cpp src/m3u.c
                                              src/favorites.c src/library.c
                                              src/tagwrite.cpp)
target_include_directories(test_fuzz PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_fuzz PRIVATE PkgConfig::GLIB2 PkgConfig::GIO2
                                              PkgConfig::SQLITE3)
add_test(NAME fuzz
         WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
         COMMAND test_fuzz 60)

# Track-change notifications (RELEASE_GOALS 0.2.0 §3): pure body assembly +
# send safety over GIO; the live session-bus path is covered by the CI
# notification E2E step (tests/notify_probe.c), like the MPRIS regression.
add_executable(test_notify testaudio/test_notify.c src/notify.c)
target_include_directories(test_notify PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_notify PRIVATE PkgConfig::GLIB2 PkgConfig::GIO2)
add_test(NAME notify
         WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
         COMMAND test_notify)
