# Cascara — a feature-rich GTK4 music player for Linux

A full-featured music player for Linux written in **C** (with a C++ component
for the tag readers): sortable playlists with live search, album grouping and
named playlists (save / load / rename / delete with a picker),
embedded cover art, gapless-leaning transitions, loudness normalization and
full session restore — built on a lean GTK 4 + GStreamer base.

## Features

- **Playlist:** add via dialog, whole folders (recursive scan, added in
  natural filename order) or by dragging files onto the window — tracks
  already in the playlist are skipped and the skip is reported, so adding the
  same rip twice never doubles a row; sortable
  columns (title / artist / album / length), live search & filter over title,
  artist and album, a group-by-album view, drag-to-reorder rows (or
  Ctrl+Shift+↑/↓ on the selection), remove, clear, double-click to
  play, auto-advance at end of track
- **Session persistence:** the playlist, current track and playback position
  are saved on close and restored on the next launch — paused, exactly where
  you left off
- **Desktop integration:** MPRIS 2 media control (playerctl, media keys
  beyond the window, desktop hubs), a validated `.desktop` entry claiming the
  audio MIME types, and the real `org.cascara.Player` application ID
- **Playback control:** play/pause, next/previous, seekbar with confirmed
  "seeking…" feedback, repeat off/all/one, shuffle with a fair play-order
  queue, mute, and a volume slider whose level is remembered between sessions
- **Album art:** embedded artwork is decoded and shown beside the now-playing
  info (ID3v2 APIC, Vorbis `METADATA_BLOCK_PICTURE`), with a rounded
  initial-letter tile as fallback
- **Audio quality:** optional per-track loudness normalization and prewarmed
  next-track transitions for gapless-leaning playback
- **Metadata:** built-in readers for ID3v2 (MP3), Vorbis comments (OGG/Opus)
  and FLAC/WAV duration — no extra tag libraries needed; the Edit Tags dialog
  writes those formats back (single track or bulk selection), and
  "Guess tags…" proposes artist/title/track parsed from filename patterns in
  a review dialog — blanks-only, per-row accept/reject, nothing written
  silently
- **Playback engine:** GStreamer pipeline
  `filesrc → decodebin → audioconvert → [rgvolume !] volume → autoaudiosink`,
  so it plays anything your GStreamer plugins decode: MP3, OGG Vorbis, FLAC,
  WAV, M4A/AAC, Opus, …
- **UI:** GTK 4 (C API) with a dark theme (`ui.css`)
- **Shortcuts:** `Space` play/pause · `N` next · `P` previous · `R` repeat ·
  `S` shuffle · `M` mute · `L` loudness normalization · `G` group by album ·
  `F` star · `/` or `Ctrl+F` search · `Esc` clear the filter · `Ctrl+?`
  shortcut help · media keys (XF86 Audio*)
- **Translation-ready:** every user-visible string goes through gettext
  (`_()`); translators can start from `po/cascara.pot` without touching
  code — no catalogs ship yet (see [Translation](#translation))

## Layout

```
├── CMakeLists.txt
├── ui.css              # dark theme, copied next to the binary
└── src/
    ├── main.c          # UI + playback engine (GTK 4, GStreamer)
    ├── metadata.cpp    # ID3v2 / Vorbis comment / FLAC / WAV readers (C++)
    └── metadata.hpp
```

## Build

### Dependencies

| Package (Debian/Ubuntu) | Package (Fedora) |
|---|---|
| `cmake gcc g++ pkg-config` | `cmake gcc-c++ pkgconf-pkg-config` |
| `libgtk-4-dev` (GTK **4.10+**) | `gtk4-devel` (GTK **4.10+**) |
| `libgstreamer1.0-dev` | `gstreamer1-devel` |
| `gstreamer1.0-plugins-base good bad` | `gstreamer1-plugins-{base,good,bad}` |

Optional at runtime: `gstreamer1.0-libav` (Fedora: `gstreamer1-libav`) adds
M4A/AAC/WMA decoding — `decodebin` picks it up when installed, the build
never links it, and the CMake configure step warns when it is missing. The
`.deb` carries it as a `Recommends`.

### Build & run

```sh
cmake -B build
cmake --build build -j
./build/cascara
```

The stylesheet `ui.css` is copied next to the binary and loaded at startup.

### Tests & fuzzing

```sh
ctest --test-dir build --output-on-failure   # metadata, m3u, favorites, notifications, fuzz smoke
```

The fuzz suite (`tests/fuzz_driver.c`) mutates the committed `testaudio/`
corpus and feeds the mutants to the metadata readers, the M3U parser and the
favorites store in-process; `tests/fuzz_config.sh` fuzzes the config/session
keyfile loaders through the real binary. Longer, budgeted runs live in the
Fuzz CI workflow (`.github/workflows/fuzz.yml`, also weekly via cron):

```sh
FUZZ_SECONDS=600 ./build/test_fuzz 500   # in-process parser fuzz, time-budgeted
bash tests/fuzz_config.sh                # app-level config/session fuzz
```

Both are meant to run under ASan/UBSan; on a crash they leave the exact
mutant behind (`$FUZZ_TMP/fuzz_slot.bin` + `fuzz_last.txt` pointer) for a
reproducible bug report.

### Translation

User-visible strings go through `_()` (see `src/i18n.h`) and are collected
into the message template:

```sh
cmake --build build --target pot   # regenerate po/cascara.pot
```

No translations ship yet. To contribute one, copy `po/cascara.pot` to
`po/<language>.po`, translate the `msgstr`s, and open a PR — no code change
needed. `-DCASCARA_ENABLE_NLS=ON` compiles in the real gettext path
(`main()` binds the `cascara` domain at the install LOCALEDIR); with no
catalog installed the UI stays English. The default build (option off) keeps
`_()` a compile-time identity: byte-identical English, no runtime cost.

### Package a .deb

The `debian/` directory carries standard debhelper packaging (cmake
buildsystem), so any Debian-based machine can produce an installable
package:

```sh
sudo apt-get install devscripts debhelper fakeroot cmake ninja-build \
  libgtk-4-dev libgstreamer1.0-dev libglib2.0-dev libx11-dev
dpkg-buildpackage -us -uc -b     # .deb lands in the parent directory
sudo apt-get install ../cascara_*_amd64.deb
```

The CI `package` job runs the same build on every push and uploads the
`.deb` (plus its `.changes`/`.buildinfo`) as the `cascara-deb` artifact,
then installs it and smoke-runs it headless, so the published artifact is
always tested, not just built. Runtime dependencies come from
`dh_shlibdeps` against the linked libraries; the GStreamer decoder plugins
are declared explicitly, with `gstreamer1.0-libav` a Recommend so minimal
systems can still install.

Pushing a `v*` tag runs `.github/workflows/release.yml`: it checks the tag
against the CMake and debian versions, rebuilds, re-runs the test suite,
rebuilds the `.deb`, and publishes it to a GitHub Release whose notes are
extracted from `CHANGELOG.md`.

## Code style

The app is split into small C translation units around one shared header,
`src/cascara.h`, which holds the shared types (`AppWin`, `Track`, `RowRef`,
the sort/group enums), the shared file-scope variables and every
prototype a module needs from another:

| file | responsibility |
| --- | --- |
| `src/main.c` | application wiring: activation, single-instance open, media keys, close/save |
| `src/player.c` | the GStreamer pipeline, gapless prewarm, seek accuracy |
| `src/playlist.c` | the track list, grouping, sorting, drag order, sessions, named playlists |
| `src/ui.c` | widget construction, playlist rows, cover art, geometry, dialogs, CSS |
| `src/mpris.c` | the MPRIS 2 D-Bus export |
| `src/metadata.cpp` | the C++ tag readers behind the C ABI in `src/meta_c.h` |

Conventions worth keeping:

- A function is `static` unless another translation unit calls it; cross-module
  functions lose the `static` and gain a prototype in `cascara.h`.
- File-scope state is owned by exactly one module; other modules see it
  through an `extern` declaration in `cascara.h`, never a second definition.
- Every allocation pair stays together: `g_free`/`g_object_unref`/`g_clear_*`
  on one side, the matching `g_*_new`/`g_strdup` on the other, with a comment
  at the site that says who owns what (the memory-audit goal, §5).
- Comments explain *why*, not *what*: measured behaviour, bug history and
  goal references (`RELEASE_GOALS §n`) are welcome; restating the code is not.
- Keep the build warning-free at `-Wall -Wextra`; the CI sanitizers job
  (§5) is the gate for memory regressions.

## Notes

- Seeking works on most formats; live duration display appears once GStreamer
  has probed the stream (usually within a second).
- Volume is applied with the GStreamer `volume` element (software gain); the
  chosen level is restored on the next launch.

## License

MIT — see [LICENSE](LICENSE).

## Roadmap

- MPRIS / desktop media-portal integration so `playerctl`, media hubs and
  out-of-window media keys on Wayland can drive Cascara
- Desktop entry and MIME associations ("Open With"), plus single-instance
  file opening
- Friendly surfacing of playback errors
- Packaging (`.deb` / `.rpm` / Flatpak) and release automation

### Troubleshooting: crash when opening the file dialog

If clicking **Add files…** crashes the app with a segfault (and the backtrace
shows recursion between `ibus_im_context_set_client_widget` and
`gtk_im_multicontext_set_delegate`), your **IBus** version is too old for the
system GTK. This is an upstream IBus bug, not a Cascara bug — update IBus to a
recent release. As a workaround, you can also skip the input-method module
entirely by running the app with `GTK_IM_MODULE= cascara`.
