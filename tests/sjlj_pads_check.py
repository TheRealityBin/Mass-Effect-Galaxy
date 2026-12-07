# Independent check of the lifter's SjLj landing-pad detection. For every function that calls __Unwind_SjLj_Register, simulate the
# straight-line prologue with Capstone (constants, sp-relative stores) up to the call, take fc = r0 at the call, and read the value
# stored into fc + 0x24 (jbuf[1], the resume label). It must equal the pad the lifter dispatches to in the generated code.
#   usage: python3 tests/sjlj_pads_check.py <MEGalaxy binary> <gen dir> <function_manifest.csv> <register stub addr hex>
import capstone, csv, glob, re, struct, sys
binp, gen, man, stub = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4], 16)
d = open(binp, 'rb').read(); TEXT = 0x1000                      # __TEXT vmaddr 0x1000, file offset 0
def rd(a): return struct.unpack('<I', d[a - TEXT:a - TEXT + 4])[0]
md = capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_ARM); md.detail = True
pads = {}
for fn in glob.glob(gen + '/lifted_*.cpp'):
    src = open(fn).read()
    for chunk in src.split('\nvoid fn_')[1:]:                    # one chunk per generated function (stubs are one line)
        addr = int(chunk[:8], 16)
        if 'sjlj_bad_resume' in chunk: pads[addr] = [int(x, 16) for x in re.findall(r'if \(pad_ == 0x([0-9a-f]{8})u\)', chunk)]
sizes = {}
for row in csv.reader(open(man)):
    try: sizes[int(row[0], 16)] = int(row[1])
    except ValueError: pass
ok = bad = unk = 0
for f, lp in sorted(pads.items()):
    regs = {}; mem = {}; fc = None; spo = 0                       # spo: sp relative to its value at entry; frame values are ('sp', offset)
    R = capstone.arm
    for ins in md.disasm(d[f - TEXT:f - TEXT + sizes[f]], f):
        ops = ins.operands; mn = ins.mnemonic
        def val(o):
            if o.type == R.ARM_OP_IMM: return o.imm & 0xffffffff
            if o.type == R.ARM_OP_REG:
                if o.reg == R.ARM_REG_PC: return ins.address + 8
                if o.reg == R.ARM_REG_SP: return ('sp', spo)
                return regs.get(o.reg)
        if mn == 'bl' and ops[0].imm == stub: fc = regs.get(R.ARM_REG_R0); break
        if mn == 'push': spo -= 4 * len(ops); continue
        if mn in ('fstmdbx', 'vpush'): spo -= 8 * (len(ops) - (1 if mn == 'fstmdbx' else 0)) + (4 if mn == 'fstmdbx' else 0); continue
        if mn == 'ldr' and ops[1].type == R.ARM_OP_MEM and ops[1].mem.base == R.ARM_REG_PC and ops[1].mem.index == 0:
            regs[ops[0].reg] = rd(ins.address + 8 + ops[1].mem.disp); continue
        if mn in ('add', 'sub') and len(ops) == 3:
            a_, b_ = val(ops[1]), val(ops[2]); sgn = 1 if mn == 'add' else -1; res = None
            if isinstance(a_, tuple) and isinstance(b_, int): res = ('sp', a_[1] + sgn * b_)
            elif isinstance(a_, int) and isinstance(b_, int): res = (a_ + sgn * b_) & 0xffffffff
            if ops[0].reg == R.ARM_REG_SP: spo = res[1] if isinstance(res, tuple) else spo
            elif res is None: regs.pop(ops[0].reg, None)
            else: regs[ops[0].reg] = res
            continue
        if mn == 'mov' and len(ops) == 2 and ops[1].type == R.ARM_OP_REG:
            v = val(ops[1]);
            if v is None: regs.pop(ops[0].reg, None)
            else: regs[ops[0].reg] = v
            continue
        if mn in ('stm', 'stmia', 'stmib') and isinstance(regs.get(ops[0].reg) if ops[0].reg != R.ARM_REG_SP else ('sp', spo), tuple):
            base = regs.get(ops[0].reg) if ops[0].reg != R.ARM_REG_SP else ('sp', spo); off = base[1] + (4 if mn == 'stmib' else 0)
            for o in ops[1:]: mem[off] = val(o); off += 4
            continue
        if mn == 'str' and ops[1].type == R.ARM_OP_MEM and ops[1].mem.index != 0:      # str rX, [rB, rI] with both known
            b_, i_ = (('sp', spo) if ops[1].mem.base == R.ARM_REG_SP else regs.get(ops[1].mem.base)), regs.get(ops[1].mem.index)
            if isinstance(b_, tuple) and isinstance(i_, int): mem[b_[1] + (i_ if i_ < 0x80000000 else i_ - (1 << 32))] = val(ops[0])
            continue
        if mn == 'str' and ops[1].type == R.ARM_OP_MEM and ops[1].mem.index == 0:
            base = val(R.ArmOp if False else ops[1]) if False else (('sp', spo) if ops[1].mem.base == R.ARM_REG_SP else regs.get(ops[1].mem.base))
            if isinstance(base, tuple): mem[base[1] + ops[1].mem.disp] = val(ops[0])
            continue
        if ops and ops[0].type == R.ARM_OP_REG and mn not in ('str', 'strb', 'strh', 'cmp', 'cmn', 'tst', 'teq'): regs.pop(ops[0].reg, None)
    label = mem.get(fc[1] + 0x24) if isinstance(fc, tuple) else None
    if label is None or isinstance(label, tuple): unk += 1; print(f"?   fn_{f:08x}: could not evaluate (fc={fc})")
    elif set(lp) == {label}: ok += 1
    else: bad += 1; print(f"BAD fn_{f:08x}: stored label {label:08x}, lifter pads {[hex(x) for x in lp]}")
print(f"{ok} match, {bad} mismatch, {unk} not evaluated (of {len(pads)} registering functions)")
