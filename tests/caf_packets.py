# Compare runner/caf.h's packet table + AudioSpecificConfig with FFmpeg's CAF demuxer (PyAV) on every MUS_*.caf.
#   usage: python3 tests/caf_packets.py <caf_packets binary> <dir with MUS_*.caf>
import av, glob, os, subprocess, sys
exe, d = sys.argv[1], sys.argv[2]
files = sorted(glob.glob(os.path.join(d, 'MUS_*.caf')))
out = subprocess.run([exe] + files, capture_output=True, text=True).stdout.split('\n')
ours, cur = {}, None
for line in out:
    if line.startswith('FILE '): f = line.split(); cur = f[1]; ours[cur] = {'hdr': f[2:]}
    elif line.startswith('ASC '): ours[cur]['asc'] = line[4:].strip()
    elif line.startswith('SIZES'): ours[cur]['sizes'] = [int(x) for x in line.split()[1:]]
ok = 0
for fn in files:
    c = av.open(fn); s = c.streams.audio[0]
    ref = [p.size for p in c.demux(s) if p.size]
    asc = (s.codec_context.extradata or b'').hex()
    o = ours.get(fn, {}); good = o.get('sizes') == ref and o.get('asc') == asc
    ok += good
    print(f"{'OK ' if good else 'BAD'} {os.path.basename(fn)}: {len(ref)} packets, ASC {asc} (ours {o.get('asc')}), pakt {' '.join(o.get('hdr', []))}")
print(f"{ok}/{len(files)} match")
sys.exit(0 if ok == len(files) else 1)
