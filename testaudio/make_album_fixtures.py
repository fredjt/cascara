#!/usr/bin/env python3
"""Album-tag fixtures for the RELEASE_GOALS §2 "Album column / grouping"
validation plan.

Builds the three containers Cascara reads, with the frames/keys a tagger
actually writes (MusicBrainz Picard mapping):

  alb_v23.mp3   ID3v2.3, plain big-endian frame sizes, Latin-1 text
  alb_v24.mp3   ID3v2.4, sync-safe frame sizes, one UTF-16 text frame
  alb_ogg.ogg   Vorbis comments (ALBUM / ALBUMARTIST / TRACKNUMBER / ...)
  alb_flac.flac FLAC VORBIS_COMMENT block with the same keys

plus a set for the grouping view itself (album "Night Bus" with tracks
1/2/3/10, one of them carrying no TPE2, plus an untagged-album track).

Regenerable; the directory is not committed (see .gitignore).
"""
import os, struct, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))


def syncsafe(n):
    return bytes([(n >> 21) & 0x7F, (n >> 14) & 0x7F, (n >> 7) & 0x7F, n & 0x7F])


def frame(fid, text, version, encoding=0):
    """One ID3v2 text frame. v2.4 sizes are sync-safe, v2.3 plain BE."""
    if encoding in (1, 2):
        body = bytes([encoding]) + b"\xff\xfe" + text.encode("utf-16-le")
    else:
        body = bytes([encoding]) + text.encode("iso-8859-1")
    size = syncsafe(len(body)) if version >= 4 else struct.pack(">I", len(body))
    return fid.encode("ascii") + size + b"\x00\x00" + body


def id3(path, frames, version):
    tag = b"".join(frames) + b"\x00" * 1024  # padding, as most taggers write
    with open(path, "wb") as f:
        # Header: magic, major version, revision, flags, then the
        # syncsafe size of everything after the 10-byte header.
        f.write(b"ID3" + bytes([version, 0, 0]) + syncsafe(len(tag)) + tag)
        with open(BASE_MP3, "rb") as src:
            f.write(src.read())


def run(cmd):
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


# --- base audio -------------------------------------------------------------
BASE_MP3 = os.path.join(HERE, "_base.mp3")
WAV = os.path.join(HERE, "_base.wav")
run(["ffmpeg", "-y", "-f", "lavfi", "-i", "anullsrc=r=44100:cl=mono",
     "-t", "1.5", WAV])
run(["ffmpeg", "-y", "-i", WAV, "-c:a", "libmp3lame", "-b:a", "64k", BASE_MP3])

# --- ID3v2.3 (Latin-1, plain BE sizes) --------------------------------------
id3(os.path.join(HERE, "alb_v23.mp3"), [
    frame("TIT2", "Long Way Round", 3),
    frame("TPE1", "The Testtones", 3),
    frame("TALB", "Blue Skies", 3),
    frame("TPE2", "Testtones, The", 3),
    frame("TRCK", "3/12", 3),
    frame("TPOS", "1", 3),
    frame("TYER", "2019", 3),
], version=3)

# --- ID3v2.4 (sync-safe sizes, one UTF-16 frame) ----------------------------
id3(os.path.join(HERE, "alb_v24.mp3"), [
    frame("TIT2", "Café del Mar", 4, encoding=0),
    frame("TPE1", "Iberia Ensemble", 4, encoding=0),
    frame("TALB", "Mediterráneo", 4, encoding=1),   # UTF-16 with BOM
    frame("TPE2", "Ensemble Ibérico", 4, encoding=1),
    frame("TRCK", "10", 4, encoding=0),
    frame("TPOS", "2/3", 4, encoding=0),
    frame("TDRC", "2021-05-04", 4, encoding=0),
], version=4)

# --- OGG Vorbis -------------------------------------------------------------
run(["oggenc", "-Q", "-o", os.path.join(HERE, "alb_ogg.ogg"),
     "--comment", "TITLE=Night Bus Reprise",
     "--comment", "ARTIST=The Testtones",
     "--comment", "ALBUM=Night Bus",
     "--comment", "ALBUMARTIST=The Testtones",
     "--comment", "TRACKNUMBER=10/12",
     "--comment", "DISCNUMBER=2",
     "--comment", "DATE=2020", WAV])

# --- FLAC -------------------------------------------------------------------
run(["flac", "-f", "-o", os.path.join(HERE, "alb_flac.flac"), WAV,
     "-T", "TITLE=Night Bus Reprise",
     "-T", "ARTIST=The Testtones",
     "-T", "ALBUM=Night Bus",
     "-T", "ALBUMARTIST=The Testtones",
     "-T", "TRACKNUMBER=10/12",
     "-T", "DISCNUMBER=2",
     "-T", "DATE=2020"])

# --- grouping fixtures ------------------------------------------------------
# Album "Night Bus": tracks 1, 2, 3, 10. Track 3 carries no TPE2 on purpose
# (its track artist is the album artist, so the group must not split).
GROUP = [
    ("grp_n01.mp3", "First Stop", "1", True),
    ("grp_n02.mp3", "Second Stop", "2", True),
    ("grp_n03_noalbumartist.mp3", "Third Stop", "3", False),
    ("grp_n10.mp3", "Tenth Stop", "10", True),
]
for name, title, track, with_aa in GROUP:
    frames = [
        frame("TIT2", title, 4),
        frame("TPE1", "The Testtones", 4),
    ]
    if with_aa:
        frames.insert(2, frame("TPE2", "The Testtones", 4))
    frames += [
        frame("TALB", "Night Bus", 4),
        frame("TRCK", track, 4),
        frame("TDRC", "2020", 4),
    ]
    id3(os.path.join(HERE, name), frames, version=4)

# An album with a different artist and a two-disc layout.
id3(os.path.join(HERE, "grp_d01.mp3"), [
    frame("TIT2", "Deep Blue", 4),
    frame("TPE1", "Flac Trio", 4),
    frame("TPE2", "Flac Trio", 4),
    frame("TALB", "Deep Blue", 4),
    frame("TPOS", "1", 4),
    frame("TRCK", "1", 4),
], version=4)
id3(os.path.join(HERE, "grp_d02.mp3"), [
    frame("TIT2", "Deeper Blue", 4),
    frame("TPE1", "Flac Trio", 4),
    frame("TPE2", "Flac Trio", 4),
    frame("TALB", "Deep Blue", 4),
    frame("TPOS", "2", 4),
    frame("TRCK", "4", 4),
], version=4)

for tmp in (BASE_MP3, WAV):
    os.remove(tmp)
print("wrote album fixtures to", HERE)
