#!/usr/bin/env python3
"""Compare runner/caf.h's IMA4 decoder against FFmpeg's adpcm_ima_qt codec, sample for sample, on real game assets.
The CAF container is parsed here independently and raw packets go straight to FFmpeg's *codec* (its CAF demuxer rejects some of these files)."""
import glob, struct, subprocess, sys, numpy as np, av

def read_caf(path):
    d = open(path, 'rb').read(); off = 8; desc = data = None
    while off + 12 <= len(d):
        t = d[off:off+4]; sz = struct.unpack('>q', d[off+4:off+12])[0]
        if sz < 0: sz = len(d) - off - 12
        if t == b'desc': desc = struct.unpack('>d4sIIIII', d[off+12:off+44])
        if t == b'data': data = d[off+12+4:off+12+sz]
        off += 12 + sz
    return desc, data


def ext80(rate):                                  # IEEE 754 80-bit extended, as AIFF stores the sample rate
    import math
    e = int(math.floor(math.log2(rate))); mant = int(rate * 2 ** (63 - e))
    return struct.pack('>HQ', 16383 + e, mant)

def ffmpeg_decode_ima4(data, rate, ch):
    """Wrap raw IMA4 packets in a minimal AIFC file and let FFmpeg decode it (independent of our decoder AND of FFmpeg's CAF demuxer)."""
    packets = len(data) // (34 * ch); data = data[:packets * 34 * ch]
    comm = struct.pack('>hIh', ch, packets * 64, 16) + ext80(rate) + b'ima4' + b'\x0eIMA 4:1\x00\x00\x00\x00\x00\x00'[:15]
    comm = struct.pack('>hIh', ch, packets * 64, 16) + ext80(rate) + b'ima4' + bytes([4]) + b'ima4' + b'\x00' * 0
    comm += b'\x00' * (len(comm) % 2)
    ssnd = struct.pack('>II', 0, 0) + data
    body = b'AIFC' + b'FVER' + struct.pack('>II', 4, 0xA2805140) + b'COMM' + struct.pack('>I', len(comm)) + comm \
         + b'SSND' + struct.pack('>I', len(ssnd)) + ssnd + (b'\x00' if len(ssnd) % 2 else b'')
    open('/tmp/ref.aifc', 'wb').write(b'FORM' + struct.pack('>I', len(body)) + body)
    c = av.open('/tmp/ref.aifc'); s = c.streams.audio[0]
    return np.concatenate([fr.to_ndarray().reshape(-1) for fr in c.decode(s)]).astype('<i2')

exe, root = sys.argv[1], sys.argv[2]
files = sorted(glob.glob(root + '/**/*.caf', recursive=True)); ok = bad = skipped = 0; worst = 0
for f in files:
    desc, data = read_caf(f)
    if desc[1] != b'ima4': skipped += 1; continue
    r = subprocess.run([exe, f, '/tmp/ours.pcm'], capture_output=True, text=True)
    if r.returncode: print("FAIL", f, r.stderr.strip()); bad += 1; continue
    ours = np.fromfile('/tmp/ours.pcm', dtype='<i2')
    ref = ffmpeg_decode_ima4(data, int(desc[0]), desc[5])
    n = min(len(ours), len(ref)); d = int(np.abs(ours[:n].astype(int) - ref[:n].astype(int)).max()) if n else 0; worst = max(worst, d)
    if d == 0 and len(ours) == len(ref): ok += 1
    else: bad += 1; print(f"DIFF {f}: ours={len(ours)} ref={len(ref)} maxdiff={d}")
print(f"IMA4 identical to FFmpeg: {ok}/{ok+bad} files (not IMA4, skipped: {skipped}; mismatches: {bad}; worst sample difference: {worst})")
