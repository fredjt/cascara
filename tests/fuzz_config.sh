#!/bin/bash
# Malformed config/session fuzz (RELEASE_GOALS 0.2.0 §4 "Metadata & parser
# fuzz pass").
#
# The keyfile loaders — settings_load (ui.c), restore_session / playlists_load
# / favorites_init (playlist.c / favorites.c) — live behind GTK/AppWin, so
# tests/fuzz_driver.c cannot link them standalone. This script fuzzes them
# through the real binary instead: seed a private XDG_CONFIG_HOME with one
# malformed config file (the other three stay valid), launch the app headless
# on a private session bus, and fail if the process dies before its timeout,
# trips a sanitizer, or logs a GLib-CRITICAL. Same policy as the MPRIS
# malformed-input probe in ci.yml: a crash is a bug, and the log (plus the
# config set that produced it) is kept under FUZZ_ARTIFACT_DIR for the
# bug report.
#
# Launch matrix (bounded, ~40 launches, each with a hard timeout — a timeout
# kill means the healthy app, whose window stays open):
#   - 4 config files x 6 malformed variants, plain launch (exercises
#     settings_load + favorites_init + restore_session + init_named_playlists);
#   - media/playlist mutants handed through ::open (exercises the
#     add_paths_or_playlists routing: metadata readers + m3u_parse);
#   - 4 combined worst-case runs (malformed config + mutant media).
#
# Needs Xvfb and dbus-run-session (both on the CI runners; locally they come
# with the notification E2E tooling). Point FUZZ_BUILD at a sanitizer build
# for the real pass (CI does); the default `build` works for a quick check.
#
# Usage: FUZZ_BUILD=build-fuzz FUZZ_TIMEOUT=10 bash tests/fuzz_config.sh
set -u
cd "$(dirname "$0")/.." || exit 1

BUILD="${FUZZ_BUILD:-build}"
TO="${FUZZ_TIMEOUT:-8}"
if [ ! -x "$BUILD/cascara" ]; then
  echo "fuzz_config: $BUILD/cascara missing — build it first" >&2
  exit 2
fi

WORK=$(mktemp -d)
ART="${FUZZ_ARTIFACT_DIR:-$WORK/artifacts}"
mkdir -p "$ART"
cleanup() {
  [ -n "${XVFB:-}" ] && kill "$XVFB" 2>/dev/null
  rm -rf "$WORK"
}
trap cleanup EXIT

# A display for the window; reuse $DISPLAY when the caller already has one,
# else take the first free :9x slot (the socket existing = taken).
XVFB=""
if [ -z "${DISPLAY:-}" ]; then
  for n in 96 97 98 99; do
    [ -e "/tmp/.X11-unix/X$n" ] && continue
    Xvfb ":$n" -screen 0 1024x768x24 >/dev/null 2>&1 &
    XVFB=$!
    export DISPLAY=":$n"
    sleep 1
    break
  done
  if [ -z "$XVFB" ]; then
    echo "fuzz_config: no free X display (:96-:99 all taken)" >&2
    exit 2
  fi
fi
export GDK_BACKEND=x11

F1="$PWD/testaudio/grp_n01.mp3"
F2="$PWD/testaudio/grp_n02.mp3"
F3="$PWD/testaudio/cov_mp3.mp3"

runs=0
fails=0

launch() { # $1 = label; remaining args = cascara's argv
  local label="$1"; shift
  runs=$((runs + 1))
  local log="$WORK/run-$runs-$label.log"
  # GSK_RENDERER=cairo: the headless GL renderer sporadically SEGVs deep
  # inside gsk_gpu_frame_add_globals under fuzz-load conditions (seen 7/38
  # launches locally, no app frames in the stack, unrelated to the seeded
  # config). The loaders are what this fuzzer targets; the GPU renderer path
  # stays covered by the sanitizers job's plain-launch smoke.
  timeout "$TO" dbus-run-session -- env XDG_CONFIG_HOME="$WORK/cfg" \
    GSK_RENDERER=cairo "$BUILD/cascara" "$@" >"$log" 2>&1
  local rc=$?
  local bad=0
  # 124 = timeout killed the healthy app; 0 = clean exit; anything else
  # (incl. a sanitizer abort, 134) means the app died on its own.
  if [ "$rc" -ne 124 ] && [ "$rc" -ne 0 ]; then
    echo "FAIL [$label]: exit $rc"
    bad=1
  fi
  if grep -qE "AddressSanitizer|UndefinedBehaviorSanitizer|LeakSanitizer|GLib-CRITICAL" "$log"; then
    echo "FAIL [$label]: sanitizer report or GLib-CRITICAL in log"
    grep -m2 -E "AddressSanitizer|UndefinedBehaviorSanitizer|LeakSanitizer|GLib-CRITICAL" "$log"
    bad=1
  fi
  if [ "$bad" = 1 ]; then
    fails=$((fails + 1))
    tail -25 "$log"
    mkdir -p "$ART"
    cp "$log" "$ART/" 2>/dev/null
    cp -r "$WORK/cfg" "$ART/cfg-$runs-$label" 2>/dev/null
  fi
}

# ---------------------------------------------------------------------------
# Valid baseline config set (one file per loader, all four present).
# ---------------------------------------------------------------------------
seed_valid() {
  rm -rf "$WORK/cfg"; mkdir -p "$WORK/cfg/cascara"
  cat > "$WORK/cfg/cascara/settings.ini" <<EOF
[playback]
repeat-mode=1
shuffle-enabled=false
volume=0.5
loudness-normalization=false
track-notifications=true
[view]
group-by-album=false
sort-column=title
sort-descending=false
[playlists]
active=
[window]
width=900
height=640
x=10
y=10
EOF
  printf '[My List]\npath0=%s\npath1=%s\n\n[Second List]\npath0=%s\n' \
    "$F1" "$F2" "$F3" > "$WORK/cfg/cascara/playlists.ini"
  printf '[favorites]\npath0=%s\npath1=%s\n' "$F1" "$F2" \
    > "$WORK/cfg/cascara/favorites.kf"
  printf '[playlist]\npath0=%s\npath1=%s\n\n[session]\ncurrent=1\nposition=0.5\n' \
    "$F1" "$F2" > "$WORK/cfg/cascara/session.ini"
}

# ---------------------------------------------------------------------------
# Malformed variants. $1 = config file name, $2 = variant.
# ---------------------------------------------------------------------------
malform() {
  local t="$WORK/cfg/cascara/$1"
  local v="$2"
  case "$v" in
  garbage)
    head -c 512 /dev/urandom > "$t" ;;
  empty)
    : > "$t" ;;
  trunc25|trunc50|trunc75)
    local size; size=$(wc -c < "$t")
    local pct="${v#trunc}"
    head -c $((size * pct / 100)) "$t" > "$t.tmp" && mv "$t.tmp" "$t" ;;
  boundary)
    case "$1" in
    settings.ini)
      local longx longy
      longx=$(head -c 4096 /dev/zero | tr '\0' 'x')
      longy=$(head -c 4096 /dev/zero | tr '\0' 'y')
      cat > "$t" <<EOF
[playback]
repeat-mode=2147483647
shuffle-enabled=not-a-bool
volume=1e308
loudness-normalization=0
track-notifications=
[view]
group-by-album=maybe
sort-column=$longx
sort-descending=-1
[playlists]
active=$longy
[window]
width=-2147483648
height=2147483647
x=-999999
y=999999
EOF
      ;;
    playlists.ini)
      local longA
      longA=$(head -c 65536 /dev/zero | tr '\0' 'A')
      {
        printf '[My List]\n'
        printf 'path0=%s\n' "$longA"
        printf 'path1=\n'
        printf 'path2=relative/nope.mp3\n'
        printf 'path3=file:///%%zz\n'
        printf 'path4=C:\\Music\\x.mp3\n'
        printf 'path5=%s\n' "$PWD/testaudio"
        printf 'path6=/definitely/missing/file.mp3\n'
        printf 'current=-1\nposition=nan\n'
        printf '[a=b]\npath0=%s\n' "$F1"
        printf '[x[y]]\npath0=%s\n' "$F2"
        printf '[\xc3\xa9tc \xf0\x9f\x8e\xb5]\npath0=%s\n' "$F3"
        printf '[unclosed\n'
        printf 'orphan-key=value\n'
      } > "$t" ;;
    favorites.kf)
      local longB
      longB=$(head -c 65536 /dev/zero | tr '\0' 'B')
      {
        printf '[favorites]\n'
        printf 'path0=%s\n' "$longB"
        printf 'path1=\n'
        printf 'path2=C:\\x.mp3\n'
        printf 'path0=%s\n' "$F1"   # duplicate key
        printf '[other]\npath0=%s\n' "$F2"
      } > "$t" ;;
    session.ini)
      local longC
      longC=$(head -c 65536 /dev/zero | tr '\0' 'C')
      {
        printf '[playlist]\n'
        printf 'path0=%s\n' "$longC"
        printf 'path1=\n'
        printf 'path2=%s\n' "$PWD/testaudio"
        printf '[session]\n'
        printf 'current=-2147483648\n'
        printf 'position=-1e308\n'
        printf '[playlist]\npath3=%s\n' "$F1"   # duplicate group
      } > "$t" ;;
    esac ;;
  weird)
    # Structural text corruption, file-type agnostic.
    local longZ
    longZ=$(head -c 1048576 /dev/zero | tr '\0' 'z')
    {
      printf '\xef\xbb\xbf'                       # BOM
      printf '[g]\r\n'                             # CRLF group
      printf 'k1="unterminated\n'                 # open quote
      printf 'k2=a\\nb\n'                         # escaped newline
      printf 'k3=%s\n' "$longZ"                   # 1 MiB value
      printf 'k4=a\000b\n'                        # embedded NUL
      printf '[g2\n'                              # unclosed group
      printf 'k5=\n'                              # empty value
      printf 'k6= trailing-backslash\\'
    } > "$t" ;;
  nulbin)
    # Valid head, then random bytes with NULs and newlines sprinkled in.
    {
      cat "$t"
      head -c 4096 /dev/urandom | tr '\0' 'N'
      printf '\0\0\n\n[\xff\xfe]\nk=\x80\x81v\n'
    } > "$t.tmp" && mv "$t.tmp" "$t" ;;
  esac
}

# ---------------------------------------------------------------------------
# Media/playlist mutants for the ::open path (generated once).
# ---------------------------------------------------------------------------
MD="$WORK/media"; mkdir -p "$MD"
: > "$MD/zero.mp3"
head -c 3 testaudio/alb_ogg.ogg > "$MD/truncated.ogg"
echo "not audio at all" > "$MD/text.mp3"
cp testaudio/alb_v23.mp3 "$MD/id3huge.mp3"
printf '\xff\xff\xff\xff' | dd of="$MD/id3huge.mp3" bs=1 seek=6 conv=notrunc status=none
head -c 200000 testaudio/cov_mp3.mp3 > "$MD/cut_cover.mp3"
{
  printf '#EXTM3U\n'
  printf '#EXTINF:-99999,negative duration\n%s\n' "$F1"
  printf '#EXTINF:abc,not a number\n%s\n' "$F2"
  printf '#EXTINF:5,\n'                       # EXTINF with no path line
  printf 'file://%%%%zz\n'
  printf 'C:\\Music\\windows.mp3\n'
  printf '\xef\xbb\xbf#EXTM3U\n'             # second BOM mid-file
  printf '#EXTINF:3,%s\n' "$(head -c 4096 /dev/zero | tr '\0' 'T')"
  head -c 1024 /dev/urandom
} > "$MD/mutants.m3u"

echo "=== config-file variants (plain launch: settings+favorites+session+playlists loaders) ==="
for f in settings.ini playlists.ini favorites.kf session.ini; do
  for v in garbage empty trunc25 trunc75 boundary weird nulbin; do
    seed_valid
    malform "$f" "$v"
    launch "cfg-$f-$v"
  done
done

echo "=== media/playlist mutants (::open path, valid config) ==="
seed_valid
for m in "$MD"/*; do
  launch "media-$(basename "$m")" "$m"
done
launch "media-dir" "$PWD/testaudio"

echo "=== combined worst case (malformed config + mutant media) ==="
seed_valid; malform settings.ini boundary; launch "combo-settings-id3huge" "$MD/id3huge.mp3"
seed_valid; malform session.ini boundary;  launch "combo-session-zero" "$MD/zero.mp3"
seed_valid; malform playlists.ini weird;   launch "combo-playlists-m3u" "$MD/mutants.m3u"
seed_valid; malform favorites.kf nulbin;   launch "combo-favorites-truncated" "$MD/truncated.ogg"

echo
if [ "$fails" -gt 0 ]; then
  echo "fuzz_config: $fails/$runs runs FAILED — logs + config sets in $ART"
  exit 1
fi
echo "fuzz_config: all $runs runs survived (timeout kill = healthy app)"
exit 0
