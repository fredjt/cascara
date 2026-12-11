#!/usr/bin/env python3
"""Crossfade E2E fixtures for RELEASE_GOALS 0.3.0 §4 (tests/crossfade_e2e.sh).

Three 8-second *silent* stereo MP3s (44.1 kHz, 64 kbps). The fade machinery
is position-driven, so the content is irrelevant — what matters is that each
fixture plays for a known, generous duration and then hits EOS. 8 s (not the
~1.5 s of an earlier draft) is deliberate: the E2E also runs in the sanitizer
job, where EOS bus handling is measurably late (~0.5 s under ASan); short
fixtures let the incoming track reach its end before the hand-over runs, and
the second transition then falls back to plain gapless (caught by CI,
2026-12-11). Silence keeps the run deterministic and inaudible; the script
seeds volume=0.0 anyway.

Regenerable: ffmpeg anullsrc -> libmp3lame. Byte-identity across ffmpeg
versions is not guaranteed (encoder tag/version), but duration, channels and
the silence are what the tests rely on.
"""
import hashlib, os, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
FIXTURES = ["xfade_a.mp3", "xfade_b.mp3", "xfade_c.mp3"]


def main():
    for name in FIXTURES:
        out = os.path.join(HERE, name)
        cmd = [
            "ffmpeg", "-y", "-v", "error",
            "-f", "lavfi", "-i", "anullsrc=r=44100:cl=stereo",
            "-t", "8", "-c:a", "libmp3lame", "-b:a", "64k", out,
        ]
        subprocess.run(cmd, check=True)
        digest = hashlib.md5(open(out, "rb").read()).hexdigest()
        print(f"{name}: {os.path.getsize(out)} bytes, md5 {digest}")


if __name__ == "__main__":
    main()
