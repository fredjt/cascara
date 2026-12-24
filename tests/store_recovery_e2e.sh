#!/usr/bin/env bash
# Cascara — corrupt-store resilience E2E (RELEASE_GOALS 0.4.0 §4
# "Scale & robustness pass": "Corrupt-store resilience: a truncated or
# garbage store file recovers cleanly — refuse with a toast, then rebuild
# from the registered folders — never a crash").
#
# What it proves, over three real app launches:
#
#   run A  a healthy store: the launch rescan indexes the registered
#          folder and the probe reports recovered=0 — the recovery path
#          stays out of the normal launch's way.
#   run B  the store turned to garbage (random bytes over the file): the
#          app refuses it (SQLITE_NOTADB), quarantines it under
#          library.db.corrupt-*, builds a fresh store, toasts, replays the
#          registered-folders mirror (cascara/library-folders.ini) and the
#          launch rescan re-indexes the folder. The probe reports
#          recovered=1 with the folder and its tracks back.
#   run C  the store truncated mid-file (a healthy db cut in half): same
#          cycle — "truncated or garbage", both covered.
#
# The mirror is seeded by hand in run A's config dir: the app writes it on
# every registration change (the Add folder… dialog / manager Unregister),
# which needs a clicked button — outside what the probes drive. The seed is
# exactly the file format library_mirror_save() writes.
#
# No audio needs to flow (nothing waits for EOS), but run A starts no
# playback either; on a card-less runner set CASCARA_E2E_PULSE=1 and
# install pulseaudio (the library E2E does the same).
#
# Usage: tests/store_recovery_e2e.sh   (from the repo root; builds nothing)
# CASCARA_BIN_DIR picks the build tree holding the binaries (default build/;
# e.g. CASCARA_BIN_DIR=build-asan to run the recovery path under sanitizers).
set -u
cd "$(dirname "$0")/.." || exit 1

BIN=${CASCARA_BIN_DIR:-build}
TOOL="$BIN/library_tool"
if [ ! -x "$BIN/cascara" ] || [ ! -x "$TOOL" ]; then
  echo "$BIN/cascara or $BIN/library_tool missing — run cmake --build $BIN first"
  exit 1
fi
export BIN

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

# Fixtures: two audio files under the registered folder.
FIX="$T/music/album"
mkdir -p "$FIX" || exit 1
cp testaudio/grp_n01.mp3 testaudio/grp_n02.mp3 "$FIX/" || exit 1
FIXN=$(realpath "$FIX") || exit 1

DATA="$T/data"
CFG="$T/config"
mkdir -p "$DATA/cascara" "$CFG/cascara" || exit 1
DB="$DATA/cascara/library.db"
MIRROR="$CFG/cascara/library-folders.ini"
export XDG_DATA_HOME="$DATA" XDG_CONFIG_HOME="$CFG"
export XDG_CACHE_HOME="$T/cache" XDG_STATE_HOME="$T/state"

# The mirror seed: the file library_mirror_save() writes.
printf '[mirror]\nfolders=%s\n' "$FIXN" > "$MIRROR" || exit 1

# Seed the store too (store-level, like the library E2E's seed): a healthy
# launch takes its folder list from the store, and run A is the healthy
# launch — the mirror must NOT be replayed over a healthy store.
"$TOOL" "$DB" register "$FIX" || exit 1

fail=0

probe_run() { # label logfile
  local label="$1" log="$2"
  dbus-run-session -- bash -s "$log" "$label" <<'PROBE'
LOG="$1"; LABEL="$2"
if [ -n "${CASCARA_E2E_PULSE:-}" ]; then
  pulseaudio --daemonize=yes --exit-idle-time=-1 --load="module-null-sink" \
    >/dev/null 2>&1 || true
  sleep 1
fi
export CASCARA_STORE_PROBE=1
timeout 120 "./$BIN/cascara" > "$LOG" 2>&1
echo "$LABEL app exit: $?"
PROBE
}

recovery_asserts() { # label logfile expected_recovered
  local label="$1" log="$2" rec="$3"
  grep -q "\[store-probe\] recovered=$rec toast=.* folders=1 tracks=2" "$log" \
    || { echo "FAIL $label: probe line missing or wrong (want recovered=$rec, folders=1, tracks=2)"; cat "$log"; fail=1; }
  [ "$rec" = 0 ] || grep -q "quarantined as .*library.db.corrupt-" "$log" \
    || { echo "FAIL $label: the refused store was not quarantined"; cat "$log"; fail=1; }
}

echo "=== run A: healthy store — recovery path stays out of the way ==="
exitA=$(probe_run runA "$T/appA.log")
recovery_asserts runA "$T/appA.log" 0
grep -q "runA app exit: 0" <<<"$exitA" \
  || { echo "FAIL runA: the app did not exit cleanly: $exitA"; cat "$T/appA.log"; fail=1; }
[ -f "$DB" ] || { echo "FAIL runA: the store was never created"; fail=1; }

echo "=== run B: garbage store — refuse, quarantine, toast, rebuild, replay ==="
head -c 4096 /dev/urandom > "$DB" || exit 1
exitB=$(probe_run runB "$T/appB.log")
recovery_asserts runB "$T/appB.log" 1
grep -q "runB app exit: 0" <<<"$exitB" \
  || { echo "FAIL runB: the app did not exit cleanly: $exitB"; cat "$T/appB.log"; fail=1; }
ls "$DATA"/cascara/library.db.corrupt-* >/dev/null 2>&1 \
  || { echo "FAIL runB: no quarantine file beside the store"; fail=1; }
[ "$("$TOOL" "$DB" count)" = 2 ] \
  || { echo "FAIL runB: the rebuilt store does not carry the re-indexed tracks"; fail=1; }
"$TOOL" "$DB" list | grep -q "$(basename "$FIX")" \
  || { echo "FAIL runB: the mirrored folder was not replayed into the store"; fail=1; }

echo "=== run C: truncated store — the same cycle ==="
cp "$DB" "$T/db.bak" || exit 1
head -c 3000 "$T/db.bak" > "$DB" || exit 1
exitC=$(probe_run runC "$T/appC.log")
recovery_asserts runC "$T/appC.log" 1
grep -q "runC app exit: 0" <<<"$exitC" \
  || { echo "FAIL runC: the app did not exit cleanly: $exitC"; cat "$T/appC.log"; fail=1; }
[ "$("$TOOL" "$DB" count)" = 2 ] \
  || { echo "FAIL runC: the rebuilt store does not carry the re-indexed tracks"; fail=1; }

# The toast text is user-facing: pin it once, here, rather than in three
# places (the probe line already carries it; this pins the msgid itself).
grep -q "toast=Library store was unreadable" "$T/appB.log" \
  || { echo "FAIL runB: the recovery toast did not reach the probe"; fail=1; }

if [ "$fail" = 0 ]; then
  echo "store recovery E2E ok"
else
  echo "store recovery E2E FAILED"
  exit 1
fi
