# Check the cutscene frames the runner showed (movie_<name>_<frame>.ppm, written with --dump-frames) against a reference decode with
# PyAV (FFmpeg): (1) bit-exact against the same integer BT.601 limited-range conversion applied to PyAV's YUV planes (checks demux, decode,
# frame timing and the conversion code), and (2) against FFmpeg's own swscale RGB conversion within a small tolerance (checks the formula).
#   usage: python3 tests/video_check.py <frames dir> <dir with the game's .m4v files>
import av, glob, os, re, sys, numpy as np
fdir, vdir = sys.argv[1], sys.argv[2]
def ref_rgb(y, u, v):
    u = u.repeat(2, 0).repeat(2, 1)[:y.shape[0], :y.shape[1]].astype(np.int64) - 128; v = v.repeat(2, 0).repeat(2, 1)[:y.shape[0], :y.shape[1]].astype(np.int64) - 128
    c = (y.astype(np.int64) - 16) * 76309
    r = (c + 104597 * v + 32768) >> 16; g = (c - 25675 * u - 53279 * v + 32768) >> 16; b = (c + 132201 * u + 32768) >> 16
    return np.clip(np.stack([r, g, b], -1), 0, 255).astype(np.uint8)
def read_ppm(p):
    d = open(p, 'rb').read(); hdr = d.split(b'\n', 3); w, h = map(int, hdr[1].split()); return np.frombuffer(hdr[3], np.uint8).reshape(h, w, 3)
by_movie = {}
for p in sorted(glob.glob(os.path.join(fdir, 'movie_*.ppm'))):
    m = re.match(r'movie_(.+)_(\d+)\.ppm', os.path.basename(p)); by_movie.setdefault(m.group(1), []).append((int(m.group(2)), p))
exact = total = 0; worst_sws = 0
for name, frames in by_movie.items():
    want = dict(frames); c = av.open(os.path.join(vdir, name + '.m4v'))
    for i, fr in enumerate(c.decode(video=0)):
        idx = int(round(fr.time * 30))
        if idx not in want: continue
        y = fr.to_ndarray(format='yuv420p'); h, w = fr.height, fr.width
        Y = y[:h]; U = y[h:h + h // 4].reshape(h // 2, w // 2); V = y[h + h // 4:].reshape(h // 2, w // 2)
        ours = read_ppm(want[idx]); ref = ref_rgb(Y, U, V); sws = fr.to_ndarray(format='rgb24')
        same = np.array_equal(ours, ref); exact += same; total += 1
        d = int(np.abs(ours.astype(int) - sws.astype(int)).max()); worst_sws = max(worst_sws, d)
        if not same: print(f"MISMATCH {name} frame {idx}: max diff vs reference {int(np.abs(ours.astype(int) - ref.astype(int)).max())}")
        del want[idx]
        if not want: break
    if want: print(f"{name}: no decoded frame for dumped indices {sorted(want)}")
    print(f"{name}: {len(frames) - len(want)} dumped frames checked")
print(f"{exact}/{total} frames bit-identical to the reference conversion; worst difference vs FFmpeg swscale rgb24: {worst_sws}")
