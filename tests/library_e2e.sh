#!/bin/bash
# Library folder-registration E2E (RELEASE_GOALS 0.4.0 §1).
#
# Drives the real app on a private session bus against an isolated XDG
# home, with build/library_tool seeding and inspecting the store, and
# asserts the §1 "Folder registration" definition of done:
#   run 1 (folder registered in the store, no session files yet): a
#     CLI-opened file lands in the store even though its folder is not
#     registered, and the launch rescan indexes the registered folder's
#     files — three fixtures in the store.
#   run 2 (restart; session.ini/playlists.ini removed first; one new
#     file added under the registered folder): the launch rescan picks
#     the new file up with no session involvement — four tracks, and the
#     registration list round-tripped through both restarts.
#   run 3 (unregister): the folder's tracks leave the store while the
#     loose track stays, the config files stay byte-identical and the
#     audio stays on disk (playlists are path lists by design — they
#     keep their rows and stay playable); the app then still comes up
#     and re-indexes a CLI-opened file from the unregistered folder.
#   run 4 (incremental scan): re-register the folder; a seed run puts
#     two of its files in the store, then one file is deleted, one is
#     overwritten with different tags and 1000 new files appear. The
#     next launch's background scan flags the vanished file missing
#     (the row stays), refreshes the changed one's metadata, indexes
#     the new ones — and a D-Bus Peer.Ping answered while the scan
#     runs shows the main loop stayed responsive (§1 "Incremental
#     scan": scans run in the background, UI stays responsive).
#   run 5 (library view, §2): an isolated home with three fixture
#     tracks. 5A indexes them; then one file is deleted and a probe
#     launch (CASCARA_LIBVIEW_PROBE) waits for the scan to flag it,
#     binds the Library view and asserts it lists all three rows with
#     one missing — and that attempting the flagged row toasts and
#     skips to a present file instead of failing hard. 5C restores the
#     file: the flag clears and the view lists three undimmed rows.
#   run 6 (library browser, §2): four ffmpeg-generated fixtures put one
#     album title, "Album One", under two artists. Probe launches
#     (CASCARA_BROWSER_PROBE, node via CASCARA_BROWSER_ARTIST/ALBUM)
#     build the tree and bind nodes: the Alpha node lists its two tracks
#     in disc/track order and plays the first; the Beta node lists
#     exactly its own track under the same title; a third file joining
#     the folder is picked up by the restart rescan and the node
#     refreshes (counts and rows). Skipped without ffmpeg.
#   run 7 (favorites migration, §3): a pre-0.4.0 favorites.kf — two
#     present stars plus one vanished path — migrates into the store on
#     the first launch (the vanished path keeps its star as a missing
#     stub), the kf is retired, an un-star on a later launch reaches the
#     store and is NOT undone by a re-read kf, and the Favorites view
#     lists exactly the migrated stars. Probe launches
#     (CASCARA_FAV_PROBE=show|toggle, the path via
#     CASCARA_FAV_TOGGLE_PATH) assert on the [fav] lines.
#   run 8 (live folder monitoring, §1): an isolated home with one seed
#     track registered. A probe launch (CASCARA_MON_PROBE, source via
#     CASCARA_MON_SRC) waits for the launch scan, copies the source into
#     the registered folder with no manual rescan anywhere, and waits for
#     the watch-triggered debounced scan to index it — and for the bound
#     Library view to show the row — then deletes the file and waits for
#     the next debounced scan to flag it missing. The [mon] lines and the
#     store carry the eight asserts.
# Needs Xvfb + dbus-run-session, like tests/notify_e2e.sh. Audio does
# not need to flow (nothing waits for EOS), but runs 1 and 3b start
# playback with the opened files: on a card-less runner set
# CASCARA_E2E_PULSE=1 and install pulseaudio (the notify/crossfade E2Es
# do the same).
#
# Usage: tests/library_e2e.sh   (from the repo root; builds nothing)
set -u
cd "$(dirname "$0")/.." || exit 1

TOOL=build/library_tool
if [ ! -x build/cascara ] || [ ! -x "$TOOL" ]; then
  echo "build/cascara or build/library_tool missing — run cmake --build build first"
  exit 1
fi
if ! command -v gdbus >/dev/null 2>&1; then
  echo "gdbus missing (libglib2.0-bin?)"
  exit 1
fi

# A display to put the window on; reuse an existing DISPLAY, else :97.
if [ -z "${DISPLAY:-}" ]; then
  Xvfb :97 -screen 0 1024x768x24 >/dev/null 2>&1 &
  XVFB=$!
  export DISPLAY=:97
  sleep 1
fi
export GDK_BACKEND=x11

T=$(mktemp -d)
cleanup() {
  [ -n "${XVFB:-}" ] && kill "$XVFB" 2>/dev/null
  rm -rf "$T"
}
trap cleanup EXIT

# Fixtures: two audio files under the registered folder, one loose file
# outside it, one more copied in between the runs. FIXN is the canonical
# spelling the store keys by (realpath).
FIX="$T/music/album"
mkdir -p "$FIX" || exit 1
cp testaudio/grp_n01.mp3 testaudio/grp_n02.mp3 "$FIX/" || exit 1
LOOSE="$T/loose.mp3"
cp testaudio/cov_mp3.mp3 "$LOOSE" || exit 1
FIXN=$(realpath "$FIX") || exit 1

DATA="$T/data"
CFG="$T/config"
mkdir -p "$DATA/cascara" "$CFG" || exit 1
DB="$DATA/cascara/library.db"
export XDG_DATA_HOME="$DATA" XDG_CONFIG_HOME="$CFG"
export XDG_CACHE_HOME="$T/cache" XDG_STATE_HOME="$T/state"

# Checksums of the cascara config files (the "playlists stay untouched"
# proof); empty string when none exist yet.
sum_cfg() { md5sum "$CFG"/cascara/* 2>/dev/null | sort; }

fail=0

echo "=== seed: register the fixture folder (store-level) ==="
"$TOOL" "$DB" register "$FIX" || exit 1
"$TOOL" "$DB" list

echo "=== run 1: CLI-open the loose file; launch rescan covers the folder ==="
dbus-run-session -- bash -s "$DB" "$T" <<'RUN1'
DB="$1"; T="$2"
if [ -n "${CASCARA_E2E_PULSE:-}" ]; then
  pulseaudio --daemonize=yes --exit-idle-time=-1 --load="module-null-sink" \
    >/dev/null 2>&1 || true
  sleep 1
fi
./build/cascara "$T/loose.mp3" > "$T/app1.log" 2>&1 &
APP=$!
ok=0
for _ in $(seq 1 60); do
  gdbus call --session --dest org.freedesktop.DBus \
    --object-path /org/freedesktop/DBus \
    --method org.freedesktop.DBus.ListNames 2>/dev/null |
    grep -q "org.mpris.MediaPlayer2.cascara" && { ok=1; break; }
  sleep 0.5
done
[ "$ok" = 1 ] || { echo "FAIL run1: MPRIS name never appeared"; cat "$T/app1.log"; kill $APP 2>/dev/null; exit 1; }
# CLI add (loose) + launch rescan (registered folder): three fixtures.
n=0
for _ in $(seq 1 60); do
  n=$("$PWD/build/library_tool" "$DB" count 2>/dev/null || echo 0)
  [ "$n" -ge 3 ] && break
  sleep 0.5
done
echo "run1 store count: $n"
sleep 1
kill $APP 2>/dev/null
wait 2>/dev/null
RUN1
n1=$("$TOOL" "$DB" count)
[ "$n1" -eq 3 ] || { echo "FAIL run1: expected 3 tracks, got $n1"; fail=1; }
dump=$("$TOOL" "$DB" dump)
echo "$dump" | grep -q "loose.mp3"               || { echo "FAIL: CLI-opened file not in the store"; fail=1; }
echo "$dump" | grep -q "music/album/grp_n01.mp3" || { echo "FAIL: registered folder not indexed at launch"; fail=1; }
echo "$dump" | grep -q "music/album/grp_n02.mp3" || { echo "FAIL: folder track missing"; fail=1; }

echo "=== run 2: restart with no session files; new file under the folder ==="
rm -f "$CFG/cascara/session.ini" "$CFG/cascara/playlists.ini"
echo "config dir now holds: $(ls "$CFG/cascara" 2>/dev/null | tr '\n' ' ')"
cp testaudio/cov_mp3.mp3 "$FIX/album2.mp3" || exit 1
dbus-run-session -- bash -s "$DB" "$T" <<'RUN2'
DB="$1"; T="$2"
./build/cascara > "$T/app2.log" 2>&1 &
APP=$!
ok=0
for _ in $(seq 1 60); do
  gdbus call --session --dest org.freedesktop.DBus \
    --object-path /org/freedesktop/DBus \
    --method org.freedesktop.DBus.ListNames 2>/dev/null |
    grep -q "org.mpris.MediaPlayer2.cascara" && { ok=1; break; }
  sleep 0.5
done
[ "$ok" = 1 ] || { echo "FAIL run2: MPRIS name never appeared"; cat "$T/app2.log"; kill $APP 2>/dev/null; exit 1; }
n=0
for _ in $(seq 1 60); do
  n=$("$PWD/build/library_tool" "$DB" count 2>/dev/null || echo 0)
  [ "$n" -ge 4 ] && break
  sleep 0.5
done
echo "run2 store count: $n"
sleep 1
kill $APP 2>/dev/null
wait 2>/dev/null
RUN2
n2=$("$TOOL" "$DB" count)
[ "$n2" -eq 4 ] || { echo "FAIL run2: expected 4 tracks after the restart rescan, got $n2"; fail=1; }
"$TOOL" "$DB" dump | grep -q "music/album/album2.mp3" \
  || { echo "FAIL: file added between restarts not indexed"; fail=1; }
"$TOOL" "$DB" list | grep -qx "$FIXN" \
  || { echo "FAIL: registration list did not round-trip through the restarts"; fail=1; }

echo "=== run 3: unregister — library loses the folder, playlists keep theirs ==="
before=$(sum_cfg)
"$TOOL" "$DB" unregister "$FIXN" || exit 1
"$TOOL" "$DB" dump | grep -q "music/album" \
  && { echo "FAIL: unregistered folder's tracks still in the store"; fail=1; }
"$TOOL" "$DB" dump | grep -q "loose.mp3" \
  || { echo "FAIL: unregister ate the unrelated loose track"; fail=1; }
after=$(sum_cfg)
[ "$before" = "$after" ] || { echo "FAIL: unregister touched the config files"; fail=1; }
[ -f "$FIX/grp_n01.mp3" ] && [ -f "$FIX/album2.mp3" ] \
  || { echo "FAIL: unregister deleted audio files"; fail=1; }
[ -z "$("$TOOL" "$DB" list)" ] || { echo "FAIL: registration list not empty after unregister"; fail=1; }

echo "--- run 3b: the app still comes up and re-indexes a CLI-opened file"
dbus-run-session -- bash -s "$DB" "$T" "$FIX/grp_n01.mp3" <<'RUN3'
DB="$1"; T="$2"; TRACK="$3"
if [ -n "${CASCARA_E2E_PULSE:-}" ]; then
  pulseaudio --daemonize=yes --exit-idle-time=-1 --load="module-null-sink" \
    >/dev/null 2>&1 || true
  sleep 1
fi
./build/cascara "$TRACK" > "$T/app3.log" 2>&1 &
APP=$!
ok=0
for _ in $(seq 1 60); do
  gdbus call --session --dest org.freedesktop.DBus \
    --object-path /org/freedesktop/DBus \
    --method org.freedesktop.DBus.ListNames 2>/dev/null |
    grep -q "org.mpris.MediaPlayer2.cascara" && { ok=1; break; }
  sleep 0.5
done
[ "$ok" = 1 ] || { echo "FAIL run3: app did not come up after unregister"; cat "$T/app3.log"; kill $APP 2>/dev/null; exit 1; }
n=0
for _ in $(seq 1 60); do
  n=$("$PWD/build/library_tool" "$DB" count 2>/dev/null || echo 0)
  [ "$n" -ge 2 ] && break
  sleep 0.5
done
echo "run3b store count: $n (loose + re-indexed CLI file = 2)"
sleep 1
kill $APP 2>/dev/null
wait 2>/dev/null
RUN3
"$TOOL" "$DB" dump | grep -q "music/album/grp_n01.mp3" \
  || { echo "FAIL: CLI-opened file from the unregistered folder not re-indexed"; fail=1; }
if grep -q "GLib-CRITICAL" "$T/app3.log" 2>/dev/null; then
  echo "FAIL: GLib-CRITICAL in the run 3b log"; fail=1
fi

echo "=== run 4: incremental scan — flag vanished, refresh changed, index new ==="
"$TOOL" "$DB" register "$FIXN" || exit 1

# Seed: CLI-open two of the folder's files so the store knows them
# before the mutations (same normalized key the folder scan uses).
rm -f "$CFG/cascara/session.ini"
dbus-run-session -- bash -s "$DB" "$T" <<'RUN4A'
DB="$1"; T="$2"
if [ -n "${CASCARA_E2E_PULSE:-}" ]; then
  pulseaudio --daemonize=yes --exit-idle-time=-1 --load="module-null-sink" \
    >/dev/null 2>&1 || true
  sleep 1
fi
./build/cascara "$T/music/album/grp_n02.mp3" "$T/music/album/album2.mp3" \
  > "$T/app4seed.log" 2>&1 &
APP=$!
ok=0
for _ in $(seq 1 60); do
  gdbus call --session --dest org.freedesktop.DBus \
    --object-path /org/freedesktop/DBus \
    --method org.freedesktop.DBus.ListNames 2>/dev/null |
    grep -q "org.mpris.MediaPlayer2.cascara" && { ok=1; break; }
  sleep 0.5
done
[ "$ok" = 1 ] || { echo "FAIL run4-seed: MPRIS name never appeared"; cat "$T/app4seed.log"; kill $APP 2>/dev/null; exit 1; }
n=0
for _ in $(seq 1 60); do
  n=$("$PWD/build/library_tool" "$DB" count 2>/dev/null || echo 0)
  [ "$n" -ge 4 ] && break
  sleep 0.5
done
echo "run4-seed store count: $n (loose + grp_n01 + grp_n02 + album2 = 4)"
sleep 1
kill $APP 2>/dev/null
wait 2>/dev/null
RUN4A
n=$("$TOOL" "$DB" count)
[ "$n" -eq 4 ] || { echo "FAIL run4-seed: expected 4 tracks, got $n"; fail=1; }

# Mutations: one file vanishes, one is overwritten with other tags
# (grp_n01's: title "First Stop" vs album2's seeded "Blue Sk"), and 1000
# new files appear.
rm -f "$FIX/grp_n02.mp3"
cp testaudio/grp_n01.mp3 "$FIX/album2.mp3" || exit 1
for i in $(seq -w 1 1000); do
  cp testaudio/grp_n02.mp3 "$FIX/big$i.mp3" || exit 1
done

# The scan launch: no CLI files; the launch rescan does all the work.
rm -f "$CFG/cascara/session.ini"
dbus-run-session -- bash -s "$DB" "$T" <<'RUN4'
DB="$1"; T="$2"
./build/cascara > "$T/app4.log" 2>&1 &
APP=$!
ok=0
for _ in $(seq 1 60); do
  gdbus call --session --dest org.freedesktop.DBus \
    --object-path /org/freedesktop/DBus \
    --method org.freedesktop.DBus.ListNames 2>/dev/null |
    grep -q "org.mpris.MediaPlayer2.cascara" && { ok=1; break; }
  sleep 0.5
done
[ "$ok" = 1 ] || { echo "FAIL run4: MPRIS name never appeared"; cat "$T/app4.log"; kill $APP 2>/dev/null; exit 1; }
# Main-loop liveness while the scan runs: the scan is a background
# worker, and a Peer.Ping answered in time proves the loop is not
# blocked by it.
ping=$(timeout 5 gdbus call --session \
  --dest org.mpris.MediaPlayer2.cascara \
  --object-path /org/mpris/MediaPlayer2 \
  --method org.freedesktop.DBus.Peer.Ping 2>/dev/null)
[ -n "$ping" ] || { echo "FAIL run4: D-Bus Ping unanswered — main loop blocked?"; kill $APP 2>/dev/null; exit 1; }
# Wait for the scan to land: vanished flagged, changed refreshed,
# new files indexed.
hit=0
for _ in $(seq 1 90); do
  d=$("$PWD/build/library_tool" "$DB" dump 2>/dev/null)
  n_flag=$(echo "$d" | awk -F'\t' '$1 ~ /grp_n02/ && $3=="1"' | wc -l)
  t_a2=$(echo "$d" | awk -F'\t' '$1 ~ /album2/ {print $2}')
  n_big=$(echo "$d" | grep -c "album/big")
  [ "$n_flag" = 1 ] && [ "$t_a2" = "First Stop" ] && [ "$n_big" = 1000 ] && { hit=1; break; }
  sleep 0.5
done
echo "run4 scan landed: $hit (flag=$n_flag album2='$t_a2' big=$n_big)"
sleep 1
kill $APP 2>/dev/null
wait 2>/dev/null
RUN4
[ "$?" = 0 ] || fail=1
n4=$("$TOOL" "$DB" count)
[ "$n4" -eq 1004 ] || { echo "FAIL run4: expected 1004 tracks, got $n4"; fail=1; }
"$TOOL" "$DB" dump | awk -F'\t' '$1 ~ /grp_n02/ && $3=="1"' | grep -q . \
  || { echo "FAIL run4: vanished file not flagged missing"; fail=1; }
"$TOOL" "$DB" dump | awk -F'\t' '$1 ~ /album2/ && $2=="First Stop"' | grep -q . \
  || { echo "FAIL run4: overwritten file's metadata not refreshed"; fail=1; }
"$TOOL" "$DB" dump | grep -q "album/big1000.mp3" \
  || { echo "FAIL run4: new file not indexed"; fail=1; }
[ -f "$FIX/album2.mp3" ] || { echo "FAIL run4: scan deleted audio files"; fail=1; }
if grep -q "GLib-CRITICAL" "$T/app4.log" 2>/dev/null; then
  echo "FAIL run4: GLib-CRITICAL in the scan log"; fail=1
fi

echo "=== run 5: library view — lists the store, skips a missing row (§2) ==="
# An isolated home of its own (the script's XDG exports above point at the
# run 1-4 home): three fixture tracks, registered and indexed by a normal
# launch, so the probe launches below assert against a known store.
T5="$T/lv"
mkdir -p "$T5/data/cascara" "$T5/cfg" "$T5/cache" "$T5/state" "$T5/music" || exit 1
cp testaudio/grp_n01.mp3 "$T5/music/t1.mp3" || exit 1
cp testaudio/grp_n02.mp3 "$T5/music/t2.mp3" || exit 1
cp testaudio/cov_mp3.mp3 "$T5/music/t3.mp3" || exit 1
DB2="$T5/data/cascara/library.db"
XDG_DATA_HOME="$T5/data" XDG_CONFIG_HOME="$T5/cfg" \
  "$TOOL" "$DB2" register "$(realpath "$T5/music")" || exit 1

# 5A: normal launch — the launch rescan indexes the three fixture files.
dbus-run-session -- bash -s "$DB2" "$T5" <<'RUN5A'
DB="$1"; T5="$2"
export XDG_DATA_HOME="$T5/data" XDG_CONFIG_HOME="$T5/cfg" \
       XDG_CACHE_HOME="$T5/cache" XDG_STATE_HOME="$T5/state"
if [ -n "${CASCARA_E2E_PULSE:-}" ]; then
  pulseaudio --daemonize=yes --exit-idle-time=-1 --load="module-null-sink" \
    >/dev/null 2>&1 || true
  sleep 1
fi
./build/cascara > "$T5/app5a.log" 2>&1 &
APP=$!
ok=0
for _ in $(seq 1 60); do
  gdbus call --session --dest org.freedesktop.DBus \
    --object-path /org/freedesktop/DBus \
    --method org.freedesktop.DBus.ListNames 2>/dev/null |
    grep -q "org.mpris.MediaPlayer2.cascara" && { ok=1; break; }
  sleep 0.5
done
[ "$ok" = 1 ] || { echo "FAIL run5A: MPRIS name never appeared"; cat "$T5/app5a.log"; kill $APP 2>/dev/null; exit 1; }
n=0
for _ in $(seq 1 60); do
  n=$("$PWD/build/library_tool" "$DB" count 2>/dev/null || echo 0)
  [ "$n" -ge 3 ] && break
  sleep 0.5
done
echo "run5A store count: $n"
sleep 1
kill $APP 2>/dev/null
wait 2>/dev/null
RUN5A
n=$("$TOOL" "$DB2" count)
[ "$n" -eq 3 ] || { echo "FAIL run5A: expected 3 tracks, got $n"; fail=1; }

# 5B: t2 vanishes. The probe launch waits for the rescan (which flags it),
# binds the Library view and reports what it holds: the view must list all
# three indexed rows with exactly one missing, and attempting the flagged
# row must toast "File missing" and land on a present file — the §2 DoD's
# delete-file-then-play fixture. The probe quits the app by itself.
rm -f "$T5/music/t2.mp3" || exit 1
dbus-run-session -- bash -s "$DB2" "$T5" <<'RUN5B'
DB="$1"; T5="$2"
export XDG_DATA_HOME="$T5/data" XDG_CONFIG_HOME="$T5/cfg" \
       XDG_CACHE_HOME="$T5/cache" XDG_STATE_HOME="$T5/state"
if [ -n "${CASCARA_E2E_PULSE:-}" ]; then
  pulseaudio --daemonize=yes --exit-idle-time=-1 --load="module-null-sink" \
    >/dev/null 2>&1 || true
  sleep 1
fi
export CASCARA_LIBVIEW_PROBE=1
timeout 120 ./build/cascara > "$T5/app5b.log" 2>&1
echo "run5B app exit: $?"
RUN5B
grep -q "\[libview\] rows=3 missing=1" "$T5/app5b.log" \
  || { echo "FAIL run5B: view did not list the store with the missing row"; cat "$T5/app5b.log"; fail=1; }
line=$(grep "\[libview\]" "$T5/app5b.log" | head -1)
echo "$line" | grep -q "File missing" \
  || { echo "FAIL run5B: playing the flagged row did not toast"; fail=1; }
echo "$line" | grep -q "current=.*t3\.mp3" \
  || { echo "FAIL run5B: playback did not skip to a present file"; fail=1; }

# 5C: the file comes back — the scan (or the session-restore upsert) clears
# the flag, and the view lists three undimmed rows with no play attempt.
cp testaudio/grp_n02.mp3 "$T5/music/t2.mp3" || exit 1
dbus-run-session -- bash -s "$DB2" "$T5" <<'RUN5C'
DB="$1"; T5="$2"
export XDG_DATA_HOME="$T5/data" XDG_CONFIG_HOME="$T5/cfg" \
       XDG_CACHE_HOME="$T5/cache" XDG_STATE_HOME="$T5/state"
export CASCARA_LIBVIEW_PROBE=1
timeout 120 ./build/cascara > "$T5/app5c.log" 2>&1
echo "run5C app exit: $?"
RUN5C
grep -q "\[libview\] rows=3 missing=0 played=none" "$T5/app5c.log" \
  || { echo "FAIL run5C: flag did not clear when the file came back"; cat "$T5/app5c.log"; fail=1; }

echo "=== run 6: library browser — multi-artist tree, node views, rescan refresh (§2) ==="
if ! command -v ffmpeg >/dev/null 2>&1; then
  echo "run 6 skipped — ffmpeg missing (the §2 browser fixtures are generated)"
else
  # Four small generated tracks. "Album One" exists under two artists
  # (Alpha ×2, Beta ×1) — the §2 DoD's multi-artist library, where an
  # album node must list exactly its own artist's tracks — plus a third
  # Alpha track that joins later for the refresh check. Same date and
  # mostly one genre, so the tree's facet counts are exact.
  T6="$T/browser"
  mkdir -p "$T6/data/cascara" "$T6/cfg" "$T6/cache" "$T6/state" "$T6/music" || exit 1
  gen_track() { # outfile artist album genre track total
    ffmpeg -hide_banner -loglevel error -y \
      -f lavfi -i "sine=frequency=440:duration=0.3" \
      -metadata title="$(basename "$1")" -metadata artist="$2" \
      -metadata album="$3" -metadata album_artist="$2" -metadata date="2001" \
      -metadata genre="$4" -metadata track="$5/$6" \
      -codec:a libmp3lame -b:a 32k "$1" || exit 1
  }
  gen_track "$T6/music/a1.mp3" "Alpha" "Album One" "Rock" 1 2 || exit 1
  gen_track "$T6/music/a2.mp3" "Alpha" "Album One" "Rock" 2 2 || exit 1
  gen_track "$T6/music/b1.mp3" "Beta" "Album One" "Jazz" 1 1 || exit 1
  DB3="$T6/data/cascara/library.db"
  XDG_DATA_HOME="$T6/data" XDG_CONFIG_HOME="$T6/cfg" \
    "$TOOL" "$DB3" register "$(realpath "$T6/music")" || exit 1

  # One probe launch per assertion: the probe waits for the launch scan,
  # builds the tree, binds the node the env names, prints the facet
  # counts, the bound rows in playback order and the play outcome, then
  # quits. Extra args are env assignments handed to the app.
  run6_probe() { # logfile [VAR=value...]
    local log="$1"; shift
    dbus-run-session -- bash -s "$DB3" "$T6" "$log" "$@" <<'RUN6'
DB="$1"; T6="$2"; LOG="$3"; shift 3
export XDG_DATA_HOME="$T6/data" XDG_CONFIG_HOME="$T6/cfg" \
       XDG_CACHE_HOME="$T6/cache" XDG_STATE_HOME="$T6/state"
if [ -n "${CASCARA_E2E_PULSE:-}" ]; then
  pulseaudio --daemonize=yes --exit-idle-time=-1 --load="module-null-sink" \
    >/dev/null 2>&1 || true
  sleep 1
fi
export CASCARA_BROWSER_PROBE=1
env "$@" timeout 120 ./build/cascara > "$LOG" 2>&1
echo "run6 app exit: $?"
RUN6
  }

  # 6A: the tree over the three-file store, and the Alpha node: exactly
  # its two tracks in disc/track order, playing the first.
  run6_probe "$T6/app6a.log" CASCARA_BROWSER_ARTIST=Alpha CASCARA_BROWSER_ALBUM="Album One"
  grep -q "\[browser\] artists=2 albums=2 genres=2 years=1 total=3" "$T6/app6a.log" \
    || { echo "FAIL run6A: tree counts do not match the store"; cat "$T6/app6a.log"; fail=1; }
  grep -q "node=Album One · Alpha rows=2 order=a1.mp3,a2.mp3" "$T6/app6a.log" \
    || { echo "FAIL run6A: Alpha's Album One node did not list its tracks in order"; cat "$T6/app6a.log"; fail=1; }
  grep -q "played=0 current=.*a1\.mp3" "$T6/app6a.log" \
    || { echo "FAIL run6A: play-from-node did not start the first track"; cat "$T6/app6a.log"; fail=1; }

  # 6B: the same album title under another artist lists exactly that
  # artist's track — the node keys, not the title, decide membership.
  run6_probe "$T6/app6b.log" CASCARA_BROWSER_ARTIST=Beta CASCARA_BROWSER_ALBUM="Album One"
  grep -q "node=Album One · Beta rows=1 order=b1\.mp3" "$T6/app6b.log" \
    || { echo "FAIL run6B: Beta's Album One node is not its own"; cat "$T6/app6b.log"; fail=1; }

  # 6C: a third file joins the folder; the restart's launch rescan must
  # refresh the node — counts and rows — without any panel interaction.
  gen_track "$T6/music/a3.mp3" "Alpha" "Album One" "Rock" 3 3 || exit 1
  run6_probe "$T6/app6c.log" CASCARA_BROWSER_ARTIST=Alpha CASCARA_BROWSER_ALBUM="Album One"
  grep -q "\[browser\] artists=2 albums=2 genres=2 years=1 total=4" "$T6/app6c.log" \
    || { echo "FAIL run6C: the rescan did not refresh the tree's counts"; cat "$T6/app6c.log"; fail=1; }
  grep -q "rows=3 order=a1\.mp3,a2\.mp3,a3\.mp3" "$T6/app6c.log" \
    || { echo "FAIL run6C: the node view did not pick up the new file"; cat "$T6/app6c.log"; fail=1; }
fi

echo "=== run 7: favorites migration — kf read once, stars in the store (§3) ==="
# An isolated home of its own: three fixture tracks, the folder
# registered, and a pre-0.4.0 favorites.kf starring two of them plus a
# path that no longer exists (its star must survive migration as a
# missing stub — the 0.3.0 "bring the file back" rule kept honest).
T7="$T/fav"
mkdir -p "$T7/data/cascara" "$T7/cfg/cascara" "$T7/cache" "$T7/state" "$T7/music" || exit 1
cp testaudio/grp_n01.mp3 "$T7/music/t1.mp3" || exit 1
cp testaudio/grp_n02.mp3 "$T7/music/t2.mp3" || exit 1
cp testaudio/cov_mp3.mp3 "$T7/music/t3.mp3" || exit 1
DB4="$T7/data/cascara/library.db"
MUSIC7="$(realpath "$T7/music")"
XDG_DATA_HOME="$T7/data" XDG_CONFIG_HOME="$T7/cfg" \
  "$TOOL" "$DB4" register "$MUSIC7" || exit 1
cat > "$T7/cfg/cascara/favorites.kf" <<EOF
[favorites]
path0=$MUSIC7/t1.mp3
path1=$MUSIC7/t2.mp3
path2=$MUSIC7/gone.mp3
EOF

# One probe launch per assertion; the probes quit by themselves after
# printing their [fav] line (the migration itself runs at startup, before
# the window — every launch here is a "later launch" except 7A).
run7_probe() { # logfile [VAR=value...]
  local log="$1"; shift
  dbus-run-session -- bash -s "$DB4" "$T7" "$log" "$@" <<'RUN7'
DB="$1"; T7="$2"; LOG="$3"; shift 3
export XDG_DATA_HOME="$T7/data" XDG_CONFIG_HOME="$T7/cfg" \
       XDG_CACHE_HOME="$T7/cache" XDG_STATE_HOME="$T7/state"
if [ -n "${CASCARA_E2E_PULSE:-}" ]; then
  pulseaudio --daemonize=yes --exit-idle-time=-1 --load="module-null-sink" \
    >/dev/null 2>&1 || true
  sleep 1
fi
export CASCARA_FAV_PROBE=show
env "$@" timeout 120 ./build/cascara > "$LOG" 2>&1
echo "run7 app exit: $?"
RUN7
}
star7() { "$TOOL" "$DB4" dump | awk -F'\t' -v f="$1" '$1 ~ f {print $6; exit}'; }
miss7() { "$TOOL" "$DB4" dump | awk -F'\t' -v f="$1" '$1 ~ f {print $3; exit}'; }

# 7A: first launch with the kf present — the migration runs at startup,
# the Favorites view lists the two present stars (the vanished path is
# skipped, exactly as 0.3.0 did), the store carries every star, and the
# kf is retired (renamed, original gone).
run7_probe "$T7/app7a.log"
grep -q "\[favorites\] migrated 3 star" "$T7/app7a.log" \
  || { echo "FAIL run7A: the startup migration did not run"; cat "$T7/app7a.log"; fail=1; }
grep -q "\[fav\] show rows=2 " "$T7/app7a.log" \
  || { echo "FAIL run7A: the Favorites view did not list the migrated stars"; cat "$T7/app7a.log"; fail=1; }
[ "$(star7 't1\.mp3$')" = 1 ] || { echo "FAIL run7A: t1 not starred in the store"; fail=1; }
[ "$(star7 't2\.mp3$')" = 1 ] || { echo "FAIL run7A: t2 not starred in the store"; fail=1; }
[ "$(star7 't3\.mp3$')" = 0 ] || { echo "FAIL run7A: t3 should stay unstarred"; fail=1; }
[ "$(star7 'gone\.mp3$')" = 1 ] || { echo "FAIL run7A: the vanished path lost its star"; fail=1; }
[ "$(miss7 'gone\.mp3$')" = 1 ] || { echo "FAIL run7A: the vanished stub is not missing-flagged"; fail=1; }
[ ! -e "$T7/cfg/cascara/favorites.kf" ] || { echo "FAIL run7A: favorites.kf was not retired"; fail=1; }
[ -e "$T7/cfg/cascara/favorites.kf.migrated" ] || { echo "FAIL run7A: no retirement copy"; fail=1; }

# 7B: un-star t2 on a later launch — the toggle writes the store, and the
# retired kf is neither read nor rewritten (t2 stays unstarred: a re-read
# kf would re-star it — the retirement is what makes un-star permanent).
run7_probe "$T7/app7b.log" CASCARA_FAV_PROBE=toggle \
  CASCARA_FAV_TOGGLE_PATH="$MUSIC7/t2.mp3"
grep -q "\[fav\] toggle .*t2\.mp3: 1 -> 0" "$T7/app7b.log" \
  || { echo "FAIL run7B: the toggle did not flip t2"; cat "$T7/app7b.log"; fail=1; }
[ "$(star7 't2\.mp3$')" = 0 ] || { echo "FAIL run7B: the un-star did not reach the store"; fail=1; }
[ ! -e "$T7/cfg/cascara/favorites.kf" ] || { echo "FAIL run7B: favorites.kf came back"; fail=1; }

# 7C: the view follows the store — one star left, one row.
run7_probe "$T7/app7c.log"
grep -q "\[fav\] show rows=1 \[t1\.mp3\]" "$T7/app7c.log" \
  || { echo "FAIL run7C: the Favorites view did not follow the un-star"; cat "$T7/app7c.log"; fail=1; }

echo "=== run 8: live folder monitoring — copy-in and delete-flag under a watch (§1) ==="
# An isolated home of its own: one seed track registered, then a probe
# launch drives the §1 DoD cycle with no manual rescan anywhere — copy a
# file into the watched folder, the watch-triggered debounced scan indexes
# it and the bound view shows it, delete it and the next debounced scan
# flags the row missing. The probe quits the app by itself.
T8="$T/mon"
mkdir -p "$T8/data/cascara" "$T8/cfg" "$T8/cache" "$T8/state" "$T8/music" || exit 1
cp testaudio/grp_n01.mp3 "$T8/music/seed.mp3" || exit 1
cp testaudio/grp_n02.mp3 "$T8/newcomer.mp3" || exit 1
DB8="$T8/data/cascara/library.db"
XDG_DATA_HOME="$T8/data" XDG_CONFIG_HOME="$T8/cfg" \
  "$TOOL" "$DB8" register "$(realpath "$T8/music")" || exit 1

run8_probe() { # logfile [VAR=value...]
  local log="$1"; shift
  dbus-run-session -- bash -s "$DB8" "$T8" "$log" "$@" <<'RUN8'
DB="$1"; T8="$2"; LOG="$3"; shift 3
export XDG_DATA_HOME="$T8/data" XDG_CONFIG_HOME="$T8/cfg" \
       XDG_CACHE_HOME="$T8/cache" XDG_STATE_HOME="$T8/state"
if [ -n "${CASCARA_E2E_PULSE:-}" ]; then
  pulseaudio --daemonize=yes --exit-idle-time=-1 --load="module-null-sink" \
    >/dev/null 2>&1 || true
  sleep 1
fi
export CASCARA_MON_PROBE=1
env "$@" timeout 180 ./build/cascara > "$LOG" 2>&1
echo "run8 app exit: $?"
RUN8
}

exit8=$(run8_probe "$T8/app8a.log" CASCARA_MON_SRC="$T8/newcomer.mp3")
L8="$T8/app8a.log"
# The eight asserts: the copy landed under the watch; the watch-triggered
# debounced rescan indexed it; the bound view showed the row; the delete
# was flagged missing; neither give-up path fired; the store carries the
# flagged row and nothing was deleted; the probe quit the app cleanly.
grep -q "\[mon\] copied .*mon_probe\.mp3" "$L8" \
  || { echo "FAIL run8: the probe never copied its fixture into the watch"; cat "$L8"; fail=1; }
grep -q "\[mon\] added=1" "$L8" \
  || { echo "FAIL run8: the watch-triggered rescan did not index the copy"; cat "$L8"; fail=1; }
grep -q "view=1" "$L8" \
  || { echo "FAIL run8: the bound Library view did not show the indexed copy"; cat "$L8"; fail=1; }
grep -q "\[mon\] flagged=1" "$L8" \
  || { echo "FAIL run8: the delete was never flagged missing under the watch"; cat "$L8"; fail=1; }
! grep -q "timed out\|never got started" "$L8" \
  || { echo "FAIL run8: the probe hit one of its give-up paths"; cat "$L8"; fail=1; }
[ "$("$TOOL" "$DB8" dump | awk -F'\t' '$1 ~ /mon_probe\.mp3$/ {print $3; exit}')" = 1 ] \
  || { echo "FAIL run8: the vanished copy is not missing-flagged in the store"; fail=1; }
[ "$("$TOOL" "$DB8" count)" = 2 ] \
  || { echo "FAIL run8: expected 2 tracks (seed + flagged copy), store disagreed"; fail=1; }
grep -q "run8 app exit: 0" <<<"$exit8" \
  || { echo "FAIL run8: the app did not exit cleanly: $exit8"; cat "$L8"; fail=1; }

if [ "$fail" = 0 ]; then
  echo "library E2E ok"
else
  echo "library E2E FAILED"
  exit 1
fi
