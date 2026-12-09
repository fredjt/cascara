#!/usr/bin/env python3
"""ReplayGain fixtures for RELEASE_GOALS 0.2.0 §2 "ReplayGain".

Builds the three containers Cascara reads, each carrying the tag forms the
bullet names:

  rg_v24_rva2.mp3          RVA2 with the foobar2000 identifications: track
                           -6.00 dB / peak 0.98 and album -3.00 / 0.95. The
                           track gain must win.
  rg_v24_rva2_bareid.mp3   Same values with the bare "track"/"album"
                           identifications (the form GStreamer's id3demux
                           matches, no "ReplayGain&" prefix).
  rg_v24_rva2_albumonly.mp3  Album-only RVA2: the album fallback.
  rg_v24_rva2_boost.mp3    +6.00 dB / peak 0.99: the peak-clipping guard must
                           cap the boost to about +0.087 dB.
  rg_v24_rva2_boost_nopeak.mp3  +6.00 dB with no peak: no boost without a
                           peak tag (rgvolume's policy, mirrored).
  rg_v24_txxx_shibby.mp3   TXXX:ReplayGain "-6.5 dB / 0.98" (shibby style).
  rg_v24_txxx_legacy.mp3   TXXX:replaygain_track_gain/-track_peak plus the
                           album keys (the foobar2000 ID3v2.3 convention).
  rg_v24_txxx_legacy_nopeak.mp3  Legacy track gain with no peak key.
  rg_v24_rva2_precedence.mp3  RVA2 track -6.00 AND TXXX:ReplayGain -6.5:
                           the RVA2 frame outranks the TXXX fallback.
  rg_flac_rg.flac          FLAC VORBIS_COMMENT with the REPLAYGAIN_* keys.
  rg_ogg_rg.ogg            Ogg Vorbis comments with the same keys.

Audio is a quiet 440 Hz sine (peak ~0.1) so gain changes can be measured as
RMS ratios without clipping. Regenerable; committed like the other fixtures
(see .gitignore).
"""
import os, struct, subprocess

HERE = os.path.dirname(os.path.abspath(__file__))


def syncsafe(n):
    return bytes([(n >> 21) & 0x7F, (n >> 14) & 0x7F, (n >> 7) & 0x7F, n & 0x7F])


def run(cmd):
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL)


def id3_frames(frames, path, version, base):
    tag = b"".join(frames) + b"\x00" * 512  # padding, as most taggers write
    with open(path, "wb") as f:
        f.write(b"ID3" + bytes([version, 0, 0]) + syncsafe(len(tag)) + tag)
        with open(base, "rb") as src:
            f.write(src.read())


def text_frame(fid, text, version=4):
    body = bytes([0]) + text.encode("ascii")
    size = syncsafe(len(body)) if version >= 4 else struct.pack(">I", len(body))
    return fid.encode("ascii") + size + b"\x00\x00" + body


def txxx_frame(desc, value, version=4):
    body = bytes([0]) + desc.encode("ascii") + b"\x00" + value.encode("ascii")
    size = syncsafe(len(body)) if version >= 4 else struct.pack(">I", len(body))
    return b"TXXX" + size + b"\x00\x00" + body


def rva2_frame(ident, gain_db, peak):
    """RVA2 body: id NUL-terminated, then one master-channel (type 1) entry:
    gain as signed BE int16 of dB*512, peak_bits, then the peak as BE int16
    scaled by 2^15 (the XMMS convention)."""
    body = ident.encode("ascii") + b"\x00"
    body += bytes([1]) + struct.pack(">h", round(gain_db * 512))
    if peak:
        body += bytes([16]) + struct.pack(">H", round(peak * 32768))
    else:
        body += bytes([0])
    return b"RVA2" + syncsafe(len(body)) + b"\x00\x00" + body


# --- base audio: quiet sine so RMS ratios equal the applied gain ------------
BASE_MP3 = os.path.join(HERE, "_rg_base.mp3")
WAV = os.path.join(HERE, "_rg_base.wav")
run(["ffmpeg", "-y", "-f", "lavfi", "-i",
     "sine=r=44100:frequency=440", "-af", "volume=0.1", "-t", "2.0", WAV])
run(["ffmpeg", "-y", "-i", WAV, "-c:a", "libmp3lame", "-b:a", "64k", BASE_MP3])

TITLE = [text_frame("TIT2", "Gain Reference"),
         text_frame("TPE1", "Test Tone"),
         text_frame("TALB", "ReplayGain Fixtures")]

# --- RVA2, foobar2000 identifications ---------------------------------------
id3_frames(TITLE + [rva2_frame("ReplayGain&track", -6.0, 0.98),
                    rva2_frame("ReplayGain&album", -3.0, 0.95)],
           os.path.join(HERE, "rg_v24_rva2.mp3"), 4, BASE_MP3)

# --- RVA2, bare identifications (GStreamer id3demux form) -------------------
id3_frames(TITLE + [rva2_frame("track", -6.0, 0.98),
                    rva2_frame("album", -3.0, 0.95)],
           os.path.join(HERE, "rg_v24_rva2_bareid.mp3"), 4, BASE_MP3)

# --- RVA2, album only --------------------------------------------------------
id3_frames(TITLE + [rva2_frame("ReplayGain&album", -3.0, 0.95)],
           os.path.join(HERE, "rg_v24_rva2_albumonly.mp3"), 4, BASE_MP3)

# --- RVA2, positive gain with and without a peak -----------------------------
id3_frames(TITLE + [rva2_frame("ReplayGain&track", 6.0, 0.99)],
           os.path.join(HERE, "rg_v24_rva2_boost.mp3"), 4, BASE_MP3)
id3_frames(TITLE + [rva2_frame("ReplayGain&track", 6.0, None)],
           os.path.join(HERE, "rg_v24_rva2_boost_nopeak.mp3"), 4, BASE_MP3)

# --- TXXX: the shibby-style single frame and the legacy per-key frames -------
id3_frames(TITLE + [txxx_frame("ReplayGain", "-6.5 dB / 0.98")],
           os.path.join(HERE, "rg_v24_txxx_shibby.mp3"), 4, BASE_MP3)
id3_frames(TITLE + [txxx_frame("replaygain_track_gain", "-9.0 dB"),
                    txxx_frame("replaygain_track_peak", "0.99"),
                    txxx_frame("replaygain_album_gain", "-4.0 dB"),
                    txxx_frame("replaygain_album_peak", "0.95")],
           os.path.join(HERE, "rg_v24_txxx_legacy.mp3"), 4, BASE_MP3)
id3_frames(TITLE + [txxx_frame("replaygain_track_gain", "-9.0 dB")],
           os.path.join(HERE, "rg_v24_txxx_legacy_nopeak.mp3"), 4, BASE_MP3)

# --- RVA2 frame outranks the TXXX fallback in the same file ------------------
id3_frames(TITLE + [rva2_frame("ReplayGain&track", -6.0, 0.98),
                    txxx_frame("ReplayGain", "-6.5 dB / 0.98")],
           os.path.join(HERE, "rg_v24_rva2_precedence.mp3"), 4, BASE_MP3)

# --- Vorbis comments (FLAC block and Ogg page) -------------------------------
run(["ffmpeg", "-y", "-i", WAV, "-c:a", "flac",
     "-metadata", "REPLAYGAIN_TRACK_GAIN=-6.00 dB",
     "-metadata", "REPLAYGAIN_TRACK_PEAK=0.980000",
     "-metadata", "REPLAYGAIN_ALBUM_GAIN=-3.00 dB",
     "-metadata", "REPLAYGAIN_ALBUM_PEAK=0.950000",
     os.path.join(HERE, "rg_flac_rg.flac")])
run(["oggenc", "-q", "3", "-o", os.path.join(HERE, "rg_ogg_rg.ogg"),
     "--comment", "REPLAYGAIN_TRACK_GAIN=-6.00 dB",
     "--comment", "REPLAYGAIN_TRACK_PEAK=0.980000",
     "--comment", "REPLAYGAIN_ALBUM_GAIN=-3.00 dB",
     "--comment", "REPLAYGAIN_ALBUM_PEAK=0.950000", WAV])

for name in sorted(os.listdir(HERE)):
    if name.startswith("rg_"):
        print(name, os.path.getsize(os.path.join(HERE, name)))
