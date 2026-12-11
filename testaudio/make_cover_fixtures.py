#!/usr/bin/env python3
"""Build the cover-art fixtures for test_coverwrite (RELEASE_GOALS 0.3.0
§2 "Cover-art management"): cover_png.png and cover_jpg.jpg, both 64x48.

The PNG is hand-built (zlib + CRC32 from the stdlib, no dependencies); the
JPEG is encoded by ffmpeg's mjpeg encoder, the same tool that produced
alb_opus.ogg. The tests need real images with parseable dimensions — the
writer embeds the bytes as-is but must fill the FLAC picture structure's
width/height/depth from the image headers, and mutagen/ffprobe verify the
resulting tags against third-party parsers.
"""
import struct, zlib, subprocess, sys, os

W, H = 64, 48

def chunk(tag, data):
    return (struct.pack(">I", len(data)) + tag + data
            + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF))

# RGB scanlines: a two-tone diagonal so the IDAT does not compress to nothing.
raw = b""
for y in range(H):
    raw += b"\x00"  # filter: none
    for x in range(W):
        raw += bytes((0x33, 0x66, 0xCC) if (x + y) % 2 == 0
                     else (0xEE, 0xAA, 0x22))
png = (b"\x89PNG\r\n\x1a\n"
       + chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 2, 0, 0, 0))
       + chunk(b"IDAT", zlib.compress(raw, 9))
       + chunk(b"IEND", b""))
open("cover_png.png", "wb").write(png)
print("cover_png.png", len(png), "bytes")

subprocess.run(["ffmpeg", "-y", "-loglevel", "error", "-f", "lavfi",
                "-i", "color=c=0x3366cc:size=64x48", "-frames:v", "1",
                "-q:v", "5", "cover_jpg.jpg"], check=True)
print("cover_jpg.jpg", os.path.getsize("cover_jpg.jpg"), "bytes")
