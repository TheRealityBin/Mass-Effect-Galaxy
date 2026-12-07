# Check what an AudioQueue actually output (MEG_AQ_DUMP=dir) against the reference decode of the track (FFmpeg via PyAV, priming and
# remainder trimmed): pass 1 must be identical, and each loop pass must line up with the track again.
#   usage: python3 tests/aq_dump_check.py dir/queue_1.f32 path/to/MUS_X.caf
import av, struct, sys, numpy as np
dump, fn = sys.argv[1], sys.argv[2]
ours = np.fromfile(dump, dtype=np.float32).reshape(-1, 2)
c = av.open(fn); s = c.streams.audio[0]; ctx = av.CodecContext.create('aac', 'r'); ctx.extradata = s.codec_context.extradata
ctx.sample_rate = 32000; ctx.layout = 'stereo'
ref = np.concatenate([fr.to_ndarray().T for p in c.demux(s) if p.size for fr in ctx.decode(av.Packet(bytes(p)))])
raw = open(fn, 'rb').read(); i = raw.index(b'pakt'); prim, rem = struct.unpack('>ii', raw[i+28:i+36])
ref = ref[prim:len(ref) - rem]; N = len(ref)
print(f"queue output {len(ours)} frames = {len(ours)/32000:.2f} s; track {N} frames = {N/32000:.2f} s")
p1 = ours[:N]; print(f"pass 1: {'IDENTICAL' if len(p1) == N and np.array_equal(p1, ref) else 'DIFFERENT'} (max |diff| {np.max(np.abs(p1 - ref[:len(p1)])):g})")
k = 1
while len(ours) > k * N:
    seg = ours[k*N:(k+1)*N]; m = len(seg); d = np.abs(seg - ref[:m]).max(axis=1)
    first_exact = int(np.argmax(d == 0)) if (d == 0).any() else -1
    tail_ok = np.array_equal(seg[4096:], ref[4096:m])
    print(f"loop pass {k+1}: {m} frames; differs only in the first {first_exact} frames (decoder overlap state carried over the loop point); "
          f"from frame 4096 on: {'IDENTICAL' if tail_ok else 'DIFFERENT'}; max |diff| in the head {d[:4096].max():.4f}")
    k += 1
