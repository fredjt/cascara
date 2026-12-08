#!/usr/bin/env python3
"""Bisect which ogg variants GStreamer/ffmpeg accept.
A: my comment packet without picture (ident+cmt on page 0)
B: picture comment with tiny image
C: original comment packet moved onto page 0 with ident"""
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

def lace(packets):
    segl, data = [], b''
    for pkt in packets:
        data += pkt
        n = len(pkt)
        while n >= 255:
            segl.append(255); n -= 255
        segl.append(n)
    return data, segl

def emit_pages(serial, granule, first_type, packets, seq):
    data, segl = lace(packets)
    out, pos, bp, cont = b'', 0, 0, False
    while pos < len(segl):
        take = segl[pos:pos + 255]
        chunk = b''
        for L in take:
            chunk += data[bp:bp + L]; bp += L
        out += page(serial, granule, 0x01 if cont else first_type, chunk, take, seq)
        seq += 1
        cont = take[-1] == 255 and bp < len(data)
        pos += len(take)
    return out, seq

d = open('cov_ogg_plain.ogg', 'rb').read()
serial = struct.unpack('<I', d[14:18])[0]
pages = []
off = 0
while off + 27 <= len(d):
    n = d[off + 26]
    segs = list(d[off + 27:off + 27 + n])
    pay = d[off + 27 + n: off + 27 + n + sum(segs)]
    pages.append((d[off + 5], segs, pay))
    off += 27 + n + sum(segs)

ident = pages[0][2]
s1 = pages[1][1]
pay1 = pages[1][2]
cmt_orig = pay1[:s1[0]]
setup = pay1[s1[0]:]

def audio_tail(start_seq):
    off2 = 0
    for i in range(2):
        n = d[off2 + 26]
        off2 += 27 + n + sum(d[off2 + 27:off2 + 27 + n])
    tail, seq = b'', start_seq
    while off2 + 27 <= len(d):
        n = d[off2 + 26]
        segs = list(d[off2 + 27:off2 + 27 + n])
        pay = d[off2 + 27 + n: off2 + 27 + n + sum(segs)]
        granule = struct.unpack('<q', d[off2 + 6:off2 + 14])[0]
        tail += page(serial, granule, d[off2 + 5], pay, segs, seq)
        seq += 1
        off2 += 27 + n + sum(segs)
    return tail, seq

def build(cmt, fname):
    out, seq = emit_pages(serial, 0, 0x02, [ident, cmt, setup], 0)
    tail, _ = audio_tail(seq)
    open(fname, 'wb').write(out + tail)
    print('wrote', fname, len(out + tail), 'bytes (cmt', len(cmt), ')')

def comment(entries, vendor=b'bisect'):
    c = b'\x03vorbis' + struct.pack('<I', len(vendor)) + vendor
    c += struct.pack('<I', len(entries))
    for kv in entries:
        c += struct.pack('<I', len(kv)) + kv
    c += b'\x01'  # Vorbis comment header terminator
    return c

build(comment([b'TITLE=Nopic', b'ARTIST=Bisect']), 'ogg_varA_nopic.ogg')

bmp = open('cover_blue.bmp', 'rb').read()
bw, bh = struct.unpack('<ii', bmp[18:26])
pic = (struct.pack('>I', 3) + struct.pack('>I', 12) + b'image/bmp'
       + struct.pack('>I', 0) + struct.pack('>iiii', bw, bh, 24, 0)
       + struct.pack('>I', len(bmp)) + bmp)
mbp = base64.b64encode(pic).decode()
build(comment([b'TITLE=Pic', b'ARTIST=Bisect',
               ('METADATA_BLOCK_PICTURE=' + mbp).encode()]), 'ogg_varB_pic.ogg')

build(cmt_orig, 'ogg_varC_origcmt.ogg')
