#!/usr/bin/env python3
"""Build cov_ogg.ogg: cov_ogg_plain.ogg with its Vorbis comment packet
replaced by one carrying METADATA_BLOCK_PICTURE (base64 FLAC picture of
cover_blue.bmp). Header pages are re-laced; audio pages are untouched.
This machine's gdk-pixbuf has no PNG/JPEG loader, so BMP is the fixture
format; the reader is format-agnostic."""
import base64, struct

CRCT = []
for i in range(256):
    r = i << 24
    for _ in range(8):
        r = ((r << 1) ^ 0x04c11db7) if r & 0x80000000 else r << 1
        r &= 0xffffffff
    CRCT.append(r)

def ogg_crc(data):
    crc = 0
    for b in data:
        crc = ((crc << 8) & 0xffffffff) ^ CRCT[((crc >> 24) ^ b) & 0xff]
    return crc

def page(serial, granule, htype, payload, segs, seq):
    hdr = (b'OggS' + bytes([0, htype]) + struct.pack('<qII', granule, serial, seq)
           + struct.pack('<I', 0) + bytes([len(segs)]) + bytes(segs))
    p = hdr + payload
    c = ogg_crc(p)
    return p[:22] + struct.pack('<I', c) + p[26:]

d = open('cov_ogg_plain.ogg', 'rb').read()
serial = struct.unpack('<I', d[14:18])[0]

# walk pages into (htype, segs, payload)
pages = []
off = 0
while off + 27 <= len(d):
    n = d[off + 26]
    segs = list(d[off + 27:off + 27 + n])
    pay = d[off + 27 + n: off + 27 + n + sum(segs)]
    pages.append((d[off + 5], segs, pay))
    off += 27 + n + sum(segs)

# page 0 = ident; page 1 = comment packet + setup header packet
ident = pages[0][2]
segs1 = pages[1][1]
pay1 = pages[1][2]
assert segs1[0] < 255
cmt_old_len = segs1[0]
setup = pay1[cmt_old_len:]
assert setup[:7] == b'\x05vorbis'
audio_pages = pages[2:]

bmp = open('cover_blue.bmp', 'rb').read()
w, h = struct.unpack('<ii', bmp[18:26])
mime = b'image/bmp'
pic = (struct.pack('>I', 3) + struct.pack('>I', len(mime)) + mime
       + struct.pack('>I', 0) + struct.pack('>iiii', w, h, 24, 0)
       + struct.pack('>I', len(bmp)) + bmp)
mbp = base64.b64encode(pic).decode()
cmt = (b'\x03vorbis' + struct.pack('<I', 9) + b'fakeworks'
       + struct.pack('<I', 3))
for kv in (b'TITLE=Blue Horizon', b'ARTIST=BMP Ensemble',
           b'METADATA_BLOCK_PICTURE=' + mbp.encode()):
    cmt += struct.pack('<I', len(kv)) + kv
cmt += b'\x01'  # Vorbis comment header terminator

# re-lace [cmt, setup] into pages of <=255 segments, continuation when split
segl, data = [], b''
for pkt in (cmt, setup):
    data += pkt
    n = len(pkt)
    while n >= 255:
        segl.append(255); n -= 255
    segl.append(n)

out = page(serial, 0, 0x02, ident, [len(ident)], 0)
pos = bp = 0
cont = False
seq = 1
while pos < len(segl):
    take = segl[pos:pos + 255]
    chunk = b''
    for L in take:
        chunk += data[bp:bp + L]; bp += L
    out += page(serial, 0, 0x01 if cont else 0x00, chunk, take, seq)
    seq += 1
    cont = take[-1] == 255 and bp < len(data)
    pos += len(take)

for htype, segs, pay in audio_pages:
    granule = 0  # recomputed below from original bytes
    out += b''  # placeholder; real granule taken from original page
    break
# audio pages: copy original bytes, re-sequencing by rebuilding header
seq = seq
off = 0
for i in range(2):  # skip ident+comment/setup pages
    n = d[off + 26]
    off += 27 + n + sum(d[off + 27:off + 27 + n])
while off + 27 <= len(d):
    n = d[off + 26]
    segs = list(d[off + 27:off + 27 + n])
    pay = d[off + 27 + n: off + 27 + n + sum(segs)]
    granule = struct.unpack('<q', d[off + 6:off + 14])[0]
    out += page(serial, granule, d[off + 5], pay, segs, seq)
    seq += 1
    off += 27 + n + sum(segs)

open('cov_ogg.ogg', 'wb').write(out)
print('wrote cov_ogg.ogg', len(out), 'bytes; comment', len(cmt), 'setup', len(setup))
