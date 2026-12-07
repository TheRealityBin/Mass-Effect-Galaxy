#!/usr/bin/env python3
"""Generate the lifter's inputs from the user's own copy of the game, so the repository ships no data derived from it.

  function_manifest.csv  addr,size,thumb,category,source,symbol,demangled   (from the binary's STABS debug symbols)
  imports.csv            stub_addr,symbol,group,action                       (from __symbol_stub4 + the indirect symbol table)

usage: python3 tools/gen_manifest.py <MEGalaxy Mach-O> <out dir>
The lifter needs only addr/size/thumb/symbol (manifest) and stub_addr/symbol (imports); the other columns are informational.
"""
import csv, os, shutil, struct, subprocess, sys

N_STAB, N_TYPE, N_SECT, N_EXT = 0xE0, 0x0E, 0x0E, 0x01
N_FUN, N_SO, N_OSO = 0x24, 0x64, 0x66
N_ARM_THUMB_DEF = 0x0008


def load(path):
    d = open(path, 'rb').read()
    if d[:4] == b'\xca\xfe\xba\xbe':                                   # fat binary: take the ARM slice (cputype 12)
        n = struct.unpack('>I', d[4:8])[0]
        for i in range(n):
            ct, st, off, sz, al = struct.unpack('>IIIII', d[8 + 20 * i:28 + 20 * i])
            if ct == 12: d = d[off:off + sz]; break
    magic, cpu, sub, ftype, ncmds, sizeofcmds, flags = struct.unpack('<IiiIIII', d[:28])
    if magic != 0xfeedface: sys.exit('not a 32-bit little-endian Mach-O: ' + path)
    sects, symtab, dysym, off = [], None, None, 28
    for _ in range(ncmds):
        cmd, sz = struct.unpack('<II', d[off:off + 8])
        if cmd == 1:                                                    # LC_SEGMENT
            nsect = struct.unpack('<I', d[off + 48:off + 52])[0]
            for k in range(nsect):
                so = off + 56 + 68 * k
                name = d[so:so + 16].rstrip(b'\0').decode(); seg = d[so + 16:so + 32].rstrip(b'\0').decode()
                addr, size, foff, align, reloff, nreloc, fl, r1, r2 = struct.unpack('<IIIIIIIII', d[so + 32:so + 68])
                sects.append(dict(seg=seg, name=name, addr=addr, size=size, r1=r1, r2=r2))
        elif cmd == 2: symtab = struct.unpack('<IIII', d[off + 8:off + 24])   # LC_SYMTAB
        elif cmd == 11: dysym = struct.unpack('<18I', d[off + 8:off + 80])    # LC_DYSYMTAB
        off += sz
    return d, sects, symtab, dysym


def symbols(d, symtab):
    symoff, nsyms, stroff, strsize = symtab
    out = []
    for i in range(nsyms):
        strx, ntype, nsect, ndesc, value = struct.unpack('<IBBHI', d[symoff + 12 * i:symoff + 12 * i + 12])
        name = d[stroff + strx:d.index(b'\0', stroff + strx)].decode('latin-1') if strx else ''
        out.append((name, ntype, nsect, ndesc, value))
    return out


def category(src):                                                     # informational only; the lifter ignores it
    s = src.lower()
    if not s: return 'toolchain'
    if any(k in s for k in ('moregames', 'freetype', 'zlib', 'tinyxml', 'libpng', 'ljpeg')): return 'thirdparty'
    if 'platformiphone' in s or '/platform' in s: return 'platform'
    if s.startswith('source/') or '/engine/' in s: return 'engine'
    return 'game'


def demangle(names):
    tool = shutil.which('c++filt')
    if not tool: return {n: n for n in names}
    # Mach-O C++ symbols carry an extra leading underscore
    stripped = [n[1:] if n.startswith('__Z') else n for n in names]
    r = subprocess.run([tool], input='\n'.join(stripped), capture_output=True, text=True)
    outs = r.stdout.split('\n')
    return {n: (outs[i] if i < len(outs) and outs[i] else n) for i, n in enumerate(names)}


def main():
    if len(sys.argv) != 3: sys.exit(__doc__)
    binp, outdir = sys.argv[1], sys.argv[2]
    d, sects, symtab, dysym = load(binp)
    syms = symbols(d, symtab)

    # Thumb flag from the regular (non-stab) defined symbols
    thumb = {}
    for name, ntype, nsect, ndesc, value in syms:
        if not (ntype & N_STAB) and (ntype & N_TYPE) == N_SECT: thumb[value & ~1] = bool(ndesc & N_ARM_THUMB_DEF)

    # STABS: N_SO names the source file; N_FUN "name:..." at addr, followed by N_FUN "" whose value is the size
    funcs, src, pending = {}, '', None
    for name, ntype, nsect, ndesc, value in syms:
        if not (ntype & N_STAB): continue
        if ntype == N_SO: src = name if name else src
        elif ntype == N_FUN:
            if name:                                                    # "symbol:Ftype"; Objective-C names ("-[Cls sel:arg:]") have no suffix
                sym = name[:name.index(']') + 1] if name[:2] in ('-[', '+[') and ']' in name else name.split(':')[0]
                pending = (sym, value)
            elif pending:
                sym, addr = pending; pending = None
                if value and addr not in funcs: funcs[addr] = (value, sym, src)
    if not funcs: sys.exit('no STABS function records found: this binary has no debug symbols')

    names = [f[1] for f in funcs.values()]
    dem = demangle(names)
    os.makedirs(outdir, exist_ok=True)
    with open(os.path.join(outdir, 'function_manifest.csv'), 'w', newline='') as f:
        w = csv.writer(f, lineterminator='\r\n')
        w.writerow(['addr', 'size', 'thumb', 'category', 'source', 'symbol', 'demangled'])
        for addr in sorted(funcs):
            size, sym, s = funcs[addr]
            w.writerow([f'0x{addr:08x}', size, 1 if thumb.get(addr, False) else 0, category(s), s, sym, dem.get(sym, sym)])

    # imports: one 12-byte stub per indirect symbol of __symbol_stub4
    stubs = next((s for s in sects if s['name'] == '__symbol_stub4'), None)
    if not stubs: sys.exit('no __symbol_stub4 section')
    indirectsymoff, nindirect = dysym[12], dysym[13]
    stride = stubs['r2'] or 12
    with open(os.path.join(outdir, 'imports.csv'), 'w', newline='') as f:
        w = csv.writer(f, lineterminator='\r\n')
        w.writerow(['stub_addr', 'symbol', 'group', 'action'])
        for i in range(stubs['size'] // stride):
            idx = struct.unpack('<I', d[indirectsymoff + 4 * (stubs['r1'] + i):indirectsymoff + 4 * (stubs['r1'] + i) + 4])[0]
            if idx & 0xC0000000: continue                               # INDIRECT_SYMBOL_LOCAL / ABS
            w.writerow([f"0x{stubs['addr'] + i * stride:08x}", syms[idx][0], '', 'HLE'])
    print(f'{len(funcs)} functions, {stubs["size"] // stride} import stubs -> {outdir}')


if __name__ == '__main__':
    main()
