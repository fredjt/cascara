# Changelog

All notable changes to this project are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Added

- Scale & robustness pass (RELEASE_GOALS 0.4.0 §4): a generated fixture
  library (tests/make_fixture_library.py — seeded, ffmpeg base audio,
  scripted ID3v2.3 frames) plus a benchmark instrument (tests/bench_scale.cpp)
  measure cold-index time, warm-start time, search/sort latency and store
  size; a CI bench job records the [scale] numbers with every run. On the
  reference machine, 5000 tracks: cold index 0.32 s (15436 files/s against
  the ≥ 500 files/s target), warm start 9 ms against the < 2 s target,
  query latency 0.28 ms for group counts and 3.03 ms for a prefix listing
  (200-run averages), store 1.6 MiB per 5k entries.

- Corrupt-store resilience (RELEASE_GOALS 0.4.0 §4): a store the app
  refuses — random garbage or a file truncated mid-write — is quarantined
  under a timestamped library.db.corrupt-* name beside the original, a
  fresh store is built in its place, the launch toasts "Library store was
  unreadable — rebuilt it", and the registered folders replay from the
  registration mirror so the launch rescan re-indexes them. A refusal that
  is not the file's fault (an unwritable directory) still degrades to the
  library-less mode instead of failing, and a healthy launch never enters
  the path. tests/store_recovery_e2e.sh covers all three shapes against
  the real app, and CI runs it under the ASan/UBSan job.

- Live folder monitoring (RELEASE_GOALS 0.4.0 §1, stretch): registered
  folders are watched with one inotify monitor per directory of their
  tree, and any event arms a 400 ms debounce that queues the folder's
  ordinary background scan — so a track copied into a watched folder is
  indexed and shows up in the Library view within seconds, and a deleted
  one is flagged missing, with no manual rescan anywhere. Tree
  maintenance follows the events: new directories gain their monitors,
  vanished ones lose their subtree, and the registered folder vanishing
  retires the watch. Unregister and quit tear every watch down cleanly
  (deferred monitor teardown, LSan-clean), and a folder that cannot be
  watched degrades to manual rescans instead of failing.

- Play counts & last played (RELEASE_GOALS 0.4.0 §3): the library store
  now records how often and when each track played. The counting rule is
  the audible start — the first buffer through the pipeline's volume
  element while playing — so a gapless or crossfaded hand-over counts
  exactly once, while a prewarm build, a seek rebuffer and a
  session-restore load count nothing (a restored track counts when you
  press play, and a repeat-one replay counts as the fresh start it is).
  Rows carry a "Played 3× · last 2026-12-10" tooltip, refreshed in place
  as tracks play, and counts persist across restarts into every view.
  Smart playlists grow two rule fields with it: Genre — the field 0.3.0
  §1 explicitly deferred, with numeric ID3v1 TCON arriving resolved to
  names — and Play count as a numeric "is greater than" rule, so
  "Play count > 1" builds over live counts. last_played and date_added
  stay UI-only for now (epoch-day rule semantics noted for later).

### Changed

- Favorites migration (RELEASE_GOALS 0.4.0 §3): star is now a library
  store field — the permanent home of per-path state. favorites.kf is
  read once on the first 0.4.0 launch, its stars migrated into the
  store and the file retired (renamed to favorites.kf.migrated, so a
  later launch cannot re-migrate over stars you have since cleared);
  toggling a star writes the store from then on. The Favorites view,
  the row stars and the F key behave exactly as before, and a starred
  file that has since vanished keeps its star (bring the file back and
  the track returns). The 0.2.0 limitation is unchanged and restated
  here: starring is by path, so moving a file outside the app loses
  its star — metadata-based relinking remains out of scope.

## [0.3.0] - 2026-12-11

Cascara 0.3.0 is about owning your library's metadata — fix tags,
cover art and genres in the app instead of reaching for a second tool —
and it ships crossfade, the carry-over from 0.2.0.

### Added

- Crossfade (RELEASE_GOALS 0.3.0 §4): overlap the outgoing and incoming
  tracks by 0–10 s (default off; an "xfade" menu button beside the volume
  slider opens a popover with the seconds spin button — the spin's 142 px
  minimum width would otherwise clamp the restored window geometry).
  Linear gain ramp on the prewarmed next pipeline — pause freezes the
  fade, seeking unwinds it smoothly; suppressed on the last track with
  repeat off, disabled on repeat-one, skipped when the incoming track is
  too short to cover the window. Persisted in settings.
- Tag writing (RELEASE_GOALS 0.3.0 §1): Cascara can now write tags,
  not just read them — a new atomic writer behind a C ABI. ID3v2.3/.4
  frames are preserved byte-for-byte, and tag variants it cannot safely
  rewrite (v2.2, unsynchronisation, extended headers, compressed or
  encrypted frames) are refused rather than mangled; edits that fit the
  existing tag region never move the audio, and untagged MP3s get a
  synthesized v2.3 tag. Ogg (Vorbis/Opus) comment edits are surgical
  byte overwrites across the packet's page slices when size-neutral and
  a CRC-correct repack otherwise; FLAC rewrites the comment header with
  a block-table update. Coverage matches the reader exactly — MP3
  (ID3v2) and OGG/FLAC (Vorbis comments, incl. Opus); MP4/M4A/MKA, WAV,
  ID3v1 and APE are out of scope, and the editor stays disabled for
  files outside the written formats. Cross-checked against mutagen and
  ffprobe, and pinned by a 16-test round-trip/refusal suite.
- Genre field (RELEASE_GOALS 0.3.0 §1): readers now surface genre.
  ID3v2 TCON resolves through the extended ID3v1 genre table — bare,
  parenthesized, stacked-with-free-text and RX/CR single-letter forms,
  numeric references mapped to names exactly as mutagen and taglib do —
  while Vorbis GENRE passes through verbatim. The Edit Tags dialog
  (§2) is where genre becomes visible and editable.
- Edit Tags dialog (RELEASE_GOALS 0.3.0 §2): single-track and bulk editing
  of title, artist, album, album artist, track, disc, date, genre and
  comment over the §1 writers, with a review-first companion "Guess tags…"
  dialog that proposes artist/title/track parsed from filename patterns
  ("Artist - Title", "NN - Title", "NN - Artist - Title") for untagged
  tracks, per-row accept/reject, blanks-only fills, and no silent writes.
- Cover-art management in the Edit Tags dialog (RELEASE_GOALS 0.3.0 §2):
  the single-track view shows the embedded cover with "Set from file…"
  (embeds a chosen JPEG/PNG verbatim as ID3v2 APIC, Vorbis
  METADATA_BLOCK_PICTURE or a native FLAC PICTURE — no re-encode, warning
  above 10 MB) and "Remove cover"; both write atomically through the §1
  discipline, leave every other tag intact, refresh the now-playing tile,
  and export the artwork over MPRIS as `mpris:artUrl` (embedded art is
  mirrored verbatim into the user cache directory).
- Writer fuzz pass (RELEASE_GOALS 0.3.0 §3): the bounded fuzz job now
  pushes corpus mutants through the tag writers too — `meta_write_tags`
  with a random per-field change mix (untouched / delete / adversarial
  but legal values), and `meta_write_cover` set/remove with the image
  bytes themselves sometimes mutated, fuzzing the JPEG/PNG sniffer the
  FLAC picture structure depends on. The CTest smoke and the weekly /
  on-demand Fuzz workflow exercise the writers, not just the readers.
  First campaign: a clean 10-minute local pass (379,427 mutants × 8
  targets under ASan/UBSan/LSan) and a clean 5-minute CI pass (28,282
  mutants × 8 targets), zero findings —
  <https://github.com/fredjt/cascara/actions/runs/48735257681>.

### Fixed

- Smart-playlist editor on the real desktop: dropdown popups keep the
  app's dark chrome — the system theme's light popover surfaces had
  rendered the field/op lists light-on-light, and the inner
  scrolledwindow/viewport/listview surfaces needed darkening too; the
  dropdown models are now owned by the dropdown for their whole life
  (the extra reference from the segfault fix double-freed on dialog
  destroy, a GLib-GObject-CRITICAL on every save); the playlist header
  names the bound smart playlist while its live view filters instead of
  a bare "Playlist"; and re-saving a smart playlist no longer treats
  its own group as a name collision.

## [0.2.0] - 2026-12-09

### Added

- Smart playlists (RELEASE_GOALS 0.2.0 §1): saved rule sets evaluated
  live into a virtual playlist. Rules over title/artist/album/year/length/
  path with contains / equals / starts-with / greater-than (numeric on
  year and length), AND-combined; an edit dialog builds and renames them
  (name through the playlist-name normalizer, one row per rule with field
  and op dropdowns), and the picker shows each as a live row with a match
  count next to the pinned Favorites entry — binding one filters the view
  and adding tracks updates it on the spot. Persisted as "rules" groups in
  the playlists keyfile beside the named playlists; a missing or corrupt
  keyfile degrades to no smart entries rather than a crash. Verified
  end-to-end under a headless Xvfb session: dialog-built rules reached the
  keyfile, a CLI handoff grew the bound view from 0 to 6 rows while
  non-matching seeds never appeared, and a restart re-evaluated the saved
  rules to the same count.

- Metadata & parser fuzz pass (RELEASE_GOALS 0.2.0 §4): bounded fuzz
  coverage for the untrusted-input surfaces. `tests/fuzz_driver.c` mutates
  the committed testaudio corpus (bit flips, truncations, splices, line
  surgery, header-size corruption) and feeds the mutants to the metadata
  readers, the M3U parser and the favorites store in-process — deterministic
  per seed, and it records the exact mutant + target before every call, so a
  crashing run leaves a reproducible input behind. `tests/fuzz_config.sh`
  fuzzes the config/session keyfile loaders through the real binary (one
  malformed file per launch — settings/playlists/favorites/session — plus
  mutant media through `::open`). New `.github/workflows/fuzz.yml` runs both
  on demand (`workflow_dispatch`: minutes + seed inputs) and weekly (cron);
  CTest gains the driver as a smoke suite on every push. First campaign
  (6 seeds × 86k mutants under ASan/UBSan/LSan + 39 app-level launches):
  one real finding, fixed below; everything clean afterwards. First
  on-demand CI verification: clean 3-minute pass — 34,611 mutants × 5
  targets in 180.0 s, 39/39 config launches survived —
  <https://github.com/fredjt/cascara/actions/runs/48253238474>.

- i18n groundwork (RELEASE_GOALS 0.2.0 §7): every user-visible string now
  goes through `_()`/`N_()` (new `src/i18n.h`) and the `pot` build target
  regenerates `po/cascara.pot` (130 msgids collected from `po/POTFILES.in`;
  `--add-location=file` keeps regeneration diffs quiet). No translations
  ship yet. The default build keeps `_()` a compile-time identity — English
  output byte-identical with no gettext call at runtime (verified by a
  `strings` diff against the previous binary: only the two intentional
  refactors show — the m3u size-error pre-format, needed because a
  `G_GSIZE_FORMAT` concatenation inside a `_()` literal splits the msgid at
  extraction time, and the playlist-header separator split so " — " stays
  code-side punctuation). `-DCASCARA_ENABLE_NLS=ON` compiles the real path:
  `main()` binds the `cascara` domain at the install LOCALEDIR; proven
  headless with a throwaway de_AT catalog (overlay title translated, and
  the same build without the catalog — or the default build with a German
  locale — stays English). MPRIS PlaybackStatus/LoopStatus values are
  protocol literals and deliberately stay untranslated (noted in main.c).

- Shortcut help overlay (RELEASE_GOALS 0.2.0 §4): `Ctrl+?` opens a transient
  modal dialog listing every bound key — Playback and Library & view
  sections, plus the mouse/drag interactions worth knowing (double-click to
  play, row drag to reorder, file/.m3u drop, star button, seekbar scrub) —
  dismissed with `Esc` or its Close button. The key handler became
  table-driven in the same change: one `shortcuts[]` table is both what
  `on_key_pressed` dispatches through and what the dialog is generated
  from, so the documented accelerators cannot drift from the real bindings
  (mask semantics and first-match precedence preserved entry-for-entry from
  the switch it replaces).

- Track-change notifications (RELEASE_GOALS 0.2.0 §3): every point where
  playback actually starts a track — manual next/previous, double-click,
  first-play after add, end-of-stream auto-advance — now announces through
  `GNotification`: title = track (tag title, else the file stem), body =
  “artist — album”, app icon attached (best-effort: servers vary in what
  they do with it). Consecutive announcements replace each other instead of
  stacking in the notification centre. A new “Notify” control on the
  transport row toggles the feature (on by default) and persists with the
  other playback settings; turning it on mid-track acknowledges itself with
  one announce. Session restore is deliberately silent (it loads paused).
  New pure-GIO module `src/notify.c` with a CTest suite for the body
  assembly, plus a headless E2E (`tests/notify_e2e.sh`, wired into CI) that
  runs the app on a private session bus against a fake notification daemon
  and asserts startup / MPRIS Next / EOS each announce exactly once with
  the right title and body, that the toggle persists, and that a run seeded
  with the toggle off stays silent.

- Favorites (RELEASE_GOALS 0.2.0 §1): star tracks from the row star button
  or `F`; stars persist per path in `favorites.kf`, and a pinned,
  non-deletable “Favorites” entry at the top of the playlist picker shows
  the starred tracks live. Starring is by path, so moving a file outside
  the app loses its star.

- ReplayGain tag support (RELEASE_GOALS 0.2.0 §2): files carrying ReplayGain
  tags now normalize through the tag path instead of being ignored or
  runtime-analyzed. The readers gain the ID3v2 `RVA2` frame (both the
  `ReplayGain&track/album` and bare identification forms, master-channel
  entries, XMMS peak convention — the form GStreamer's id3demux and most
  players miss entirely), the shibby-style `TXXX:ReplayGain` frame and the
  `TXXX:replaygain_*` / Vorbis `REPLAYGAIN_*` keys. Track gain wins over
  album gain, RVA2 over TXXX; positive boosts are capped so the declared
  peak stays below 0 dBFS and get no boost at all without a peak tag — the
  rgvolume/rglimiter policy, probed and mirrored. The effective gain is
  baked into a dedicated `volume` element in the playback pipeline (and the
  gapless prewarm), so RVA2-tagged files normalize for the first time; the
  existing rgvolume path remains the fallback for untagged files, which are
  untouched. New CTest suite `test_replaygain` over eleven committed
  fixtures; verified by unit tests and a GStreamer pipeline probe
  (-6.004 / -9.008 / +0.084 dB against the configured values).

- M3U/M3U8 playlist import and export (RELEASE_GOALS 0.2.0 §1): dropping,
  opening, or passing a .m3u/.m3u8 file (drag-and-drop, the add dialog, the
  command line, or a single-instance handoff) parses it — `#EXTINF` titles
  and durations apply where the file has no tags of its own, `file://` URIs
  are decoded, relative paths resolve against the playlist directory, a
  leading UTF-8 BOM and CRLF line endings are tolerated, and Windows-style
  absolute paths are skipped with a warning. The Playlists picker gains
  "Export as M3U…", writing the current list as UTF-8 M3U8. New pure-GLib
  module `src/m3u.c` with a fourth CTest suite over a committed fixture and
  generated round-trip files.

- Wayland verification + geometry probe (RELEASE_GOALS 0.2.0 §3): a new
  `CASCARA_GEOM_PROBE=1` hook reports the window's initial allocation
  (`[geom] backend=… size=WxH pos=X,Y`) ~1.5 s after the first map and
  quits, letting CI prove size restoration from a seeded settings file. A
  new `wayland-smoke` CI job runs the app under a headless weston
  compositor (desktop-shell, fullscreen-shell fallback) and asserts the
  seeded 900x640 comes back, the settings-save path persists without X11,
  and the position stays compositor-controlled, with no unexpected GDK
  warnings; the `build` job gains the equivalent X11 probe step. Both jobs
  allowlist bare-session noise (portal, Vulkan, DRI3); the Wayland job
  skips with a warning when weston is not installable on the runner.

- Flatpak packaging (RELEASE_GOALS 0.2.0 §3): `flatpak/io.github.fredjt.cascara.json`
  builds the app against `org.gnome.Platform`/51 with the matching SDK.
  The Flatpak id is `io.github.fredjt.cascara` while the D-Bus identity is
  unchanged — `org.cascara.Player` (single instance) and
  `org.mpris.MediaPlayer2.cascara` (MPRIS) ride along as finish-args
  own-names, so playerctl and media keys keep working. Other finish-args:
  wayland socket with fallback-x11, ipc, dri, pulseaudio, and read access
  to xdg-music (the portal covers the rest of the filesystem); the
  notification server is a talk-name. The desktop entry is installed under
  the app-id name inside the bundle, and new AppStream metadata
  (`data/io.github.fredjt.cascara.metainfo.xml`, validated with
  appstream-util) ships in both the bundle and the .deb. The new `flatpak`
  CI job builds the bundle with flatpak-builder, uploads it as an artifact,
  then installs and smoke-tests it: the geometry probe proves a window maps
  inside the sandbox, and a PulseAudio null sink proves the bundle's
  decoders carry MP3/OGG/FLAC/WAV fixtures end to end. The release workflow
  attaches the bundle to tagged releases. Known limitation: the GNOME
  runtime ships no libav, so M4A/AAC/WMA do not play inside the bundle
  (the .deb keeps its libav recommendation).

### Changed

- The build links `gtk4` directly instead of `gtkmm-4.0`. The app has
  always spoken GTK4's C API (the C++ unit is `metadata.cpp` over glib
  only); gtkmm was a pkg-config proxy that put `libgtkmm-4.0` on the link
  line for nothing, and the Flatpak build (below) needs the plain module
  because the GNOME SDK ships GTK4 but not gtkmm. The .deb's generated
  `Depends` accordingly asks for `libgtk-4-1` rather than `libgtkmm-4.0-0`.

### Fixed

- `meta::duration_seconds`: a truncated "RIFF" + size stub (4–11 bytes) read
  the "WAVE" FourCC out of bounds — a heap-buffer-overflow found by the new
  fuzz driver on a mutant of a WAV fixture, the same untrusted-input shape
  as the MPRIS crash. The RIFF branch now requires the full 12-byte header
  before comparing; regression fixture `testaudio/trunc_riff.wav` plus a
  `test_wave` case pin the behaviour.

- MPRIS D-Bus interface: every method-call argument is now type-checked
  before extraction. `Properties.Set` carries its value inside a variant
  slot, which has no signature of its own, so a client sending the wrong
  inner type (e.g. an int32 where `Volume` expects a double) reached
  `g_variant_get` with a type mismatch and left the output argument
  uninitialized — garbage volume/shuffle state, and a segfault on
  `LoopStatus` (strcmp over an uninitialized pointer) that any
  session-bus client could trigger with one call. Malformed calls now
  get a clean `INVALID_ARGS` error. Covered by the CI step
  "MPRIS malformed-input regression" (`tests/mpris_raw_probe.c`).

- Window-geometry audit (RELEASE_GOALS 0.2.0 §3): the `GDK_WINDOWING_X11`
  include guards in main.c, player.c and playlist.c were dead — no gtk is
  included before them, so the macro was never defined there — and are
  removed; ui.c is the only X11 touchpoint (via cascara.h). Size
  restoration is confirmed backend-agnostic (build_window seeds
  `gtk_window_set_default_size` from the saved size on every backend, so
  Wayland sessions now provably get the remembered size back), and the
  position restore/drift-guard timers are no longer scheduled on non-X11
  backends, where position is compositor-controlled by design.

## [0.1.0] - 2026-12-08

Initial release of Cascara, a feature-rich GTK4 music player for Linux.

### Added

- Playlist management: add via dialog, recursive folder scan (natural
  filename order) or drag-and-drop onto the window; tracks already in the
  playlist are skipped and the skip is reported. Sortable columns
  (title/artist/album/length), live search and filter, group-by-album view,
  drag-to-reorder rows (or Ctrl+Shift+arrow on the selection), remove and
  clear, double-click to play, auto-advance at end of track.
- Named playlists: save, load and delete the current selection.
- Session persistence: playlist, current track and playback position are
  saved on close and restored on the next launch, paused exactly where you
  left off.
- Playback control: play/pause, next/previous, seekbar with confirmed
  "seeking…" feedback, repeat off/all/one, shuffle with a fair play-order
  queue, mute, and a volume slider whose level is remembered between
  sessions.
- Audio quality: optional per-track loudness normalization and prewarmed
  next-track transitions for gapless-leaning playback.
- Album art: embedded artwork is decoded and shown beside the now-playing
  info (ID3v2 APIC, Vorbis `METADATA_BLOCK_PICTURE`), with a rounded
  initial-letter tile as fallback.
- Built-in metadata readers for ID3v2 (MP3), Vorbis comments (OGG/Opus) and
  FLAC/WAV duration — no extra tag libraries, covered by the CTest suite
  (ID3v2.3/.4, Vorbis, FLAC and WAV fixtures).
- Desktop integration: MPRIS 2 media control (playerctl, media keys, desktop
  hubs), a validated `.desktop` entry claiming the audio MIME types, the
  `org.cascara.Player` application ID, and single-instance handoff of files
  opened from outside.
- Keyboard shortcuts: Space, N, P, R, S, M, L, G, `/` or Ctrl+F, Esc, plus
  the XF86 audio keys.
- Dark GTK4 theme (`ui.css`), non-modal error toasts, and window geometry
  persistence on X11.
- Packaging and CI: `debian/` debhelper packaging producing a `.deb`, CI
  jobs for build, tests and ASan/UBSan sanitizers, a `package` job that
  builds, installs and smoke-tests the `.deb` on every push, and this
  tag-driven release workflow that publishes the `.deb` to the GitHub
  Release.

### Fixed

- `Track` struct leaked on playlist remove (freed the strings but not the
  struct); the 250 ms UI tick survived window close, touching freed widgets
  (`Gtk-CRITICAL`, and a fatal `BadDrawable` on WM-less displays).
- `gtk_alert_dialog_new` called with a non-literal format string, which
  Debian/Ubuntu hardening flags reject (`-Werror=format-security`).
