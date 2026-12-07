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
  and FLAC/WAV duration — no extra tag libraries needed
- **Playback engine:** GStreamer pipeline
  `filesrc → decodebin → audioconvert → [rgvolume !] volume → autoaudiosink`,
  so it plays anything your GStreamer plugins decode: MP3, OGG Vorbis, FLAC,
  WAV, M4A/AAC, Opus, …
- **UI:** GTK 4 (C API) with a dark theme (`ui.css`)
- **Shortcuts:** `Space` play/pause · `N` next · `P` previous · `R` repeat ·
  `S` shuffle · `M` mute · `L` loudness normalization · `G` group by album ·
  `/` or `Ctrl+F` search · `Esc` clear the filter · media keys (XF86 Audio*)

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
| `gstreamer1.0-plugins-base good bad gstreamer1.0-libav` | `gstreamer1-plugins-{base,good,bad} gstreamer1-libav` |

### Build & run

```sh
cmake -B build
cmake --build build -j
./build/cascara
```

The stylesheet `ui.css` is copied next to the binary and loaded at startup.

## Notes

- Seeking works on most formats; live duration display appears once GStreamer
  has probed the stream (usually within a second).
- Volume is applied with the GStreamer `volume` element (software gain); the
  chosen level is restored on the next launch.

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
