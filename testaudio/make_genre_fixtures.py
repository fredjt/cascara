#!/usr/bin/env python3
"""Genre-field fixtures for the RELEASE_GOALS 0.3.0 §1 "Genre field"
validation plan.

Every shape an ID3v2 TCON carries in the wild, plus the Vorbis GENRE key:

  gen_v23_num.mp3    ID3v2.3, bare numeric reference "16" (Latin-1)
  gen_v24_paren.mp3  ID3v2.4, parenthesized "(17)" in a UTF-16 (BOM) frame
  gen_v24_text.mp3   ID3v2.4, free text "Vaporwave" — deliberately NOT in
                     the ID3v1 table, so pass-through is distinguishable
  gen_v24_refs.mp3   ID3v2.4, stacked refs "(17)(12)Rock" — the trailing
                     name duplicates ref 17, exercising de-duplication
  gen_v24_rx.mp3     ID3v2.4, ID3v1.1 single-letter reference "RX"
  gen_v24_oob.mp3    ID3v2.4, out-of-table number "200" (192..255 read
                     back empty — no "Unknown" noise in the UI)
  gen_v24_big.mp3    ID3v2.4, above-table number "300" (verbatim, as mutagen)
  gen_ogg_genre.ogg  Vorbis comment GENRE=Dubstep
  gen_flac_genre.flac FLAC VORBIS_COMMENT GENRE=16 — numeric on purpose:
                     Vorbis GENRE is taken verbatim, never table-mapped

Expected reader output (asserted by testaudio/test_genre.cpp):
  Reggae / Rock / Vaporwave / "Rock; Other" / Remix / "" / "300" /
  Dubstep / "16"

Regenerable; the fixtures themselves are committed (see .gitignore).
"""
import os, struct, subprocess

HERE = os.path.dirname(os.path.abspath(__file__))
WAV = os.path.join(HERE, "_genre_base.wav")
MP3 = os.path.join(HERE, "_genre_base.mp3")


def run(cmd):
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL)


def syncsafe(n):
    return bytes([(n >> 21) & 0x7F, (n >> 14) & 0x7F, (n >> 7) & 0x7F,
                  n & 0x7F])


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
        f.write(b"ID3" + bytes([version, 0, 0]) + syncsafe(len(tag)) + tag)
        with open(MP3, "rb") as src:
            f.write(src.read())


# --- base audio ---------------------------------------------------------------
run(["ffmpeg", "-y", "-f", "lavfi", "-i", "anullsrc=r=44100:cl=mono",
     "-t", "1.5", WAV])
run(["ffmpeg", "-y", "-i", WAV, "-c:a", "libmp3lame", "-b:a", "64k", MP3])

# --- ID3v2: every TCON shape --------------------------------------------------
id3(os.path.join(HERE, "gen_v23_num.mp3"), [
    frame("TIT2", "Genre One", 3),
    frame("TCON", "16", 3),
], version=3)

id3(os.path.join(HERE, "gen_v24_paren.mp3"), [
    frame("TIT2", "Genre Two", 4),
    frame("TCON", "(17)", 4, encoding=1),  # UTF-16 with BOM
], version=4)

id3(os.path.join(HERE, "gen_v24_text.mp3"), [
    frame("TIT2", "Genre Three", 4),
    frame("TCON", "Vaporwave", 4),
], version=4)

id3(os.path.join(HERE, "gen_v24_refs.mp3"), [
    frame("TIT2", "Genre Four", 4),
    frame("TCON", "(17)(12)Rock", 4),
], version=4)

id3(os.path.join(HERE, "gen_v24_rx.mp3"), [
    frame("TIT2", "Genre Five", 4),
    frame("TCON", "RX", 4),
], version=4)

id3(os.path.join(HERE, "gen_v24_oob.mp3"), [
    frame("TIT2", "Genre Six", 4),
    frame("TCON", "200", 4),
], version=4)

id3(os.path.join(HERE, "gen_v24_big.mp3"), [
    frame("TIT2", "Genre Seven", 4),
    frame("TCON", "300", 4),
], version=4)

# --- Vorbis GENRE: verbatim, never table-mapped --------------------------------
run(["oggenc", "-Q", "-o", os.path.join(HERE, "gen_ogg_genre.ogg"),
     "--comment", "TITLE=Genre Eight",
     "--comment", "GENRE=Dubstep", WAV])

run(["flac", "-f", "-o", os.path.join(HERE, "gen_flac_genre.flac"), WAV,
     "-T", "TITLE=Genre Nine",
     "-T", "GENRE=16"])  # numeric on purpose: must read back "16", not "Reggae"

# --- cleanup intermediates ------------------------------------------------------
os.remove(WAV)
os.remove(MP3)
print("genre fixtures written to", HERE)
