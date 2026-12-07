// megrecomp runtime: the interface that lifted (generated) code compiles against.
#pragma once
#include <cstdint>
#include <cstring>
#include <cmath>
#include <cstddef>
#include <csetjmp>

namespace megrt {

// ---- guest CPU state --------------------------------------------------------
// Lifted functions cache registers in C locals and synchronise with this struct
// at function entry/exit and around every call.
struct Cpu {
    uint32_t r[16];                 // r13 = sp, r14 = lr, r15 unused (pc is never materialised)
    union {                         // VFPv2: s0..s31 overlay d0..d15
        uint32_t s[32];
        uint64_t d[16];
    };
    uint32_t fpscr;                 // only NZCV (bits 31:28) are modelled for now
};

// ---- guest memory -----------------------------------------------------------
// One contiguous 4 GiB host reservation; guest address A lives at g_mem + A.
extern uint8_t* g_mem;
bool mem_init();                                    // reserve address space (idempotent)
bool mem_map(uint32_t guest_addr, uint32_t size);   // commit read/write pages
void mem_shutdown();

template <class T> static inline T mem_load(uint32_t a)  { T v; std::memcpy(&v, g_mem + a, sizeof(T)); return v; }
template <class T> static inline void mem_store(uint32_t a, T v) { std::memcpy(g_mem + a, &v, sizeof(T)); }
static inline uint32_t rd8 (uint32_t a) { return mem_load<uint8_t>(a); }
static inline uint32_t rd16(uint32_t a) { return mem_load<uint16_t>(a); }
static inline uint32_t rd32(uint32_t a) { return mem_load<uint32_t>(a); }
static inline void wr8 (uint32_t a, uint32_t v) { mem_store<uint8_t>(a, (uint8_t)v); }
static inline void wr16(uint32_t a, uint32_t v) { mem_store<uint16_t>(a, (uint16_t)v); }
static inline void wr32(uint32_t a, uint32_t v) { mem_store<uint32_t>(a, v); }
static inline uint64_t rd64(uint32_t a) { return mem_load<uint64_t>(a); }
static inline void wr64(uint32_t a, uint64_t v) { mem_store<uint64_t>(a, v); }

// ---- ARM shifter / flag helpers (exact ARM semantics) ----------------------
static inline uint32_t ror32(uint32_t v, unsigned n) { n &= 31; return n ? (v >> n) | (v << (32 - n)) : v; }
static inline uint32_t sh_lsl(uint32_t v, uint32_t n, uint32_t& c) {
    if (n == 0) return v;
    if (n < 32) { c = (v >> (32 - n)) & 1; return v << n; }
    if (n == 32) { c = v & 1; return 0; }
    c = 0; return 0;
}
static inline uint32_t sh_lsr(uint32_t v, uint32_t n, uint32_t& c) {
    if (n == 0) return v;
    if (n < 32) { c = (v >> (n - 1)) & 1; return v >> n; }
    if (n == 32) { c = v >> 31; return 0; }
    c = 0; return 0;
}
static inline uint32_t sh_asr(uint32_t v, uint32_t n, uint32_t& c) {
    if (n == 0) return v;
    if (n < 32) { c = (v >> (n - 1)) & 1; return (uint32_t)((int32_t)v >> n); }
    c = v >> 31; return (uint32_t)((int32_t)v >> 31);
}
static inline uint32_t sh_ror(uint32_t v, uint32_t n, uint32_t& c) {
    if (n == 0) return v;
    n &= 31;
    if (n == 0) { c = v >> 31; return v; }
    c = (v >> (n - 1)) & 1; return ror32(v, n);
}
static inline uint32_t sh_rrx(uint32_t v, uint32_t& c) { uint32_t o = (c << 31) | (v >> 1); c = v & 1; return o; }
static inline uint32_t bswap32(uint32_t v) { return (v >> 24) | ((v >> 8) & 0xff00u) | ((v << 8) & 0xff0000u) | (v << 24); }
static inline uint32_t clz32(uint32_t v) { if (!v) return 32; uint32_t n = 0; while (!(v & 0x80000000u)) { v <<= 1; n++; } return n; }


// ---- VFPv2 arithmetic on raw bit patterns, with ARM NaN semantics -----------------------
// ARM (FPSCR.DN = 0): a signalling-NaN operand is quieted and returned, else a quiet-NaN
// operand is returned (op1 first); an invalid operation with no NaN input yields the default
// NaN 0x7FC00000. x86 SSE disagrees (it returns 0xFFC00000), so results are fixed up here.
// Generated code must be compiled with FP contraction disabled (see CMakeLists.txt).
static inline float    u2f(uint32_t u) { float f; std::memcpy(&f, &u, 4); return f; }
static inline uint32_t f2u(float f)    { uint32_t u; std::memcpy(&u, &f, 4); return u; }
static inline double   u2d(uint64_t u) { double f; std::memcpy(&f, &u, 8); return f; }
static inline uint64_t d2u(double f)   { uint64_t u; std::memcpy(&u, &f, 8); return u; }
static inline bool nan32(uint32_t x)  { return (x & 0x7f800000u) == 0x7f800000u && (x & 0x007fffffu); }
static inline bool snan32(uint32_t x) { return nan32(x) && !(x & 0x00400000u); }
static inline bool nan64(uint64_t x)  { return (x & 0x7ff0000000000000ull) == 0x7ff0000000000000ull && (x & 0x000fffffffffffffull); }
static inline bool snan64(uint64_t x) { return nan64(x) && !(x & 0x0008000000000000ull); }
static inline uint32_t vfix32(uint32_t a, uint32_t b, uint32_t r) {
    if (!nan32(r)) return r;
    if (snan32(a)) return a | 0x00400000u; if (snan32(b)) return b | 0x00400000u;
    if (nan32(a)) return a; if (nan32(b)) return b; return 0x7fc00000u;
}
static inline uint64_t vfix64(uint64_t a, uint64_t b, uint64_t r) {
    if (!nan64(r)) return r;
    if (snan64(a)) return a | 0x0008000000000000ull; if (snan64(b)) return b | 0x0008000000000000ull;
    if (nan64(a)) return a; if (nan64(b)) return b; return 0x7ff8000000000000ull;
}
static inline uint32_t vf_add(uint32_t a, uint32_t b) { return vfix32(a, b, f2u(u2f(a) + u2f(b))); }
static inline uint32_t vf_sub(uint32_t a, uint32_t b) { return vfix32(a, b, f2u(u2f(a) - u2f(b))); }
static inline uint32_t vf_mul(uint32_t a, uint32_t b) { return vfix32(a, b, f2u(u2f(a) * u2f(b))); }
static inline uint32_t vf_div(uint32_t a, uint32_t b) { return vfix32(a, b, f2u(u2f(a) / u2f(b))); }
static inline uint32_t vf_sqrt(uint32_t a) { return vfix32(a, a, f2u(std::sqrt(u2f(a)))); }
static inline uint32_t vf_neg(uint32_t a) { return a ^ 0x80000000u; }
static inline uint32_t vf_abs(uint32_t a) { return a & 0x7fffffffu; }
static inline uint64_t vd_add(uint64_t a, uint64_t b) { return vfix64(a, b, d2u(u2d(a) + u2d(b))); }
static inline uint64_t vd_sub(uint64_t a, uint64_t b) { return vfix64(a, b, d2u(u2d(a) - u2d(b))); }
static inline uint64_t vd_mul(uint64_t a, uint64_t b) { return vfix64(a, b, d2u(u2d(a) * u2d(b))); }
static inline uint64_t vd_div(uint64_t a, uint64_t b) { return vfix64(a, b, d2u(u2d(a) / u2d(b))); }
static inline uint64_t vd_sqrt(uint64_t a) { return vfix64(a, a, d2u(std::sqrt(u2d(a)))); }
static inline uint64_t vd_neg(uint64_t a) { return a ^ 0x8000000000000000ull; }
static inline uint64_t vd_abs(uint64_t a) { return a & 0x7fffffffffffffffull; }

// VCMP/VCMPE: NZCV into FPSCR[31:28]  (less 1000, equal 0110, greater 0010, unordered 0011)
static inline void vfp_set_nzcv(Cpu* c, uint32_t f) { c->fpscr = (c->fpscr & 0x0fffffffu) | (f << 28); }
static inline void vf_cmp(Cpu* c, uint32_t a, uint32_t b) {
    float x = u2f(a), y = u2f(b);
    vfp_set_nzcv(c, (nan32(a) || nan32(b)) ? 0x3 : x < y ? 0x8 : x == y ? 0x6 : 0x2);
}
static inline void vd_cmp(Cpu* c, uint64_t a, uint64_t b) {
    double x = u2d(a), y = u2d(b);
    vfp_set_nzcv(c, (nan64(a) || nan64(b)) ? 0x3 : x < y ? 0x8 : x == y ? 0x6 : 0x2);
}

// conversions (saturating; NaN -> 0; rz = round toward zero, else round-to-nearest-even)
static inline uint32_t sat_s32(double x) { if (x >= 2147483648.0) return 0x7fffffffu; if (x <= -2147483648.0) return 0x80000000u; return (uint32_t)(int32_t)x; }
static inline uint32_t sat_u32(double x) { if (!(x > 0.0)) return 0; if (x >= 4294967296.0) return 0xffffffffu; return (uint32_t)x; }
static inline uint32_t vf_to_s32(uint32_t a, bool rz) { double x = u2f(a); if (x != x) return 0; return sat_s32(rz ? std::trunc(x) : std::nearbyint(x)); }
static inline uint32_t vf_to_u32(uint32_t a, bool rz) { double x = u2f(a); if (x != x) return 0; return sat_u32(rz ? std::trunc(x) : std::nearbyint(x)); }
static inline uint32_t vd_to_s32(uint64_t a, bool rz) { double x = u2d(a); if (x != x) return 0; return sat_s32(rz ? std::trunc(x) : std::nearbyint(x)); }
static inline uint32_t vd_to_u32(uint64_t a, bool rz) { double x = u2d(a); if (x != x) return 0; return sat_u32(rz ? std::trunc(x) : std::nearbyint(x)); }
static inline uint32_t vf_from_s32(uint32_t a) { return f2u((float)(int32_t)a); }
static inline uint32_t vf_from_u32(uint32_t a) { return f2u((float)a); }
static inline uint64_t vd_from_s32(uint32_t a) { return d2u((double)(int32_t)a); }
static inline uint64_t vd_from_u32(uint32_t a) { return d2u((double)a); }
static inline uint32_t vcvt_f32_f64(uint64_t a) {              // double -> single
    if (nan64(a)) return (uint32_t)((a >> 32) & 0x80000000u) | 0x7fc00000u | (uint32_t)((a >> 29) & 0x003fffffu);
    return f2u((float)u2d(a));
}
static inline uint64_t vcvt_f64_f32(uint32_t a) {              // single -> double
    if (nan32(a)) return ((uint64_t)(a & 0x80000000u) << 32) | 0x7ff8000000000000ull | ((uint64_t)(a & 0x003fffffu) << 29);
    return d2u((double)u2f(a));
}

// ---- setjmp / longjmp ---------------------------------------------------------------------------------------------------
// setjmp returns twice, so it cannot be an HLE call: the lifter emits a real host setjmp INLINE in the calling lifted function,
// and longjmp (an HLE function) does a host longjmp back to it. Slots are keyed by the guest's jmp_buf address (we never write
// into the guest buffer). On the second return the lifted code restores r4-r11, sp and lr as ARM longjmp does.
struct JmpSlot { std::jmp_buf env; uint32_t saved[8]; uint32_t sp, lr, value; };
JmpSlot* jmp_slot(uint32_t guestBuf);                 // created on first use; stable address
JmpSlot* jmp_find(uint32_t guestBuf);                 // nullptr if setjmp was never called on this buffer
// C++ exceptions (SjLj): after BL __Unwind_SjLj_Register the lifter arms jmp_slot(fc) in the calling function; the unwinder (runner HLE)
// host-longjmps to it to enter a landing pad. Called when the resume label in fc->jbuf[1] is not one the lifter found in that function.
[[noreturn]] void sjlj_bad_resume(uint32_t fc, uint32_t label, uint32_t fn);
// Build variants: an instruction that differs between known builds of the game is lifted once per build and selected by the code word
// in memory; this is called when the word is none of them (the runner's startup check should have refused such a build already).
[[noreturn]] void build_mismatch(uint32_t addr);
// Build fingerprint, generated into lifted_table.cpp (see lifter --variant). Arrays are 1-based: element 0 is a placeholder.
extern const uint64_t g_build_hash; extern const uint32_t g_build_ranges[][2]; extern const uint32_t g_build_range_count, g_build_count, g_build_var_count;
extern const uint32_t g_build_var_addr[]; extern const uint32_t g_build_var_word[];

// ---- call tracing -------------------------------------------------------------------------------------------------------
// Every lifted function starts with a CallTrace guard. It costs one predictable branch when tracing is off. When on (runner
// --trace-fn / --trace-all) it logs calls with r0-r3 on entry and r0 on return. Output is symbolized by tools/symbolize.py.
extern uint32_t g_traceMode;                           // 0 = off
extern bool g_traceRootsConfigured;                    // trace_config() ran (the runner may switch g_traceMode on later)
void trace_enter(uint32_t addr, Cpu* c);
void trace_exit(uint32_t addr, Cpu* c);
void trace_config(const uint32_t* roots, size_t n, bool all, uint32_t maxLines);
struct CallTrace {
    uint32_t a; Cpu* c; bool on;
    CallTrace(uint32_t a_, Cpu* c_) : a(a_), c(c_), on(g_traceMode != 0) { if (on) trace_enter(a, c); }
    ~CallTrace() { if (on) trace_exit(a, c); }
};

// ---- function table / dispatch ---------------------------------------------
using GuestFn = void (*)(Cpu*);
struct FnEntry { uint32_t addr; GuestFn fn; };
extern const FnEntry g_fn_table[];          // generated, sorted by addr
extern const uint32_t g_fn_count;           // generated

GuestFn lookup_fn(uint32_t addr);           // strips Thumb bit; nullptr if unknown
void call_indirect(Cpu* c, uint32_t target);// table lookup, then call; aborts via hook if unresolved
void call_import(Cpu* c, uint32_t stub);    // HLE entry point for imported symbols (stub address)
[[noreturn]] void unsupported(Cpu* c, uint32_t fn, const char* why);

// Test/diagnostic hook: called with the failing target before aborting.
extern void (*g_unresolved_hook)(uint32_t target, const char* kind);

// Full-runtime hooks. A hook returns true if it handled the call (and left results in c->r[]).
// If no hook handles it, call_import / call_indirect abort (this is what the difftest harness wants).
extern bool (*g_import_hook)(Cpu* c, uint32_t stub);       // `bl <symbol stub>`
extern bool (*g_indirect_hook)(Cpu* c, uint32_t target);   // call through a pointer that is not a lifted function

} // namespace megrt
