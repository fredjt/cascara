# Cascara — a simple GTK4 music player for Linux

A small, dependency-light music player written in **C** (with a small C++
component for the tag readers).

- **UI:** GTK 4 (C API) with a dark theme (`ui.css`)
- **Playback:** GStreamer pipeline `filesrc → decodebin → audioconvert → volume → autoaudiosink`,
  so it plays anything your GStreamer plugins decode: MP3, OGG Vorbis, FLAC,
  WAV, M4A/AAC, Opus, …
- **Metadata:** built-in readers for ID3v2 (MP3), Vorbis comments (OGG/Opus) and
  FLAC/WAV duration — no extra tag libraries needed
- **Playlist:** add via dialog or by dragging files onto the window; remove,
  clear, double-click to play, auto-advance at end of track
- **Shortcuts:** `Space` play/pause · `N` next · `P` previous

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

## Notes / limitations

- Seeking works on most formats; live duration display appears once GStreamer
  has probed the stream (usually within a second).
- Volume is applied with the GStreamer `volume` element (software gain), which
  is fine for a simple player.
- This is intentionally minimal: no equalizer. Playlist persistence is
  supported: the playlist, current track and playback position are saved on
  close and restored (paused, at the saved position) on the next launch.

### Troubleshooting: crash when opening the file dialog

If clicking **Add files…** crashes the app with a segfault (and the backtrace
shows recursion between `ibus_im_context_set_client_widget` and
`gtk_im_multicontext_set_delegate`), your **IBus** version is too old for the
system GTK. This is an upstream IBus bug, not a Cascara bug — update IBus to a
recent release. As a workaround, you can also skip the input-method module
entirely by running the app with `GTK_IM_MODULE= cascara`.
