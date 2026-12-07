#!/usr/bin/env python3
"""Differential tester: original ARM code (Unicorn, ARM1176) vs lifted C++ (megrecomp-difftest).

For every selected function it generates randomized register/memory inputs, runs the ORIGINAL
machine code in Unicorn, runs the LIFTED code in the C++ harness on identical inputs, and compares
r0-r12, sp, lr and CRCs of the scratch heap, stack and the whole __DATA segment.

Only "closed" functions are tested: lifted OK, no indirect calls, no imports, and every
transitive callee closed as well, so both sides execute exactly the same code.
"""
import argparse, csv, os, random, struct, subprocess, sys, zlib
import numpy as np
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM, UcError
from unicorn.arm_const import *

SCRATCH, SCRATCH_SZ = 0x40000000, 0x10000
STACK, STACK_SZ = 0x7fff0000, 0x10000
SENTINEL = 0xFFFF0000
GOLD = 0x9E3779B97F4A7C15


def fill(base, size):
    i = np.arange(size // 8, dtype=np.uint64)
    z = np.uint64(base & (2**64 - 1)) + i * np.uint64(GOLD) + np.uint64(GOLD)
    z = (z ^ (z >> np.uint64(30))) * np.uint64(0xBF58476D1CE4E5B9)
    z = (z ^ (z >> np.uint64(27))) * np.uint64(0x94D049BB133111EB)
    return (z ^ (z >> np.uint64(31))).tobytes()


SPECIAL = [0x00000000, 0x80000000, 0x3f800000, 0xbf800000, 0x7f800000, 0xff800000, 0x7fc00000, 0x7fa00000,
           0x00000001, 0x007fffff, 0x7f7fffff, 0x4f000000, 0xcf000000, 0x4f800000, 0x7ff00000, 0x7ff80000,
           0x7ff40000, 0xfff00000, 0x3ff00000, 0x40000000, 0x41e00000, 0xc1e00000, 0x00100000, 0x000fffff]


def vfp_seed(seed, i):
    """Mirror of harness.cpp vfpSeed(): raw bits, edge-case table, integer-valued or quarter-step floats."""
    M = 2**64 - 1
    x = (seed * 0x2545F4914F6CDD1D + 0x3333 + i * GOLD) & M
    z = (x + GOLD) & M
    z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & M
    z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & M
    z ^= z >> 31
    lo, mode = z & 0xFFFFFFFF, (z >> 32) & 3
    if mode == 0: return lo
    if mode == 1: return SPECIAL[((z >> 40) & 0xff) % 24]
    v = lo - (1 << 32) if lo & 0x80000000 else lo
    f = float(v >> 20) * (0.25 if mode == 3 else 1.0)
    return struct.unpack('<I', struct.pack('<f', f))[0]


def seed_bases(seed):
    k = 0x2545F4914F6CDD1D
    return (seed * k + 0x1111) & (2**64 - 1), (seed * k + 0x2222) & (2**64 - 1)


def load_macho(path):
    d = open(path, 'rb').read()
    ncmds = struct.unpack_from('<I', d, 16)[0]
    off, segs = 28, []
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<II', d, off)
        if cmd == 1:
            name = d[off + 8:off + 24].rstrip(b'\0').decode()
            vmaddr, vmsize, fo, fs, _mp, ip = struct.unpack_from('<IIIIII', d, off + 24)
            segs.append(dict(name=name, vmaddr=vmaddr, vmsize=vmsize, data=d[fo:fo + fs], prot=ip))
        off += size
    return [s for s in segs if s['vmsize'] and s['prot'] and s['name'] != '__LINKEDIT']


class Ref:
    """Unicorn-backed reference machine."""

    def __init__(self, segs):
        self.segs = segs
        self.uc = Uc(UC_ARCH_ARM, UC_MODE_ARM)
        from unicorn.arm_const import UC_CPU_ARM_1176
        self.uc.ctl_set_cpu_model(UC_CPU_ARM_1176)
        for s in segs:
            self.uc.mem_map(s['vmaddr'], (s['vmsize'] + 0xfff) & ~0xfff)
        self.uc.mem_map(SCRATCH, SCRATCH_SZ)
        self.uc.mem_map(STACK, STACK_SZ)
        self.data = next(s for s in segs if s['name'] == '__DATA')
        # iPhone OS ran ARM11 with SCTLR.U=1 (native unaligned access) and SCTLR.A=0. Unicorn's default is
        # the legacy ARMv5-style mode (unaligned STR force-aligns, LDR rotates), which is NOT what the game saw.
        cp15_sctlr = (15, 0, 0, 1, 0, 0, 0)          # (cp, is64, sec, crn, crm, opc1, opc2)
        sctlr = self.uc.reg_read(UC_ARM_REG_CP_REG, cp15_sctlr)
        self.uc.reg_write(UC_ARM_REG_CP_REG, cp15_sctlr + (((sctlr | (1 << 22)) & ~(1 << 1)),))
        # enable VFP (harmless for integer tests)
        self.uc.reg_write(UC_ARM_REG_C1_C0_2, self.uc.reg_read(UC_ARM_REG_C1_C0_2) | (0xF << 20))
        self.uc.reg_write(UC_ARM_REG_FPEXC, 0x40000000)

    def run(self, fn, seed, regs, sp, max_insn):
        uc = self.uc
        for s in self.segs:
            uc.mem_write(s['vmaddr'], bytes(s['vmsize']))
            uc.mem_write(s['vmaddr'], s['data'])
        b1, b2 = seed_bases(seed)
        uc.mem_write(SCRATCH, fill(b1, SCRATCH_SZ))
        uc.mem_write(STACK, fill(b2, STACK_SZ))
        for i in range(13):
            uc.reg_write(UC_ARM_REG_R0 + i, regs[i])
        uc.reg_write(UC_ARM_REG_SP, sp)
        uc.reg_write(UC_ARM_REG_LR, SENTINEL)
        for i in range(32):
            uc.reg_write(UC_ARM_REG_S0 + i, vfp_seed(seed, i))
        uc.reg_write(UC_ARM_REG_FPSCR, 0)
        try:
            uc.emu_start(fn, SENTINEL, count=max_insn)
        except UcError:
            return None
        if uc.reg_read(UC_ARM_REG_PC) != SENTINEL:
            return None
        out = [uc.reg_read(UC_ARM_REG_R0 + i) for i in range(13)] + [uc.reg_read(UC_ARM_REG_SP), uc.reg_read(UC_ARM_REG_LR)]
        out.append(zlib.crc32(bytes(uc.mem_read(SCRATCH, SCRATCH_SZ))))
        out.append(zlib.crc32(bytes(uc.mem_read(STACK, STACK_SZ))))
        out.append(zlib.crc32(bytes(uc.mem_read(self.data['vmaddr'], self.data['vmsize']))))
        out += [uc.reg_read(UC_ARM_REG_S0 + i) & 0xFFFFFFFF for i in range(32)]
        out.append(uc.reg_read(UC_ARM_REG_FPSCR) & 0xF0000000)
        return out


def pick_args(rng, n, aligned=False):
    """Mixed register inputs: small ints, random words, scratch pointers, stack pointers."""
    r = []
    for i in range(13):
        kind = rng.random()
        if i < 4 or kind < 0.3:
            c = rng.choice(['small', 'rand', 'ptr', 'ptr', 'stk', 'zero', 'neg1', 'mid'])
        else:
            c = 'rand'
        if c == 'small': r.append(rng.randrange(0, 33))
        elif c == 'rand': r.append(rng.getrandbits(32))
        elif c == 'ptr': r.append(SCRATCH + (rng.randrange(0, SCRATCH_SZ - 0x400) & (~7 if aligned else ~0)))
        elif c == 'stk': r.append(STACK + (rng.randrange(0x4000, STACK_SZ - 0x400) & (~7 if aligned else ~0)))
        elif c == 'zero': r.append(0)
        elif c == 'neg1': r.append(0xFFFFFFFF)
        else: r.append(rng.randrange(0, 0x10000))
    return r


def closed_set(report):
    info = {}
    with open(report) as f:
        for row in csv.DictReader(f):
            a = int(row['addr'], 16)
            info[a] = dict(ok=row['status'] == 'ok', ind=row['indirect'] == '1', imp=row['import'] == '1',
                           vfp=row['vfp'] == '1', callees=[int(x, 16) for x in row['callees'].split(';') if x],
                           sym=row['symbol'], ninsn=int(row['ninsn'] or 0))
    memo = {}

    def closed(a, stack):
        if a in memo: return memo[a]
        if a in stack: return True
        i = info.get(a)
        if not i or not i['ok'] or i['ind'] or i['imp']:
            memo[a] = False; return False
        stack.add(a)
        r = all(closed(c, stack) for c in i['callees'])
        stack.discard(a)
        memo[a] = r
        return r

    sys.setrecursionlimit(100000)
    return info, {a for a in info if closed(a, set())}


def run_harness(harness, macho, vec_file, n_vec, timeout):
    results, crashed = {}, set()
    start = 0
    while start < n_vec:
        p = subprocess.run([harness, '--macho', macho, '--vectors', vec_file, '--start', str(start)],
                           capture_output=True, text=True, timeout=timeout)
        last_b, done = None, False
        for ln in p.stdout.splitlines():
            if ln.startswith('B '): last_b = int(ln.split()[1])
            elif ln.startswith('R '):
                results[last_b] = [int(x, 16) for x in ln.split()[3:]]
            elif ln.startswith('DONE'): done = True
        if done: break
        if last_b is None: last_b = start
        crashed.add(last_b)
        start = last_b + 1
    return results, crashed


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--macho', required=True)
    ap.add_argument('--report', required=True)
    ap.add_argument('--harness', required=True)
    ap.add_argument('--vectors', type=int, default=6, help='vectors per function')
    ap.add_argument('--limit', type=int, default=0, help='max functions (0 = all closed)')
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--only', default='', help='comma-separated hex function addresses')
    ap.add_argument('--max-insn', type=int, default=200000)
    ap.add_argument('--aligned', action='store_true', help='keep pointer-like registers 8-byte aligned')
    ap.add_argument('--work', default='/tmp/megdiff')
    a = ap.parse_args()
    os.makedirs(a.work, exist_ok=True)

    info, closed = closed_set(a.report)
    cand = sorted(closed)
    if a.only:
        cand = [int(x, 16) for x in a.only.split(',')]
    elif a.limit and len(cand) > a.limit:
        random.Random(a.seed).shuffle(cand); cand = sorted(cand[:a.limit])
    print(f'closed functions available: {len(closed)}; testing {len(cand)}', flush=True)

    ref = Ref(load_macho(a.macho))
    rng = random.Random(a.seed)
    cases = []  # (fn, seed, regs, sp, expected)
    skipped_fn = 0
    for fn in cand:
        got = 0
        for v in range(a.vectors * 3):          # try extra vectors; many random inputs legitimately fault
            if got >= a.vectors: break
            seed = rng.getrandbits(32)
            regs = pick_args(rng, v, a.aligned)
            sp = STACK + 0x8000
            exp = ref.run(fn, seed, regs, sp, a.max_insn)
            if exp is None: continue
            cases.append((fn, seed, regs, sp, exp)); got += 1
        if got == 0: skipped_fn += 1
    print(f'reference run: {len(cases)} usable vectors; {skipped_fn} functions never ran cleanly (faults/timeouts)', flush=True)

    vf = os.path.join(a.work, 'vectors.txt')
    with open(vf, 'w') as f:
        for fn, seed, regs, sp, _ in cases:
            f.write(' '.join(f'{x:x}' for x in [fn, seed] + regs + [sp]) + '\n')
    results, crashed = run_harness(a.harness, a.macho, vf, len(cases), 600)

    names = ['r%d' % i for i in range(13)] + ['sp', 'lr', 'mem:scratch', 'mem:stack', 'mem:data'] + ['s%d' % i for i in range(32)] + ['fpscr.nzcv']
    passed = 0; fails = {}
    for idx, (fn, seed, regs, sp, exp) in enumerate(cases):
        if idx in crashed:
            fails.setdefault(fn, []).append(('CRASH in lifted code', idx)); continue
        got = results.get(idx)
        if got is None:
            fails.setdefault(fn, []).append(('no result', idx)); continue
        got = got[:-1] + [got[-1] & 0xF0000000]
        diffs = [(names[i], exp[i], got[i]) for i in range(len(names)) if exp[i] != got[i]]
        if diffs: fails.setdefault(fn, []).append((diffs, idx))
        else: passed += 1
    tested_fn = {c[0] for c in cases}
    print(f'\nvectors passed: {passed}/{len(cases)}')
    print(f'functions fully matching: {len(tested_fn) - len(fails)}/{len(tested_fn)}')
    for fn, lst in sorted(fails.items())[:40]:
        d, idx = lst[0]
        txt = d if isinstance(d, str) else ', '.join(f'{n}: ref={e:#x} lifted={g:#x}' for n, e, g in d[:4])
        print(f'  FAIL 0x{fn:08x} {info[fn]["sym"][:40]:40s} ({len(lst)}/{a.vectors} vec)  {txt}')
    sys.exit(1 if fails else 0)


if __name__ == '__main__':
    main()
