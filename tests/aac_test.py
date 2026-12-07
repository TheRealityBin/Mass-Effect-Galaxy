# Compare the runner's AAC path (caf.h packet table + AudioDecoder, priming/remainder trimmed) with FFmpeg via PyAV, sample by sample.
#   usage: python3 tests/aac_test.py <aac_test binary> <dir with MUS_*.caf>
import av, glob, os, subprocess, sys, numpy as np
exe, d = sys.argv[1], sys.argv[2]; ok = 0; files = sorted(glob.glob(os.path.join(d, 'MUS_*.caf')))
print('PyAV FFmpeg:', av.library_versions.get('libavcodec'))
for fn in files:
    subprocess.run([exe, fn, '/tmp/ours.f32'], check=True, stderr=subprocess.DEVNULL)
    ours = np.fromfile('/tmp/ours.f32', dtype=np.float32)
    c = av.open(fn); s = c.streams.audio[0]; ctx = av.CodecContext.create('aac', 'r'); ctx.extradata = s.codec_context.extradata
    ctx.sample_rate = 32000; ctx.layout = 'stereo'
    chunks = []
    for p in c.demux(s):
        if not p.size: continue
        for fr in ctx.decode(av.Packet(bytes(p))): chunks.append(fr.to_ndarray().T.reshape(-1))   # fltp -> interleaved
    ref = np.concatenate(chunks)
    import struct; raw = open(fn,'rb').read(); i = raw.index(b'pakt'); prim, rem = struct.unpack('>ii', raw[i+12+16:i+12+24])
    ref = ref[prim*2: len(ref) - rem*2]
    same_len = len(ref) == len(ours); diff = float(np.max(np.abs(ref - ours))) if same_len else float('nan')
    good = same_len and diff == 0.0; ok += good
    print(f"{'OK ' if good else 'BAD'} {os.path.basename(fn)}: {len(ours)//2} frames (ref {len(ref)//2}), max |diff| {diff:g}, peak {float(np.max(np.abs(ref))):.3f}")
print(f"{ok}/{len(files)} bit-identical")
