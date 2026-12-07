// megrecomp-lift: ARMv6 (ARM mode) -> C++ static recompiler front end.
//
// Input : a 32-bit ARM Mach-O + a function manifest (addr,size,thumb,...,symbol,...)
// Output: lifted_NNN.cpp shards, lifted.h, lifted_table.cpp, lift_report.csv
//
// Every instruction is decoded from its raw encoding (Capstone is used only for the
// human-readable comment next to each emitted statement). Anything the lifter does not
// model exactly makes the *whole function* unsupported, with a precise reason recorded in
// lift_report.csv; unsupported functions are emitted as stubs that abort when called.
#include "macho.h"
#include <capstone/capstone.h>
#include <algorithm>
#include <cstdarg>
#include <deque>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>

static std::string fmt(const char* f, ...) {
    va_list ap, ap2; va_start(ap, f); va_copy(ap2, ap);
    int n = std::vsnprintf(nullptr, 0, f, ap); va_end(ap);
    std::string s((size_t)(n < 0 ? 0 : n), '\0');
    if (n > 0) std::vsnprintf(&s[0], (size_t)n + 1, f, ap2);
    va_end(ap2); return s;
}
static uint32_t ror_(uint32_t v, unsigned n) { n &= 31; return n ? (v >> n) | (v << (32 - n)) : v; }

static const char* RN[16] = {"r0","r1","r2","r3","r4","r5","r6","r7","r8","r9","r10","r11","r12","sp","lr","pc"};
static const char* kCond[16] = {
    "fZ", "!fZ", "fC", "!fC", "fN", "!fN", "fV", "!fV",
    "(fC && !fZ)", "(!fC || fZ)", "(fN == fV)", "(fN != fV)", "(!fZ && fN == fV)", "(fZ || fN != fV)", "1", "0"};

struct FnRec { uint32_t addr = 0, size = 0; bool thumb = false; std::string sym; };

// Control-flow facts about one decoded instruction.
struct Info {
    enum Kind { Normal, Branch, Return, Tail, Switch, NoReturn } kind = Normal;
    bool al = true;                  // unconditional?
    uint32_t target = 0;             // Branch: destination
    bool inFn = false;               // Branch: destination inside current function
    std::vector<uint32_t> sw;        // Switch: all table entry addresses
    bool indirect = false, import = false, vfp = false;
    std::vector<uint32_t> callees;   // direct callees (function start addresses)
};

struct Result {
    bool ok = false; std::string reason, code;
    std::set<uint32_t> callees; bool indirect = false, import = false, vfp = false; uint32_t ninsn = 0;
    std::vector<uint32_t> pads;      // SjLj landing-pad entry labels found in this function
    bool registers = false;          // calls __Unwind_SjLj_Register
};

class Lifter {
public:
    // Build variants (--variant BIN): words of the read-only segments that differ from the primary binary, with each variant's value.
    // A differing literal-pool word is read from memory at run time instead of being folded; a differing instruction is lifted once
    // per build and selected by the code word actually loaded (megrt::build_mismatch if it is none of them).
    std::map<uint32_t, std::vector<uint32_t>> varAlt;
public:
    Macho m; csh cs = 0;
    std::map<uint32_t, FnRec> fns;
    uint32_t stubLo = 0, stubHi = 0;
    std::set<uint32_t> setjmpStubs;                 // import stubs for _setjmp: lifted inline (it returns twice)
    std::set<uint32_t> noretStubs;                  // import stubs known never to return (abort, _Unwind_*Resume, ...)
    std::set<uint32_t> sjljRegStubs;                // __Unwind_SjLj_Register: a host setjmp is armed right after it (C++ exception landing pads)

    bool isNoReturn(uint32_t t) const {
        if (noretStubs.count(t)) return true;
        auto i = fns.find(t); if (i == fns.end()) return false;
        const std::string& n = i->second.sym;       // libstdc++ error helpers: std::__throw_*, terminate, unexpected
        return n.find("__throw_") != std::string::npos || n == "__ZSt9terminatev" || n == "__ZSt10unexpectedv"
            || n == "___cxa_throw" || n == "___cxa_rethrow" || n == "___cxa_call_unexpected";   // statically linked libstdc++ EH entry points
    }

    bool isFn(uint32_t t) const { auto i = fns.find(t); return i != fns.end() && !i->second.thumb; }
    bool isStub(uint32_t t) const { return t >= stubLo && t < stubHi; }

    std::string rv(int n, uint32_t a, int pcoff = 8) const { return n == 15 ? fmt("0x%08xu", a + pcoff) : RN[n]; }

    std::string comment(uint32_t a, uint32_t w) const {
        cs_insn* ins = nullptr; uint8_t b[4]; std::memcpy(b, &w, 4);
        size_t n = cs_disasm(cs, b, 4, a, 1, &ins);
        std::string s = n ? fmt("%s %s", ins[0].mnemonic, ins[0].op_str) : fmt(".word 0x%08x", w);
        if (n) cs_free(ins, n);
        return s;
    }

    static std::string shiftExpr(const std::string& m, int type, int amt) {   // no carry-out needed
        switch (type) {
            case 0: return amt ? fmt("(%s << %d)", m.c_str(), amt) : m;
            case 1: return amt ? fmt("(%s >> %d)", m.c_str(), amt) : "0u";
            case 2: return fmt("((uint32_t)((int32_t)%s >> %d))", m.c_str(), amt ? amt : 31);
            default: return amt ? fmt("ror32(%s, %d)", m.c_str(), amt) : fmt("((fC << 31) | (%s >> 1))", m.c_str());
        }
    }

    // Operand2 for data-processing: emits `cy` (shifter carry-out) and `b` (the value).
    bool op2(uint32_t a, uint32_t w, std::string& pre, std::string& why) const {
        if ((w >> 25) & 1) {
            uint32_t rot = ((w >> 8) & 15) * 2, v = ror_(w & 0xff, rot);
            pre = fmt("const uint32_t b = 0x%08xu; uint32_t cy = %s; (void)cy;", v, rot ? ((v >> 31) ? "1u" : "0u") : "fC");
            return true;
        }
        int Rm = w & 15, type = (w >> 5) & 3;
        static const char* fn[4] = {"sh_lsl", "sh_lsr", "sh_asr", "sh_ror"};
        if (!(w & 0x10)) {
            int amt = (w >> 7) & 31; std::string mm = rv(Rm, a);
            if (type == 0 && amt == 0) { pre = fmt("const uint32_t b = %s; uint32_t cy = fC; (void)cy;", mm.c_str()); return true; }
            if (type == 3 && amt == 0) { pre = fmt("uint32_t cy = fC; const uint32_t b = sh_rrx(%s, cy); (void)cy;", mm.c_str()); return true; }
            if ((type == 1 || type == 2) && amt == 0) amt = 32;
            pre = fmt("uint32_t cy = fC; const uint32_t b = %s(%s, %d, cy); (void)cy;", fn[type], mm.c_str(), amt);
            return true;
        }
        int Rs = (w >> 8) & 15;
        if (Rs == 15) { why = "dp: pc as shift register"; return false; }
        pre = fmt("uint32_t cy = fC; const uint32_t b = %s(%s, %s & 0xffu, cy); (void)cy;", fn[type], rv(Rm, a, 12).c_str(), RN[Rs]);
        return true;
    }

    std::string callStmt(uint32_t t, Info& I) const {
        if (isFn(t)) { I.callees.push_back(t); return fmt("fn_%08x(c);", t); }
        if (isStub(t)) { I.import = true; return fmt("megrt::call_import(c, 0x%08xu);", t); }
        I.indirect = true; return fmt("megrt::call_indirect(c, 0x%08xu);", t);
    }


    // ---- VFPv2 (coprocessors 10/11). VFP registers live in Cpu (c->s / c->d), not in C locals. ----
    bool vfp(uint32_t a, uint32_t w, Info& I, std::string& body, std::string& why) const {
        I.vfp = true;
        const bool dp = ((w >> 8) & 15) == 11;
        const uint32_t cls = (w >> 25) & 7;
        const int Rn = (w >> 16) & 15, Rt = (w >> 12) & 15;
        const uint32_t Vd = (w >> 12) & 15, Vn = (w >> 16) & 15, Vm = w & 15;
        const uint32_t D = (w >> 22) & 1, N = (w >> 7) & 1, M = (w >> 5) & 1;
        const char* pf = dp ? "vd_" : "vf_";
        // register index in the single or double file for this instruction's precision
        auto reg = [&](uint32_t V, uint32_t x, int& out) {
            if (dp) { if (x) return false; out = (int)V; return true; }     // d16-d31 do not exist on VFPv2
            out = (int)((V << 1) | x); return true;
        };
        auto sreg = [&](uint32_t V, uint32_t x) { return (int)((V << 1) | x); };
        auto acc = [&](int i) { return fmt(dp ? "c->d[%d]" : "c->s[%d]", i); };
        const char* NOD = "vfp: d16-d31 operand (not VFPv2)";

        if (cls == 6) {
            // two-register transfer: vmov Rt,Rt2,{Dm | Sm,Sm+1}
            if ((w & 0x0FE00000) == 0x0C400000) {
                bool L = (w >> 20) & 1; int Rt2 = (w >> 16) & 15;
                if (Rt == 15 || Rt2 == 15) { why = "vmov pair with pc"; return false; }
                if ((w & 0xD0) != 0x10) { why = "vfp: unexpected mcrr/mrrc form"; return false; }
                int lo;
                if (dp) { if (M) { why = NOD; return false; } lo = (int)(Vm * 2); } else lo = sreg(Vm, M);
                if (lo + 1 > 31) { why = "vmov pair range"; return false; }
                body = L ? fmt("%s = c->s[%d]; %s = c->s[%d];", RN[Rt], lo, RN[Rt2], lo + 1)
                         : fmt("c->s[%d] = %s; c->s[%d] = %s;", lo, RN[Rt], lo + 1, RN[Rt2]);
                return true;
            }
            const bool P = (w >> 24) & 1, U = (w >> 23) & 1, W = (w >> 21) & 1, L = (w >> 20) & 1;
            const uint32_t imm8 = w & 0xff;
            int first; if (!reg(Vd, D, first)) { why = NOD; return false; }
            if (P && !W) {                                                    // vldr / vstr
                uint32_t off = imm8 * 4;
                if (L && Rn == 15) {                                          // literal: fold from read-only memory
                    uint32_t ea = U ? a + 8 + off : a + 8 - off, v0, v1 = 0;
                    if (m.isReadOnly(ea) && !varAlt.count(ea) && !(dp && varAlt.count(ea + 4)) && m.read32(ea, v0) && (!dp || m.read32(ea + 4, v1))) {
                        body = dp ? fmt("c->d[%d] = 0x%016llxull;", first, (unsigned long long)(((uint64_t)v1 << 32) | v0))
                                  : fmt("c->s[%d] = 0x%08xu;", first, v0);
                        return true;
                    }
                }
                std::string ea = fmt("(%s %s 0x%xu)", rv(Rn, a).c_str(), U ? "+" : "-", off);
                if (L) body = dp ? fmt("c->d[%d] = rd64(%s);", first, ea.c_str()) : fmt("c->s[%d] = rd32(%s);", first, ea.c_str());
                else   body = dp ? fmt("wr64(%s, c->d[%d]);", ea.c_str(), first) : fmt("wr32(%s, c->s[%d]);", ea.c_str(), first);
                return true;
            }
            // vldm / vstm (IA, or DB with writeback); odd imm8 on doubles is the legacy FLDMX/FSTMX form
            if (!((!P && U) || (P && !U && W))) { why = "vfp: ldm/stm addressing mode"; return false; }
            if (Rn == 15) { why = "vldm/vstm pc base"; return false; }
            uint32_t regs = dp ? imm8 >> 1 : imm8;
            if (!regs || first + (int)regs > (dp ? 16 : 32)) { why = "vldm/vstm register range"; return false; }
            body = fmt("const uint32_t nb_ = %s; uint32_t ea = nb_%s;", RN[Rn], U ? "" : fmt(" - %uu", imm8 * 4).c_str());
            if (L) {
                // writeback first (matches the integer ldm path)
                if (W) body += fmt(" %s = nb_ %s %uu;", RN[Rn], U ? "+" : "-", imm8 * 4);
                for (uint32_t k = 0; k < regs; k++) body += dp ? fmt(" c->d[%d] = rd64(ea); ea += 8;", first + (int)k) : fmt(" c->s[%d] = rd32(ea); ea += 4;", first + (int)k);
            } else {
                for (uint32_t k = 0; k < regs; k++) body += dp ? fmt(" wr64(ea, c->d[%d]); ea += 8;", first + (int)k) : fmt(" wr32(ea, c->s[%d]); ea += 4;", first + (int)k);
                if (W) body += fmt(" %s = nb_ %s %uu;", RN[Rn], U ? "+" : "-", imm8 * 4);
            }
            return true;
        }

        // ---- cls == 7 ----
        if (w & 0x10) {                                                       // register transfers
            if ((w & 0x0FE00F7F) == 0x0E000A10) {                            // vmov Sn <-> Rt
                if (Rt == 15) { why = "vmov Sn,pc"; return false; }
                int sn = sreg(Vn, N);
                body = ((w >> 20) & 1) ? fmt("%s = c->s[%d];", RN[Rt], sn) : fmt("c->s[%d] = %s;", sn, RN[Rt]);
                return true;
            }
            if ((w & 0x0FFF0FFF) == 0x0EF10A10) {                            // vmrs Rt, fpscr
                if (Rt == 15) body = "fN = (c->fpscr >> 31) & 1; fZ = (c->fpscr >> 30) & 1; fC = (c->fpscr >> 29) & 1; fV = (c->fpscr >> 28) & 1;";
                else body = fmt("%s = c->fpscr;", RN[Rt]);
                return true;
            }
            if ((w & 0x0FFF0FFF) == 0x0EE10A10) {                            // vmsr fpscr, Rt
                if (Rt == 15) { why = "vmsr pc"; return false; }
                body = fmt("c->fpscr = %s;", RN[Rt]); return true;
            }
            why = "vfp: unsupported register transfer"; return false;
        }
        // data processing
        const uint32_t o = (((w >> 23) & 1) << 2) | ((w >> 20) & 3);
        const bool b6 = (w >> 6) & 1;
        int d, n, mm;
        auto need = [&](bool dn, bool nn, bool mmn) {
            if (dn && !reg(Vd, D, d)) return false;
            if (nn && !reg(Vn, N, n)) return false;
            if (mmn && !reg(Vm, M, mm)) return false;
            return true;
        };
        if (o <= 4) {
            if (!need(true, true, true)) { why = NOD; return false; }
            std::string rd = acc(d), rn = acc(n), rm = acc(mm), P = pf;
            auto call = [&](const char* f, const std::string& x, const std::string& y) { return P + f + "(" + x + ", " + y + ")"; };
            std::string prod = call("mul", rn, rm), e;
            switch (o) {
                case 0: e = b6 ? call("add", rd, P + "neg(" + prod + ")") : call("add", rd, prod); break;                         // vmls / vmla
                case 1: e = b6 ? call("add", P + "neg(" + rd + ")", P + "neg(" + prod + ")") : call("add", P + "neg(" + rd + ")", prod); break;  // vnmla / vnmls
                case 2: e = b6 ? P + "neg(" + prod + ")" : prod; break;                                                           // vnmul / vmul
                case 3: e = b6 ? call("sub", rn, rm) : call("add", rn, rm); break;                                                // vsub / vadd
                case 4: if (b6) { why = "vfp: reserved vdiv encoding"; return false; } e = call("div", rn, rm); break;
            }
            body = rd + " = " + e + ";"; return true;
        }
        if (o != 7) { why = "vfp: fused multiply-add (not VFPv2)"; return false; }
        const uint32_t op2 = Vn, op3 = (w >> 6) & 3;
        if ((w & 0xF0) == 0x00) {                                            // vmov #imm
            if (!need(true, false, false)) { why = NOD; return false; }
            uint32_t imm8 = (Vn << 4) | Vm, sgn = imm8 >> 7, b6i = (imm8 >> 6) & 1;
            if (dp) {
                uint64_t v = ((uint64_t)sgn << 63) | ((uint64_t)(b6i ^ 1) << 62) | (b6i ? (uint64_t)0xff << 54 : 0) | ((uint64_t)((imm8 >> 4) & 3) << 52) | ((uint64_t)(imm8 & 15) << 48);
                body = fmt("c->d[%d] = 0x%016llxull;", d, (unsigned long long)v);
            } else {
                uint32_t v = (sgn << 31) | ((b6i ^ 1) << 30) | (b6i ? 0x1fu << 25 : 0) | (((imm8 >> 4) & 3) << 23) | ((imm8 & 15) << 19);
                body = fmt("c->s[%d] = 0x%08xu;", d, v);
            }
            return true;
        }
        if (op2 == 0 && (op3 == 1 || op3 == 3) || op2 == 1 && (op3 == 1 || op3 == 3)) {
            if (!need(true, false, true)) { why = NOD; return false; }
            std::string rd = acc(d), rm = acc(mm), e;
            if (op2 == 0) e = op3 == 1 ? rm : fmt("%sabs(%s)", pf, rm.c_str());
            else          e = op3 == 1 ? fmt("%sneg(%s)", pf, rm.c_str()) : fmt("%ssqrt(%s)", pf, rm.c_str());
            body = rd + " = " + e + ";"; return true;
        }
        if ((op2 == 4 || op2 == 5) && (op3 == 1 || op3 == 3)) {              // vcmp / vcmpe (with register or #0.0)
            if (!need(true, false, op2 == 4)) { why = NOD; return false; }
            if (op2 == 5 && (Vm || M)) { why = "vcmp #0 with nonzero Vm"; return false; }
            std::string rhs = op2 == 4 ? acc(mm) : (dp ? "0ull" : "0u");
            body = fmt("%scmp(c, %s, %s);", pf, acc(d).c_str(), rhs.c_str()); return true;
        }
        if (op2 == 7 && op3 == 3) {                                          // vcvt f32 <-> f64
            if (dp) { int dm, sd = sreg(Vd, D); if (!reg(Vm, M, dm)) { why = NOD; return false; }
                      body = fmt("c->s[%d] = vcvt_f32_f64(c->d[%d]);", sd, dm); }
            else    { int sm = sreg(Vm, M); if (D) { why = NOD; return false; }
                      body = fmt("c->d[%u] = vcvt_f64_f32(c->s[%d]);", Vd, sm); }
            return true;
        }
        if (op2 == 8 && (op3 & 1)) {                                         // vcvt int -> float  (source is always an S register)
            int sm = sreg(Vm, M); bool sg = (w >> 7) & 1;
            if (dp) { if (D) { why = NOD; return false; } body = fmt("c->d[%u] = vd_from_%s32(c->s[%d]);", Vd, sg ? "s" : "u", sm); }
            else    { body = fmt("c->s[%d] = vf_from_%s32(c->s[%d]);", sreg(Vd, D), sg ? "s" : "u", sm); }
            return true;
        }
        if ((op2 == 0xC || op2 == 0xD) && (op3 & 1)) {                       // vcvt float -> int  (destination is always an S register)
            bool sg = op2 & 1, rz = (w >> 7) & 1; int sd = sreg(Vd, D), sm;
            if (!reg(Vm, M, sm)) { why = NOD; return false; }
            body = fmt("c->s[%d] = %sto_%s32(%s, %s);", sd, pf, sg ? "s" : "u", acc(sm).c_str(), rz ? "true" : "false");
            return true;
        }
        why = "vfp: unsupported data-processing op"; return false;
    }

    // Decode+emit one instruction. Returns false (with `why`) if it is not modelled exactly.
    // step() for an instruction that may differ between builds: lift every build's encoding, demand identical control flow, and select
    // the right translation at run time by the code word in memory.
    bool stepV(const FnRec& f, uint32_t a, uint32_t w, Info& I, std::string& T, std::string& why) const {
        if (!step(f, a, w, I, T, why)) return false;
        auto it = varAlt.find(a); if (it == varAlt.end()) return true;
        std::vector<uint32_t> words = {w}; for (uint32_t v : it->second) if (std::find(words.begin(), words.end(), v) == words.end()) words.push_back(v);
        if (words.size() == 1) return true;
        std::string out;
        for (size_t k = 0; k < words.size(); k++) {
            Info I2; std::string T2, why2;
            if (k == 0) T2 = T; else if (!step(f, a, words[k], I2, T2, why2)) { why = "build variant instruction not liftable: " + why2; return false; }
            if (k > 0 && (I2.kind != I.kind || I2.target != I.target || I2.al != I.al || I2.callees != I.callees || I2.sw != I.sw || I2.import != I.import)) {
                why = "builds differ in control flow here"; return false; }
            if (k > 0) { I.vfp |= I2.vfp; I.indirect |= I2.indirect; }
            out += fmt("%sif (rd32(0x%08xu) == 0x%08xu) { %s } ", k ? "else " : "", a, words[k], T2.c_str());
        }
        T = out + fmt("else megrt::build_mismatch(0x%08xu);", a);
        return true;
    }
    bool step(const FnRec& f, uint32_t a, uint32_t w, Info& I, std::string& T, std::string& why) const {
        uint32_t cond = w >> 28;
        if (cond == 15) { why = "cond=NV (blx imm/pld/...)"; return false; }
        I.al = (cond == 14);
        std::string body;
        auto finish = [&]() {
            T = I.al ? "{ " + body + " }" : fmt("if (%s) { ", kCond[cond]) + body + " }";
            return true;
        };
        const uint32_t cls = (w >> 25) & 7;
        const int Rn = (w >> 16) & 15, Rd = (w >> 12) & 15;
        uint32_t prev = 0; m.read32(a - 4, prev);
        bool prevMovLr = ((prev & 0x0FFFFFFF) == 0x01A0E00F) && ((prev >> 28) == cond);

        // ---------------- class 000 / 001: data processing, multiply, halfword, bx, clz ----------------
        if (cls == 0 || cls == 1) {
            if (cls == 0 && (w & 0x0FFFFFF0) == 0x012FFF10) {             // BX Rm
                int Rm = w & 15;
                if (Rm == 14) { I.kind = Info::Return; body = "SAVE(); return;"; return finish(); }
                if (Rm == 15) { why = "bx pc"; return false; }
                I.indirect = true;
                if (prevMovLr) { body = fmt("{ uint32_t t = %s; SAVE(); megrt::call_indirect(c, t); LOADALL(); }", RN[Rm]); }
                else { I.kind = Info::Tail; body = fmt("{ uint32_t t = %s; SAVE(); megrt::call_indirect(c, t); return; }", RN[Rm]); }
                return finish();
            }
            if (cls == 0 && (w & 0x0FFFFFF0) == 0x012FFF30) {             // BLX Rm
                int Rm = w & 15; if (Rm == 15 || Rm == 14) { why = "blx pc/lr"; return false; }
                I.indirect = true;
                body = fmt("{ uint32_t t = %s; lr = 0x%08xu; SAVE(); megrt::call_indirect(c, t); LOADALL(); }", RN[Rm], a + 4);
                return finish();
            }
            if (cls == 0 && (w & 0x0FFF0FF0) == 0x016F0F10) {             // CLZ
                body = fmt("%s = clz32(%s);", RN[Rd], rv(w & 15, a).c_str()); if (Rd == 15) { why = "clz pc"; return false; }
                return finish();
            }
            if (cls == 0 && (w & 0x90) == 0x90) {
                if ((w & 0x60) == 0) {                                       // multiply family
                    if ((w & 0x0FC000F0) == 0x00000090) {                    // MUL / MLA
                        int rd = (w >> 16) & 15, rn = (w >> 12) & 15, rs = (w >> 8) & 15, rm = w & 15;
                        if (rd == 15 || rm == 15 || rs == 15 || ((w & 0x200000) && rn == 15)) { why = "mul: pc operand"; return false; }
                        std::string e = fmt("%s * %s", RN[rm], RN[rs]); if (w & 0x200000) e += fmt(" + %s", RN[rn]);
                        body = fmt("const uint32_t res = %s; %s = res;", e.c_str(), RN[rd]);
                        if (w & 0x100000) body += " fN = res >> 31; fZ = (res == 0);";
                        return finish();
                    }
                    if ((w & 0x0F8000F0) == 0x00800090) {                    // UMULL/UMLAL/SMULL/SMLAL
                        int hi = (w >> 16) & 15, lo = (w >> 12) & 15, rs = (w >> 8) & 15, rm = w & 15;
                        if (hi == 15 || lo == 15 || rm == 15 || rs == 15) { why = "mull: pc operand"; return false; }
                        bool sg = (w >> 22) & 1, acc = (w >> 21) & 1;
                        std::string ty = sg ? "int64_t" : "uint64_t", c2 = sg ? "int32_t" : "uint32_t";
                        body = fmt("%s p = (%s)(%s)%s * (%s)(%s)%s;", ty.c_str(), ty.c_str(), c2.c_str(), RN[rm], ty.c_str(), c2.c_str(), RN[rs]);
                        if (acc) body += fmt(" p += (%s)(((uint64_t)%s << 32) | %s);", ty.c_str(), RN[hi], RN[lo]);
                        body += fmt(" %s = (uint32_t)p; %s = (uint32_t)((uint64_t)p >> 32);", RN[lo], RN[hi]);
                        if (w & 0x100000) body += fmt(" fN = %s >> 31; fZ = (p == 0);", RN[hi]);
                        return finish();
                    }
                    why = "swp/ldrex/strex/other-extra"; return false;
                }
                // halfword / signed byte load-store
                bool P = (w >> 24) & 1, U = (w >> 23) & 1, Im = (w >> 22) & 1, W = (w >> 21) & 1, L = (w >> 20) & 1;
                int SH = (w >> 5) & 3;
                if (!P && W) { why = "ldrht/strht"; return false; }
                if (!L && SH != 1) { why = "ldrd/strd"; return false; }
                if (Rd == 15) { why = "halfword load/store with pc"; return false; }
                bool wb = !P || W; if (wb && Rn == 15) { why = "wb with pc base"; return false; }
                std::string off;
                if (Im) off = fmt("0x%xu", (((w >> 8) & 15) << 4) | (w & 15));
                else { if ((w & 0xF00) || (w & 15) == 15) { why = "halfword reg offset form"; return false; } off = RN[w & 15]; }
                std::string n = rv(Rn, a), op = U ? "+" : "-";
                body = P ? fmt("uint32_t ea = %s %s %s;", n.c_str(), op.c_str(), off.c_str()) : fmt("uint32_t ea = %s;", n.c_str());
                std::string wbs;
                if (wb) wbs = P ? fmt(" %s = ea;", RN[Rn]) : fmt(" %s = ea %s %s;", RN[Rn], op.c_str(), off.c_str());
                if (L) {
                    const char* val = SH == 1 ? "rd16(ea)" : SH == 2 ? "(uint32_t)(int32_t)(int8_t)rd8(ea)" : "(uint32_t)(int32_t)(int16_t)rd16(ea)";
                    body += fmt(" const uint32_t v = %s;%s %s = v;", val, wbs.c_str(), RN[Rd]);
                } else {
                    body += fmt(" wr16(ea, %s);%s", RN[Rd], wbs.c_str());
                }
                return finish();
            }
            if (cls == 0 && (w & 0x01900000) == 0x01000000) {              // misc space: mrs/msr/qadd/bkpt...
                why = "misc-space (mrs/msr/qadd/...)"; return false;
            }
            // ---- data processing ----
            uint32_t op = (w >> 21) & 15; bool S = (w >> 20) & 1;
            bool test = op >= 8 && op <= 11;
            if (test && !S) { why = "dp: test op without S (msr/movw)"; return false; }
            if (Rd == 15 && !test) {
                if ((w & 0x0FFFFFFF) == 0x01A0F00E) { I.kind = Info::Return; body = "SAVE(); return;"; return finish(); }
                // add pc, pc, Rm, lsl #2  — compare-bounded switch with an inline branch table
                if (op == 4 && Rn == 15 && !S && cls == 0 && !(w & 0x10) && (w & 0xFF0) == 0x100 /*lsl #2*/ && cond == 9) {
                    int Rm = w & 15; uint32_t N = 0; bool found = false;
                    for (int k = 1; k <= 2 && !found; k++) {
                        uint32_t p; if (!m.read32(a - 4 * k, p)) break;
                        if ((p & 0xFFF0F000) == 0xE3500000 && (int)((p >> 16) & 15) == Rm) {
                            uint32_t imm = ror_(p & 0xff, ((p >> 8) & 15) * 2); N = imm; found = true;
                        }
                    }
                    if (!found || N > 1024) { why = "switch: no cmp bound"; return false; }
                    I.kind = Info::Switch;
                    body = fmt("switch (%s) {", RN[Rm]);
                    for (uint32_t i = 0; i <= N; i++) { uint32_t t = a + 8 + 4 * i; I.sw.push_back(t); body += fmt(" case %u: goto L_%08x;", i, t); }
                    body += " default: break; }";
                    return finish();
                }
                why = "dp: write to pc (computed jump)"; return false;
            }
            if (S && Rd == 15) { why = "dp: S with Rd=pc"; return false; }
            std::string pre; if (!op2(a, w, pre, why)) return false;
            std::string n = rv(Rn, a), d = RN[Rd];
            body = pre + " ";
            auto logical = [&](const std::string& e, bool write) {
                body += fmt("const uint32_t res = %s;", e.c_str());
                if (write) body += fmt(" %s = res;", d.c_str());
                if (S) body += " fN = res >> 31; fZ = (res == 0); fC = cy;";
            };
            auto arith = [&](const char* x, const char* y, const char* cin, const std::string& plain, bool write) {
                if (S) {
                    body += fmt("uint32_t res; ADDF(res, %s, %s, %s);", x, y, cin);
                    if (write) body += fmt(" %s = res;", d.c_str());
                } else body += fmt("%s = %s;", d.c_str(), plain.c_str());
            };
            std::string nn = "n_"; body += fmt("const uint32_t n_ = %s; ", n.c_str());
            switch (op) {
                case 0:  logical("n_ & b", true); break;
                case 1:  logical("n_ ^ b", true); break;
                case 2:  arith("n_", "~b", "1", "n_ - b", true); break;
                case 3:  arith("b", "~n_", "1", "b - n_", true); break;
                case 4:  arith("n_", "b", "0", "n_ + b", true); break;
                case 5:  arith("n_", "b", "fC", "n_ + b + fC", true); break;
                case 6:  arith("n_", "~b", "fC", "n_ + ~b + fC", true); break;
                case 7:  arith("b", "~n_", "fC", "b + ~n_ + fC", true); break;
                case 8:  logical("n_ & b", false); break;
                case 9:  logical("n_ ^ b", false); break;
                case 10: arith("n_", "~b", "1", "", false); break;
                case 11: arith("n_", "b", "0", "", false); break;
                case 12: logical("n_ | b", true); break;
                case 13: logical("b", true); break;
                case 14: logical("n_ & ~b", true); break;
                case 15: logical("~b", true); break;
            }
            return finish();
        }

        // ---------------- class 010 / 011: single data transfer (and ARMv6 media) ----------------
        if (cls == 2 || cls == 3) {
            if (cls == 3 && (w & 0x10)) {
                // media instructions: extend / rev
                if ((w & 0x0F8003F0) == 0x06800070) {
                    int ooo = (w >> 20) & 7, rot = ((w >> 10) & 3) * 8, Rm = w & 15;
                    if (Rd == 15 || Rm == 15) { why = "extend: pc"; return false; }
                    const char* cv = nullptr;
                    switch (ooo) { case 2: cv = "(uint32_t)(int32_t)(int8_t)"; break; case 3: cv = "(uint32_t)(int32_t)(int16_t)"; break;
                                   case 6: cv = "(uint32_t)(uint8_t)"; break;  case 7: cv = "(uint32_t)(uint16_t)"; break; }
                    if (!cv) { why = "extend16/sxtab16/uxtab16"; return false; }
                    std::string e = fmt("%sror32(%s, %d)", cv, RN[Rm], rot);
                    if (Rn != 15) e = fmt("%s + (%s)", RN[Rn], e.c_str());
                    body = fmt("%s = %s;", RN[Rd], e.c_str()); return finish();
                }
                if ((w & 0x0FFF0FF0) == 0x06BF0F30) { body = fmt("%s = bswap32(%s);", RN[Rd], rv(w & 15, a).c_str()); return finish(); }
                if ((w & 0x0FFF0FF0) == 0x06BF0FB0) { body = fmt("{ uint32_t v = %s; %s = ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu); }", RN[w & 15], RN[Rd]); return finish(); }
                if ((w & 0x0FFF0FF0) == 0x06FF0FB0) { body = fmt("{ uint32_t v = %s; %s = (uint32_t)(int32_t)(int16_t)(((v & 0xffu) << 8) | ((v >> 8) & 0xffu)); }", RN[w & 15], RN[Rd]); return finish(); }
                why = "media instruction"; return false;
            }
            bool I_ = (w >> 25) & 1, P = (w >> 24) & 1, U = (w >> 23) & 1, B = (w >> 22) & 1, W = (w >> 21) & 1, L = (w >> 20) & 1;
            if (!P && W) { why = "ldrt/strt"; return false; }
            std::string off;
            if (!I_) off = fmt("0x%xu", w & 0xfff);
            else {
                int Rm = w & 15; if ((w & 0x10) || Rm == 15) { why = "ldr/str odd register offset"; return false; }
                off = shiftExpr(RN[Rm], (w >> 5) & 3, (w >> 7) & 31);
            }
            bool wb = !P || W; if (wb && Rn == 15) { why = "wb with pc base"; return false; }
            std::string n = rv(Rn, a), op = U ? "+" : "-";
            // literal-pool fold: ldr rX, [pc, #imm] from read-only memory becomes an immediate
            if (L && !B && P && !W && !I_ && Rn == 15 && Rd != 15) {
                uint32_t imm = w & 0xfff, ea = U ? a + 8 + imm : a + 8 - imm, v;
                if (m.isReadOnly(ea) && !varAlt.count(ea) && m.read32(ea, v)) { body = fmt("%s = 0x%08xu;", RN[Rd], v); return finish(); }   // (a word that differs between builds is loaded at run time)
            }
            body = P ? fmt("uint32_t ea = %s %s %s;", n.c_str(), op.c_str(), off.c_str()) : fmt("uint32_t ea = %s;", n.c_str());
            std::string wbs;
            if (wb) wbs = P ? fmt(" %s = ea;", RN[Rn]) : fmt(" %s = ea %s %s;", RN[Rn], op.c_str(), off.c_str());
            if (L) {
                body += fmt(" const uint32_t v = %s;%s", B ? "rd8(ea)" : "rd32(ea)", wbs.c_str());
                if (Rd != 15) { body += fmt(" %s = v;", RN[Rd]); return finish(); }
                if (B) { why = "ldrb pc"; return false; }
                if (Rn == 13 && !P && U && !I_ && (w & 0xfff) == 4) { I.kind = Info::Return; body += " SAVE(); return;"; return finish(); }
                I.indirect = true;
                if (prevMovLr) body += " SAVE(); megrt::call_indirect(c, v); LOADALL();";
                else { I.kind = Info::Tail; body += " SAVE(); megrt::call_indirect(c, v); return;"; }
                return finish();
            }
            if (Rd == 15) { why = "str pc"; return false; }
            body += fmt(" const uint32_t sv = %s; %s(ea, sv);%s", RN[Rd], B ? "wr8" : "wr32", wbs.c_str());
            return finish();
        }

        // ---------------- class 100: load/store multiple ----------------
        if (cls == 4) {
            bool P = (w >> 24) & 1, U = (w >> 23) & 1, S = (w >> 22) & 1, W = (w >> 21) & 1, L = (w >> 20) & 1;
            uint32_t list = w & 0xffff;
            if (S) { why = "ldm/stm with S (user regs / cpsr)"; return false; }
            if (!list) { why = "ldm/stm empty list"; return false; }
            if (Rn == 15) { why = "ldm/stm pc base"; return false; }
            int cnt = __builtin_popcount(list); int delta = 4 * cnt;
            int start = U ? (P ? 4 : 0) : (P ? -delta : -delta + 4);
            body = fmt("const uint32_t nb_ = %s; uint32_t ea = nb_ %s %d;", RN[Rn], start >= 0 ? "+" : "-", start >= 0 ? start : -start);
            std::string wbs = W ? fmt(" %s = nb_ %s %d;", RN[Rn], U ? "+" : "-", delta) : "";
            bool hasPc = list & 0x8000;
            if (L) {
                body += wbs;                                         // writeback first: a loaded base register wins
                for (int r = 0; r < 16; r++) if (list & (1u << r)) {
                    if (r == 15) continue;
                    body += fmt(" %s = rd32(ea); ea += 4;", RN[r]);
                }
                if (hasPc) { I.kind = Info::Return; body += " SAVE(); return;"; }
            } else {
                if (hasPc) { why = "stm with pc"; return false; }
                for (int r = 0; r < 16; r++) if (list & (1u << r)) body += fmt(" wr32(ea, %s); ea += 4;", RN[r]);
                body += wbs;
            }
            return finish();
        }

        // ---------------- class 101: branch ----------------
        if (cls == 5) {
            int32_t imm = (int32_t)(w << 8) >> 6;
            uint32_t t = a + 8 + imm;
            if (((w >> 24) & 1) && setjmpStubs.count(t)) {           // BL _setjmp: a real host setjmp in this frame
                body = fmt("lr = 0x%08xu; { megrt::JmpSlot* js_ = megrt::jmp_slot(r0); "
                           "js_->saved[0] = r4; js_->saved[1] = r5; js_->saved[2] = r6; js_->saved[3] = r7; js_->saved[4] = r8; js_->saved[5] = r9; js_->saved[6] = r10; js_->saved[7] = r11; "
                           "js_->sp = sp; js_->lr = lr; "
                           "if (setjmp(js_->env) == 0) { r0 = 0; } "
                           "else { r4 = js_->saved[0]; r5 = js_->saved[1]; r6 = js_->saved[2]; r7 = js_->saved[3]; r8 = js_->saved[4]; r9 = js_->saved[5]; r10 = js_->saved[6]; r11 = js_->saved[7]; "
                           "sp = js_->sp; lr = js_->lr; r0 = js_->value; } }", a + 4);
                return finish();
            }
            if (((w >> 24) & 1) && sjljRegStubs.count(t)) {         // BL __Unwind_SjLj_Register(fc): register, then arm the landing-pad receiver.
                // SjLj EH: fc = SjLj_Function_Context {prev, call_site, data[4], personality, lsda, jbuf[fp, resume label, sp]} filled by the
                // prologue. The unwinder (runner HLE) host-longjmps here; like __builtin_longjmp we restore fp (r7) and sp from jbuf and continue
                // at the resume label. The receiver clobbers every other register, as on ARM (the function saved them in its prologue).
                body = fmt("lr = 0x%08xu; { const uint32_t fc_ = r0; SAVE(); megrt::call_import(c, 0x%08xu); LOADALL(); "
                           "megrt::JmpSlot* js_ = megrt::jmp_slot(fc_); "
                           "if (setjmp(js_->env) != 0) { r7 = rd32(fc_ + 0x20u); sp = rd32(fc_ + 0x28u); const uint32_t pad_ = rd32(fc_ + 0x24u); "
                           "/*SJLJ_DISPATCH*/ megrt::sjlj_bad_resume(fc_, pad_, 0x%08xu); } }", a + 4, t, f.addr);
                I.import = true;
                return finish();
            }
            if ((w >> 24) & 1) {                                     // BL
                if (isNoReturn(t)) {                                 // whatever follows (a literal pool) is not code
                    I.kind = Info::NoReturn;
                    body = fmt("lr = 0x%08xu; SAVE(); %s __builtin_trap();", a + 4, callStmt(t, I).c_str());
                    return finish();
                }
                body = fmt("lr = 0x%08xu; SAVE(); %s LOADALL();", a + 4, callStmt(t, I).c_str());
                return finish();
            }
            I.target = t; I.inFn = (t >= f.addr && t < f.addr + f.size);
            if (I.inFn) { I.kind = Info::Branch; body = fmt("goto L_%08x;", t); return finish(); }
            I.kind = Info::Tail;                                      // branch out of the function = tail call
            body = fmt("SAVE(); %s return;", callStmt(t, I).c_str());
            return finish();
        }

        // ---------------- class 110 / 111: coprocessor, VFP, svc ----------------
        if (cls == 6 || cls == 7) {
            if (cls == 7 && (w & 0x0F000000) == 0x0F000000) { why = "svc"; return false; }
            if (((w >> 8) & 0xe) == 0xa) {
                if (!vfp(a, w, I, body, why)) return false;
                return finish();
            }
            why = "coprocessor"; return false;
        }
        why = "undecoded class"; return false;
    }

    // ------------------------------------------------------------------------------------
    Result lift(const FnRec& f) const {
        Result R;
        if (f.thumb) { R.reason = "thumb function"; return R; }
        if (f.size < 4 || (f.size & 3)) { R.reason = "odd function size"; return R; }
        const uint32_t end = f.addr + f.size;
        std::map<uint32_t, uint32_t> words;          // visited instruction address -> word
        std::set<uint32_t> leaders; leaders.insert(f.addr);
        std::deque<uint32_t> work; work.push_back(f.addr);
        std::map<uint32_t, std::string> text;
        while (!work.empty()) {
            uint32_t a = work.front(); work.pop_front();
            while (true) {
                if (a < f.addr || a >= end) { R.reason = "control flow falls off function end"; if (a >= end && !words.empty()) return R; break; }
                if (words.count(a)) break;
                uint32_t w; if (!m.read32(a, w)) { R.reason = "unreadable code"; return R; }
                Info I; std::string T, why;
                if (!stepV(f, a, w, I, T, why)) {
                    R.reason = why; R.vfp = I.vfp;
                    char b[64]; std::snprintf(b, sizeof b, " @%08x [%08x]", a, w); R.reason += b; return R;
                }
                words[a] = w; text[a] = T; R.ninsn++;
                R.indirect |= I.indirect; R.import |= I.import; R.vfp |= I.vfp;
                for (uint32_t c : I.callees) R.callees.insert(c);
                if (I.kind == Info::Branch) { leaders.insert(I.target); work.push_back(I.target); if (I.al) break; }
                else if (I.kind == Info::Return || I.kind == Info::Tail || I.kind == Info::NoReturn) { if (I.al) break; }
                else if (I.kind == Info::Switch) { for (uint32_t t : I.sw) { leaders.insert(t); work.push_back(t); } }
                a += 4;
            }
        }
        // SjLj landing pads: in a function that calls __Unwind_SjLj_Register, the resume label stored in jbuf[1] is computed as
        // `ldr rX, [pc, #lit]` ... `add rY, pc, rX` (or `add/sub rY, pc, #imm`). Nothing branches there, so lift it as extra entry points.
        std::vector<uint32_t> pads;
        for (bool again = true; again;) {
            again = false; bool registers = false;
            for (auto& kv : words) { uint32_t w = kv.second; if ((w & 0x0F000000u) == 0x0B000000u) { int32_t imm = (int32_t)(w << 8) >> 6; if (sjljRegStubs.count(kv.first + 8 + imm)) registers = true; } }
            R.registers = registers; if (!registers) break;
            for (auto& kv : words) {
                uint32_t a = kv.first, w = kv.second, tgt = 0; bool hit = false;
                if ((w & 0x0FFF0FF0u) == 0x008F0000u) {                       // add rd, pc, rm (AL or not; no shift)
                    int rm = w & 15;
                    for (uint32_t back = 4; back <= 16 && !hit; back += 4) {   // the literal load a few instructions earlier
                        auto pw = words.find(a - back); if (pw == words.end()) break;
                        uint32_t p = pw->second;
                        if ((p & 0x0F7F0000u) == 0x051F0000u && (int)((p >> 12) & 15) == rm) {
                            uint32_t off = p & 0xFFF, la = (p & 0x00800000u) ? a - back + 8 + off : a - back + 8 - off, lit;
                            if (m.read32(la, lit)) { tgt = a + 8 + lit; hit = true; }
                        } else if ((int)((p >> 12) & 15) == rm) break;             // rm overwritten by something else
                    }
                } else if ((w & 0x0FEF0000u) == 0x028F0000u || (w & 0x0FEF0000u) == 0x024F0000u) {   // add/sub rd, pc, #imm (adr)
                    uint32_t imm8 = w & 0xFF, rot = ((w >> 8) & 15) * 2, imm = rot ? (imm8 >> rot) | (imm8 << (32 - rot)) : imm8;
                    tgt = ((w & 0x00E00000u) == 0x00800000u) ? a + 8 + imm : a + 8 - imm; hit = true;
                }
                if (!hit || tgt < f.addr || tgt >= end || (tgt & 3) || std::find(pads.begin(), pads.end(), tgt) != pads.end()) continue;
                pads.push_back(tgt); leaders.insert(tgt);                   // (already-decoded code still needs the label and a dispatch entry)
                if (!words.count(tgt)) { work.push_back(tgt); again = true; }
            }
            while (!work.empty()) {
                uint32_t a = work.front(); work.pop_front();
                while (true) {
                    if (a < f.addr || a >= end) { R.reason = "landing pad falls off function end"; return R; }
                    if (words.count(a)) break;
                    uint32_t w; if (!m.read32(a, w)) { R.reason = "unreadable code"; return R; }
                    Info I; std::string T, why;
                    if (!stepV(f, a, w, I, T, why)) { R.reason = "landing pad: " + why; R.vfp |= I.vfp; char b[64]; std::snprintf(b, sizeof b, " @%08x [%08x]", a, w); R.reason += b; return R; }
                    words[a] = w; text[a] = T; R.ninsn++;
                    R.indirect |= I.indirect; R.import |= I.import; R.vfp |= I.vfp;
                    for (uint32_t c : I.callees) R.callees.insert(c);
                    if (I.kind == Info::Branch) { leaders.insert(I.target); work.push_back(I.target); if (I.al) break; }
                    else if (I.kind == Info::Return || I.kind == Info::Tail || I.kind == Info::NoReturn) { if (I.al) break; }
                    else if (I.kind == Info::Switch) { for (uint32_t t : I.sw) { leaders.insert(t); work.push_back(t); } }
                    a += 4;
                }
            }
        }
        R.pads = pads;
        std::string dispatch;
        for (uint32_t p : pads) dispatch += fmt("if (pad_ == 0x%08xu) goto L_%08x; ", p, p);
        for (auto& kv : text) { size_t i = kv.second.find("/*SJLJ_DISPATCH*/"); if (i != std::string::npos) kv.second.replace(i, 17, dispatch); }
        // emit
        std::string out;
        out += fmt("void fn_%08x(megrt::Cpu* c) {  // %s\n", f.addr, f.sym.c_str());
        out += fmt("    megrt::CallTrace ct_(0x%08xu, c);\n", f.addr);
        out += "    uint32_t r0 = c->r[0], r1 = c->r[1], r2 = c->r[2], r3 = c->r[3], r4 = c->r[4], r5 = c->r[5], r6 = c->r[6],\n"
               "             r7 = c->r[7], r8 = c->r[8], r9 = c->r[9], r10 = c->r[10], r11 = c->r[11], r12 = c->r[12],\n"
               "             sp = c->r[13], lr = c->r[14];\n"
               "    uint32_t fN = 0, fZ = 0, fC = 0, fV = 0;\n";
        for (auto& kv : words) {
            if (leaders.count(kv.first)) out += fmt("L_%08x:;\n", kv.first);
            out += fmt("    /* %08x */ %s  // %s\n", kv.first, text[kv.first].c_str(), comment(kv.first, kv.second).c_str());
        }
        // anything that can fall through the last emitted instruction
        out += "    __builtin_trap();\n}\n";
        R.ok = true; R.code = out; return R;
    }
};

// ---------------------------------------------------------------------------------------
static std::vector<std::string> splitCsv(const std::string& s) {
    std::vector<std::string> o; std::string cur; bool q = false;
    for (size_t i = 0; i < s.size(); i++) {
        char ch = s[i];
        if (q) { if (ch == '"') { if (i + 1 < s.size() && s[i + 1] == '"') { cur += '"'; i++; } else q = false; } else cur += ch; }
        else if (ch == '"') q = true; else if (ch == ',') { o.push_back(cur); cur.clear(); } else cur += ch;
    }
    o.push_back(cur); return o;
}

static void writeIfChanged(const std::string& path, const std::string& content) {
    { std::ifstream in(path, std::ios::binary); if (in) { std::stringstream ss; ss << in.rdbuf(); if (ss.str() == content) return; } }
    std::ofstream out(path, std::ios::binary); out << content;
}

static const char* kPrelude =
    "// GENERATED by megrecomp-lift. Do not edit.\n"
    "#include \"lifted.h\"\n"
    "using namespace megrt;\n"
    "#define SAVE() do { c->r[0]=r0; c->r[1]=r1; c->r[2]=r2; c->r[3]=r3; c->r[4]=r4; c->r[5]=r5; c->r[6]=r6; c->r[7]=r7; \\\n"
    "    c->r[8]=r8; c->r[9]=r9; c->r[10]=r10; c->r[11]=r11; c->r[12]=r12; c->r[13]=sp; c->r[14]=lr; } while (0)\n"
    "#define LOADALL() do { r0=c->r[0]; r1=c->r[1]; r2=c->r[2]; r3=c->r[3]; r4=c->r[4]; r5=c->r[5]; r6=c->r[6]; r7=c->r[7]; \\\n"
    "    r8=c->r[8]; r9=c->r[9]; r10=c->r[10]; r11=c->r[11]; r12=c->r[12]; sp=c->r[13]; lr=c->r[14]; } while (0)\n"
    "#define ADDF(res, x, y, cin) do { const uint32_t x_ = (x), y_ = (y); const uint64_t t_ = (uint64_t)x_ + y_ + (cin); \\\n"
    "    res = (uint32_t)t_; fC = (uint32_t)(t_ >> 32); fV = ((~(x_ ^ y_) & (x_ ^ res)) >> 31) & 1u; fN = res >> 31; fZ = (res == 0); } while (0)\n\n";

int main(int argc, char** argv) {
    std::string macho, manifest, imports, outDir = "gen"; size_t shard = 300; std::set<uint32_t> only; std::vector<std::string> variants;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
        if (a == "--macho") macho = next(); else if (a == "--manifest") manifest = next(); else if (a == "--imports") imports = next();
        else if (a == "--variant") variants.push_back(next());
        else if (a == "--out") outDir = next(); else if (a == "--shard") shard = std::stoul(next());
        else if (a == "--only") { std::stringstream ss(next()); std::string t; while (std::getline(ss, t, ',')) only.insert((uint32_t)std::stoul(t, nullptr, 16)); }
        else { std::cerr << "unknown arg " << a << "\n"; return 2; }
    }
    if (macho.empty() || manifest.empty()) {
        std::cerr << "usage: megrecomp-lift --macho BIN --manifest function_manifest.csv [--out DIR] [--shard N] [--only hex,hex]\n"; return 2;
    }
    Lifter L; std::string err;
    if (!L.m.load(macho, err)) { std::cerr << err << "\n"; return 1; }
    if (cs_open(CS_ARCH_ARM, CS_MODE_ARM, &L.cs) != CS_ERR_OK) { std::cerr << "capstone init failed\n"; return 1; }
    if (auto* s = L.m.sectNamed("__symbol_stub4")) { L.stubLo = s->addr; L.stubHi = s->addr + s->size; }
    // Build variants: other copies of the game whose read-only segments have the same layout. For every word where any build differs
    // from the primary, varAlt[address] holds each variant's own word (in --variant order).
    std::vector<Macho> vars(variants.size());
    for (size_t vi = 0; vi < variants.size(); vi++) {
        if (!vars[vi].load(variants[vi], err)) { std::cerr << "--variant " << variants[vi] << ": " << err << "\n"; return 1; }
        for (const MachoSeg& sg : L.m.segs) {
            if ((sg.initprot & 2) || sg.name == "__LINKEDIT") continue;      // writable segments are loaded at run time anyway; __LINKEDIT is not loaded
            const MachoSeg* vs = nullptr; for (const MachoSeg& t : vars[vi].segs) if (t.name == sg.name) vs = &t;
            if (!vs || vs->vmaddr != sg.vmaddr || vs->vmsize != sg.vmsize || vs->filesize != sg.filesize) {
                std::cerr << "--variant " << variants[vi] << ": segment " << sg.name << " has a different layout: not a compatible build\n"; return 1; }
        }
    }
    for (const MachoSeg& sg : L.m.segs) {
        if ((sg.initprot & 2) || sg.name == "__LINKEDIT" || vars.empty()) continue;
        for (uint32_t a = sg.vmaddr; a + 4 <= sg.vmaddr + sg.filesize; a += 4) {
            uint32_t w0 = 0; L.m.read32(a, w0); std::vector<uint32_t> ws(vars.size()); bool differs = false;
            for (size_t vi = 0; vi < vars.size(); vi++) { vars[vi].read32(a, ws[vi]); differs |= ws[vi] != w0; }
            if (differs) L.varAlt[a] = ws;
        }
    }
    for (size_t vi = 0; vi < vars.size(); vi++) {
        size_t n = 0; for (auto& kv : L.varAlt) { uint32_t w0 = 0; L.m.read32(kv.first, w0); n += kv.second[vi] != w0; }
        std::cerr << "variant " << variants[vi] << ": " << n << " read-only words differ from the primary build\n";
    }

    std::ifstream mf(manifest); std::string line; std::getline(mf, line);
    while (std::getline(mf, line)) {
        auto c = splitCsv(line); if (c.size() < 6) continue;
        FnRec r; r.addr = (uint32_t)std::stoul(c[0], nullptr, 16); r.size = (uint32_t)std::stoul(c[1]); r.thumb = c[2] == "1"; r.sym = c[5];
        if (r.size) L.fns[r.addr] = r;
    }
    std::cerr << "manifest: " << L.fns.size() << " functions\n";

    if (!imports.empty()) {                          // imports.csv: stub_addr,symbol,group,action
        static const std::set<std::string> kNoRet = {"_abort", "_exit", "___assert_rtn", "__Unwind_SjLj_Resume",
            "_longjmp", "___cxa_throw", "___cxa_rethrow", "___cxa_call_unexpected", "_pthread_exit", "__exit", "_siglongjmp"};
        std::ifstream im(imports); std::string l; std::getline(im, l);
        while (std::getline(im, l)) { auto c = splitCsv(l); if (c.size() < 2) continue; uint32_t a = (uint32_t)std::stoul(c[0], nullptr, 16);
            if (kNoRet.count(c[1])) L.noretStubs.insert(a); if (c[1] == "_setjmp" || c[1] == "__setjmp") L.setjmpStubs.insert(a); if (c[1] == "__Unwind_SjLj_Register") L.sjljRegStubs.insert(a); }
        std::cerr << "no-return import stubs: " << L.noretStubs.size() << ", setjmp stubs: " << L.setjmpStubs.size() << "\n";
    }
    std::vector<FnRec> todo;
    for (auto& kv : L.fns) if (only.empty() || only.count(kv.first)) todo.push_back(kv.second);

    std::string cmd = "mkdir -p '" + outDir + "'"; if (system(cmd.c_str())) return 1;
    std::ostringstream hdr;
    hdr << "// GENERATED\n#pragma once\n#include \"megrt/rt.h\"\n";
    for (auto& kv : L.fns) hdr << "void fn_" << fmt("%08x", kv.first) << "(megrt::Cpu*);\n";
    writeIfChanged(outDir + "/lifted.h", hdr.str());
    std::ofstream rep(outDir + "/lift_report.csv");
    rep << "addr,size,status,reason,ninsn,indirect,import,vfp,callees,symbol\n";

    std::map<std::string, int> hist; size_t ok = 0, bad = 0, shardNo = 0, inShard = 0; std::ostringstream sf;
    std::vector<uint32_t> tableAddrs;
    size_t sjFns = 0, sjPads = 0, sjMulti = 0; std::vector<uint32_t> sjNone;   // SjLj landing-pad statistics
    auto flushShard = [&]() { if (shardNo > 0) writeIfChanged(outDir + fmt("/lifted_%03zu.cpp", shardNo - 1), sf.str()); };
    auto openShard = [&]() { flushShard(); sf.str(""); sf.clear(); shardNo++; sf << kPrelude; inShard = 0; };
    openShard();
    for (auto& f : todo) {
        if (inShard >= shard) openShard();
        Result R = L.lift(f);
        if (R.ok) { sf << R.code << "\n"; ok++; }
        else {
            sf << fmt("void fn_%08x(megrt::Cpu* c) { megrt::unsupported(c, 0x%08xu, \"%s\"); }\n\n", f.addr, f.addr, R.reason.substr(0, R.reason.find(" @")).c_str()); bad++;
            std::string key = R.reason.substr(0, R.reason.find(" @")); hist[key]++;
        }
        if (R.ok && R.registers) { sjFns++; sjPads += R.pads.size(); if (R.pads.empty()) sjNone.push_back(f.addr); if (R.pads.size() > 1) sjMulti++; }
        inShard++; tableAddrs.push_back(f.addr);
        std::string cl; for (uint32_t c : R.callees) cl += fmt("%08x;", c);
        std::string rs = R.reason; std::replace(rs.begin(), rs.end(), ',', ';');
        std::string sy = f.sym; std::replace(sy.begin(), sy.end(), ',', ';');
        rep << fmt("0x%08x,%u,%s,", f.addr, f.size, R.ok ? "ok" : "unsupported") << rs << "," << R.ninsn << "," << R.indirect << "," << R.import << "," << R.vfp << "," << cl << "," << sy << "\n";
    }
    flushShard();
    std::ostringstream tb;
    tb << "// GENERATED\n#include \"lifted.h\"\nnamespace megrt {\nconst FnEntry g_fn_table[] = {\n";
    for (uint32_t a : tableAddrs) tb << fmt("    {0x%08xu, fn_%08x},\n", a, a);
    tb << "};\nconst uint32_t g_fn_count = " << tableAddrs.size() << ";\n";
    // Build fingerprint (checked by the runner at startup, megrt::BuildCheck in rt.h): FNV-1a 64 over the read-only segments' words with
    // every build-variable word counted as 0, plus each known build's value of every variable word (build 0 = the primary --macho).
    {
        uint64_t h = 1469598103934665603ull; std::vector<std::pair<uint32_t, uint32_t>> ranges;
        for (const MachoSeg& sg : L.m.segs) {
            if ((sg.initprot & 2) || !sg.filesize || sg.name == "__LINKEDIT") continue; ranges.push_back({sg.vmaddr, sg.vmaddr + (sg.filesize & ~3u)});
            for (uint32_t a = sg.vmaddr; a + 4 <= sg.vmaddr + sg.filesize; a += 4) {
                uint32_t w = 0; if (!L.varAlt.count(a)) L.m.read32(a, w);
                for (int k = 0; k < 4; k++) { h ^= (w >> (8 * k)) & 0xff; h *= 1099511628211ull; }
            }
        }
        size_t nb = 1 + variants.size();
        tb << fmt("const uint64_t g_build_hash = 0x%016llxull;\n", (unsigned long long)h);
        tb << "const uint32_t g_build_ranges[][2] = {"; for (auto& r : ranges) tb << fmt("{0x%08xu, 0x%08xu}, ", r.first, r.second); tb << "};\n";
        tb << "const uint32_t g_build_range_count = " << ranges.size() << ";\nconst uint32_t g_build_count = " << nb << ";\n";
        tb << "const uint32_t g_build_var_count = " << L.varAlt.size() << ";\n";
        tb << "const uint32_t g_build_var_addr[] = {0"; for (auto& kv : L.varAlt) tb << fmt(",0x%xu", kv.first); tb << "};\n";
        tb << "const uint32_t g_build_var_word[] = {0";                       // build-major: build b's words at [1 + b * var_count + i]
        for (size_t b = 0; b < nb; b++) for (auto& kv : L.varAlt) { uint32_t w0 = 0; L.m.read32(kv.first, w0); tb << fmt(",0x%xu", b == 0 ? w0 : kv.second[b - 1]); }
        tb << "};\n";
    }
    tb << "}\n";
    writeIfChanged(outDir + "/lifted_table.cpp", tb.str());

    std::cerr << "lifted " << ok << " functions OK, " << bad << " unsupported\n";
    std::cerr << fmt("SjLj: %zu lifted functions register a frame; %zu landing pads found; %zu functions with >1 pad; %zu with none", sjFns, sjPads, sjMulti, sjNone.size());
    for (size_t i = 0; i < sjNone.size() && i < 10; i++) std::cerr << fmt(" %08x", sjNone[i]); std::cerr << "\n";
    std::vector<std::pair<int, std::string>> hv; for (auto& kv : hist) hv.push_back({kv.second, kv.first});
    std::sort(hv.rbegin(), hv.rend());
    for (size_t i = 0; i < hv.size() && i < 25; i++) std::cerr << fmt("  %6d  %s\n", hv[i].first, hv[i].second.c_str());
    return 0;
}
