#!/usr/bin/env python3
"""Scale fixture library for the RELEASE_GOALS 0.4.0 §4 "Scale & robustness
pass".

Builds a generated library of tagged MP3s — the shape the cold-index
benchmark measures against: N tracks spread over artist/album folders with
real ID3v2.3 text frames (the same frame writer make_album_fixtures.py
uses), so the bench exercises metadata.cpp's tag reader and library.c's
upsert path on files that look like a tagged collection, not bare blobs.

Layout:  <dir>/<artist-slug>/<album-slug>/<NN> - <title>.mp3
Counts:  --count tracks (default 5000, the DoD's "5k tracks" warm-start
         target), round-robin over 48 artists x 2-4 albums each.
Provenance: seeded (random.Random(--seed), default fixed) and ffmpeg-made
         base audio, so a rerun is byte-identical and the numbers in the
         commit message are reproducible. The directory is generated, not
         committed (tests/ keeps the generator, like testaudio/ keeps the
         make_*.py fixtures' provenance).

Usage: make_fixture_library.py <dir> [--count N] [--seed S]
"""
import argparse, os, random, struct, subprocess, sys

FIRST = ["Ada", "Bo", "Cass", "Dun", "Eli", "Fen", "Gus", "Hal", "Iris",
         "Jae", "Kit", "Lor", "Mio", "Ned", "Ora", "Pip", "Quin", "Rue",
         "Sol", "Tam", "Una", "Vic", "Wes", "Xan", "Yale", "Zed"]
LAST = ["Verity", "Ashford", "Brook", "Cinder", "Dunmore", "Eaves",
        "Farrow", "Gallows", "Hale", "Ives", "Kestrel", "Lark", "Merrick",
        "North", "Osgood", "Pemberton", "Quill", "Rooke", "Sable", "Thorne",
        "Underwood", "Vance", "Wick", "Yarrow", "Zane"]
ADJ = ["Amber", "Bitter", "Copper", "Distant", "Electric", "Falling",
       "Golden", "Hollow", "Iron", "Quiet", "Restless", "Silver", "Tender",
       "Violet", "Wandering", "Winter"]
NOUN = ["Bus", "Field", "Garden", "Hour", "Island", "Journal", "Kitchen",
        "Letter", "Machine", "Night", "Orchard", "Paper", "Radio", "Street",
        "Train", "Voice"]
GENRES = ["Ambient", "Blues", "Chamber", "Electronic", "Folk", "Jazz",
          "Metal", "Pop", "Post-rock", "Soul", "Spoken word", "Techno"]


def syncsafe(n):
    return bytes([(n >> 21) & 0x7F, (n >> 14) & 0x7F, (n >> 7) & 0x7F,
                  n & 0x7F])


def frame(fid, text, version=3):
    """One ID3v2.3 text frame: Latin-1, plain big-endian size."""
    body = bytes([0]) + text.encode("iso-8859-1")
    size = struct.pack(">I", len(body))
    return fid.encode("ascii") + size + b"\x00\x00" + body


def id3_bytes(frames):
    tag = b"".join(frames) + b"\x00" * 512
    return b"ID3" + bytes([3, 0, 0]) + syncsafe(len(tag)) + tag


def slug(s):
    return "".join(c for c in s.lower() if c.isalnum())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dir")
    ap.add_argument("--count", type=int, default=5000)
    ap.add_argument("--seed", type=int, default=20261223)
    a = ap.parse_args()
    rnd = random.Random(a.seed)

    # Base audio, once: ffmpeg like every make_*.py fixture generator.
    base_wav = os.path.join(a.dir, "_base.wav")
    base_mp3 = os.path.join(a.dir, "_base.mp3")
    os.makedirs(a.dir, exist_ok=True)
    subprocess.run(["ffmpeg", "-y", "-f", "lavfi",
                    "-i", "anullsrc=r=44100:cl=mono", "-t", "0.3", base_wav],
                   check=True, stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL)
    subprocess.run(["ffmpeg", "-y", "-i", base_wav, "-c:a", "libmp3lame",
                    "-b:a", "32k", base_mp3], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    base = open(base_mp3, "rb").read()

    # Artists and their albums, then the track plan round-robin.
    artists = []
    used = set()
    while len(artists) < 48:
        name = "%s %s" % (rnd.choice(FIRST), rnd.choice(LAST))
        if name in used:
            continue
        used.add(name)
        albums = ["%s %s" % (rnd.choice(ADJ), rnd.choice(NOUN))
                  for _ in range(rnd.choice([2, 3, 4]))]
        artists.append((name, sorted(set(albums))))

    # spread the count over albums evenly-ish
    plan = []  # (artist, album, index-in-album, total-in-album)
    albums_flat = []
    for artist, albums in artists:
        for al in albums:
            albums_flat.append((artist, al))
    rnd.shuffle(albums_flat)
    totals = {al: 0 for _, al in albums_flat}
    i = 0
    for _ in range(a.count):
        artist, album = albums_flat[i % len(albums_flat)]
        totals[album] += 1
        i += 1
    seen = {}
    for n in range(a.count):
        artist, album = albums_flat[n % len(albums_flat)]
        k = seen.get(album, 0) + 1
        seen[album] = k
        title = "%s %s" % (rnd.choice(ADJ), rnd.choice(NOUN))
        plan.append((artist, album, k, totals[album], title))

    written = 0
    for n, (artist, album, k, total, title) in enumerate(plan):
        genre = GENRES[(n + a.seed) % len(GENRES)]
        year = str(1994 + (n * 7 + a.seed) % 31)
        frames = [frame("TIT2", "%03d %s" % (n + 1, title)),
                  frame("TPE1", artist), frame("TALB", album),
                  frame("TPE2", artist),
                  frame("TRCK", "%d/%d" % (k, total)),
                  frame("TCON", genre), frame("TYER", year)]
        d = os.path.join(a.dir, slug(artist), slug(album))
        os.makedirs(d, exist_ok=True)
        with open(os.path.join(d, "%03d - %s.mp3" % (k, slug(title))), "wb")\
                as f:
            f.write(id3_bytes(frames))
            f.write(base)
        written += 1

    os.remove(base_wav)
    print("fixture library: %d files, %d artists, %d albums under %s"
          % (written, len(artists), len(albums_flat), a.dir))
    return 0


if __name__ == "__main__":
    sys.exit(main())
