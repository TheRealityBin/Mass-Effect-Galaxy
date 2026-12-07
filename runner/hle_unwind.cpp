// C++ exception unwinding: libgcc's SjLj unwinder (unwind-sjlj.c) re-implemented on the host. The game's own libstdc++ (statically
// linked guest code: __cxa_throw, __gxx_personality_sj0, __cxa_begin_catch, ...) is used unchanged; only the 13 _Unwind_* imports are here.
//
// SjLj in short. Every function with cleanups or handlers keeps a SjLj_Function_Context in its frame:
//   +0x00 prev   +0x04 call_site   +0x08 data[4]   +0x18 personality   +0x1c lsda   +0x20 jbuf[0] fp   +0x24 jbuf[1] resume label   +0x28 jbuf[2] sp
// and links it into a per-thread chain with _Unwind_SjLj_Register / Unregister. Raising walks that chain twice (search, then cleanup),
// calling each frame's personality routine. "Installing" a frame = make it the chain head and __builtin_longjmp into its jbuf.
// That last step is the recompilation-specific part: the lifter arms a host setjmp (megrt::jmp_slot(fc)) right after every
// BL __Unwind_SjLj_Register, and on the second return restores fp/sp from jbuf and jumps to the resume label (lifter/main.cpp).
//
// _Unwind_Exception (generic layout, as __cxa_throw fills it): +0 exception_class (u64), +8 exception_cleanup, +0xc private_1, +0x10 private_2;
// the thrown object follows the 0x14-byte header, and __cxa_exception (exceptionType at -0x2c from the header) precedes it.
#include "hle.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

using namespace megrt;

namespace hle {
namespace {
enum : uint32_t { URC_NO_REASON = 0, URC_FOREIGN_EXCEPTION_CAUGHT = 1, URC_FATAL_PHASE2_ERROR = 2, URC_FATAL_PHASE1_ERROR = 3, URC_END_OF_STACK = 5,
                  URC_HANDLER_FOUND = 6, URC_INSTALL_CONTEXT = 7, URC_CONTINUE_UNWIND = 8 };
enum : uint32_t { UA_SEARCH_PHASE = 1, UA_CLEANUP_PHASE = 2, UA_HANDLER_FRAME = 4 };
constexpr uint32_t FC_PREV = 0x00, FC_CALL_SITE = 0x04, FC_DATA = 0x08, FC_PERSONALITY = 0x18, FC_LSDA = 0x1c;
constexpr uint32_t UE_CLASS = 0x00, UE_CLEANUP = 0x08, UE_PRIVATE1 = 0x0c, UE_PRIVATE2 = 0x10;

uint32_t g_top = 0;                     // head of the function-context chain (the guest runs on one thread)
uint64_t g_registrations = 0, g_raises = 0, g_installs = 0;
bool g_traceEh = false;                 // MEG_TRACE_EH=1: log every raise, personality call and install

// _Unwind_Context is just {fc}. Contexts live in guest memory because the personality routine receives a pointer to one and passes it
// back to the accessors below. A small ring is enough: a raise uses two, and nested raises (a throw inside a cleanup) are shallow.
uint32_t new_context(uint32_t fc) {
    static uint32_t ring = 0, next = 0; const uint32_t n = 64;
    if (!ring) ring = gdata(4 * n, 16);
    uint32_t ctx = ring + 4 * (next++ % n); wr32(ctx, fc); return ctx;
}
uint32_t ctx_fc(uint32_t ctx) { return rd32(ctx); }

std::string type_name(uint32_t ue) {   // for log lines: the thrown type's mangled name, from __cxa_exception::exceptionType
    uint32_t ti = rd32(ue - 0x2c), nm = ti ? rd32(ti + 4) : 0;
    return nm ? std::string(P(nm)) : std::string("?");
}

// personality(int version, _Unwind_Action actions, u64 exceptionClass, _Unwind_Exception*, _Unwind_Context*): r0, r1, r2:r3, then two stack words.
uint32_t call_personality(Cpu* c, uint32_t fn, uint32_t actions, uint32_t ue, uint32_t ctx) {
    Cpu sub = *c;
    uint32_t sp = (c->r[13] - 16) & ~7u; wr32(sp, ue); wr32(sp + 4, ctx);
    sub.r[0] = 1; sub.r[1] = actions; sub.r[2] = rd32(ue + UE_CLASS); sub.r[3] = rd32(ue + UE_CLASS + 4);
    sub.r[13] = sp; sub.r[14] = 0xFFFF0000u;
    call_indirect(&sub, fn);
    if (g_traceEh) std::fprintf(stderr, "[eh]   personality(actions=%u) for frame 0x%08x (call_site %d) -> %u\n", actions, ctx_fc(ctx), (int)rd32(ctx_fc(ctx) + FC_CALL_SITE), sub.r[0]);
    return sub.r[0];
}
// uw_frame_state_for: the frame's personality, or 0 when the frame is not in a call-site region (call_site == -1).
uint32_t frame_personality(uint32_t fc) { return rd32(fc + FC_CALL_SITE) == 0xFFFFFFFFu ? 0 : rd32(fc + FC_PERSONALITY); }

uint32_t phase2(Cpu* c, uint32_t ue, uint32_t& fc) {
    for (;;) {
        if (!fc) return URC_FATAL_PHASE2_ERROR;
        bool match = fc == rd32(ue + UE_PRIVATE2);
        if (uint32_t pers = frame_personality(fc)) {
            uint32_t code = call_personality(c, pers, UA_CLEANUP_PHASE | (match ? UA_HANDLER_FRAME : 0), ue, new_context(fc));
            if (code == URC_INSTALL_CONTEXT) return code;
            if (code != URC_CONTINUE_UNWIND) return URC_FATAL_PHASE2_ERROR;
        }
        if (match) { std::fprintf(stderr, "FATAL: [eh] the handler frame 0x%08x did not install a context in phase 2\n", fc); std::abort(); }
        fc = rd32(fc + FC_PREV);
    }
}
[[noreturn]] void install(uint32_t fc) {
    g_installs++; g_top = fc;
    JmpSlot* js = jmp_find(fc);
    if (g_traceEh) std::fprintf(stderr, "[eh]   install frame 0x%08x -> resume label 0x%08x, call_site %d\n", fc, rd32(fc + 0x24), (int)rd32(fc + FC_CALL_SITE));
    if (!js) { std::fprintf(stderr, "FATAL: [eh] no landing-pad receiver armed for frame 0x%08x (resume label 0x%08x)\n", fc, rd32(fc + 0x24)); std::abort(); }
    std::longjmp(js->env, 1);
}
uint32_t raise(Cpu* c, uint32_t ue) {
    g_raises++;
    static int logged = 0;
    if (g_traceEh || logged++ < 20) std::fprintf(stderr, "[eh] throw %s (exception 0x%08x)\n", type_name(ue).c_str(), ue);
    uint32_t fc = g_top;
    for (;;) {                                                       // phase 1: search
        if (!fc) { std::fprintf(stderr, "[eh] no handler for %s: _Unwind_RaiseException returns END_OF_STACK (the game will call std::terminate)\n", type_name(ue).c_str()); return URC_END_OF_STACK; }
        if (uint32_t pers = frame_personality(fc)) {
            uint32_t code = call_personality(c, pers, UA_SEARCH_PHASE, ue, new_context(fc));
            if (code == URC_HANDLER_FOUND) break;
            if (code != URC_CONTINUE_UNWIND) return URC_FATAL_PHASE1_ERROR;
        }
        fc = rd32(fc + FC_PREV);
    }
    wr32(ue + UE_PRIVATE1, 0); wr32(ue + UE_PRIVATE2, fc);           // private_2 identifies the handler frame (uw_identify_context = fc)
    uint32_t cur = g_top, code = phase2(c, ue, cur);
    if (code != URC_INSTALL_CONTEXT) return code;
    install(cur);
}

#define FN(n) void n(Cpu* c)
FN(u_register)   { uint32_t fc = arg(c, 0); wr32(fc + FC_PREV, g_top); g_top = fc; g_registrations++; }
FN(u_unregister) { g_top = rd32(arg(c, 0) + FC_PREV); }
FN(u_raise)      { ret(c, raise(c, arg(c, 0))); }
FN(u_resume) {                                                       // continue unwinding after a cleanup landing pad
    uint32_t ue = arg(c, 0);
    if (rd32(ue + UE_PRIVATE1)) { std::fprintf(stderr, "FATAL: [eh] forced unwinding is not supported\n"); std::abort(); }
    uint32_t cur = g_top, code = phase2(c, ue, cur);
    if (code != URC_INSTALL_CONTEXT) { std::fprintf(stderr, "FATAL: [eh] _Unwind_SjLj_Resume: phase 2 failed (%u)\n", code); std::abort(); }
    install(cur);
}
FN(u_resume_or_rethrow) {                                            // __cxa_rethrow: a fresh raise; returns if nobody catches it
    uint32_t ue = arg(c, 0);
    if (rd32(ue + UE_PRIVATE1)) { std::fprintf(stderr, "FATAL: [eh] forced unwinding is not supported\n"); std::abort(); }
    ret(c, raise(c, ue));
}
FN(u_delete) { uint32_t ue = arg(c, 0), fn = rd32(ue + UE_CLEANUP); if (fn) call_guest(c, fn, URC_FOREIGN_EXCEPTION_CAUGHT, ue); }
FN(u_getIP)     { ret(c, rd32(ctx_fc(arg(c, 0)) + FC_CALL_SITE) + 1); }
FN(u_setIP)     { wr32(ctx_fc(arg(c, 0)) + FC_CALL_SITE, arg(c, 1) - 1); }
FN(u_setGR)     { uint32_t i = arg(c, 1); if (i < 4) wr32(ctx_fc(arg(c, 0)) + FC_DATA + 4 * i, arg(c, 2)); }
FN(u_getLSDA)   { ret(c, rd32(ctx_fc(arg(c, 0)) + FC_LSDA)); }
FN(u_zero)      { ret(c, 0); }                                       // GetRegionStart, GetDataRelBase, GetTextRelBase: 0 for SjLj
}  // namespace

uint64_t sjlj_registrations() { return g_registrations; }

// runner --eh-selftest [uncaught]: exercise real guest exception paths before main(). Addresses are for this binary (MEGalaxy 1.1):
//   0x003036bc std::basic_ostream<char>::flush()   try { rdbuf()->pubsync() } catch (...) { _M_setstate(badbit) }  -> returns normally
//   0x0003c7c4 std::__throw_runtime_error(const char*)   allocates + throws a real std::runtime_error through __cxa_throw
// "caught": a fake ostream whose streambuf's sync() (vtable slot 0x18) is __throw_runtime_error. Expect flush() to return the stream with
// badbit set, the chain head restored, and no growth across 1000 repetitions. "uncaught": throw with no handler -> std::terminate ->
// __verbose_terminate_handler (which rethrows and catches to print what()) -> abort.
int eh_selftest(Cpu* c, const std::string& mode) {
    const uint32_t kFlush = 0x003036bc, kThrowRuntime = 0x0003c7c4;
    if (mode == "uncaught") {
        uint32_t msg = gdata(64); std::strcpy(P(msg), "eh-selftest: nobody catches this");
        std::fprintf(stderr, "[eh-selftest] throwing std::runtime_error with no handler; expect libstdc++'s terminate message and abort\n");
        call_guest(c, kThrowRuntime, msg);
        std::fprintf(stderr, "[eh-selftest] FAIL: __throw_runtime_error returned\n"); return 1;
    }
    // "cleanup": the streambuf's sync() is std::numpunct<char>::~numpunct() (0x003132d8, cleanup-only frame): it deletes _M_data (this+8)
    // through its vtable slot +4, which here throws; its landing pad runs locale::facet::~facet() and calls _Unwind_SjLj_Resume, and the
    // exception must then reach flush()'s catch. Two installs per throw. (Both cases run by default.)
    const uint32_t kNumpunctDtor = 0x003132d8;
    int total = 0;
    for (const char* kase : {"caught", "cleanup"}) {
        if (mode != "caught" && mode != kase) continue;
        bool cleanup = std::string(kase) == "cleanup";
        int failures = 0; const int N = 1000; uint32_t top0 = g_top; uint64_t raises0 = g_raises, installs0 = g_installs;
        for (int i = 0; i < N; i++) {
            uint32_t A = gmalloc(0x200), V = gmalloc(0x40), S = gmalloc(0x40), W = gmalloc(0x40), D = gmalloc(0x20), X = gmalloc(0x20);
            for (uint32_t p : {A}) std::memset(P(p), 0, 0x200);
            for (uint32_t p : {V, S, W}) std::memset(P(p), 0, 0x40);
            for (uint32_t p : {D, X}) std::memset(P(p), 0, 0x20);
            wr32(A, V + 0x10); wr32(V + 0x10 - 0xc, 0x100);                // ostream vptr; vbase offset to basic_ios = 0x100
            uint32_t ios = A + 0x100; wr32(ios + 0x10, 0); wr32(ios + 0x14, 0); wr32(ios + 0x78, S);   // exceptions() = 0, state = good, rdbuf()
            wr32(S, W);                                                     // streambuf vptr
            if (!cleanup) wr32(W + 0x18, kThrowRuntime);                    // sync() throws directly
            else { wr32(W + 0x18, kNumpunctDtor); wr32(S + 8, D); wr32(D, X); wr32(X + 4, kThrowRuntime); }   // sync() = ~numpunct; _M_data's dtor throws
            Cpu sub = *c; sub.r[0] = A; sub.r[14] = 0xFFFF0000u;
            call_indirect(&sub, kFlush);
            bool ok = sub.r[0] == A && (rd32(ios + 0x14) & 1) && g_top == top0 && (!cleanup || rd32(S) != W);   // (cleanup: the destructors rewrote S's vptr)
            if (!ok && failures++ < 5) std::fprintf(stderr, "[eh-selftest] %s iteration %d FAILED: flush returned 0x%08x (want 0x%08x), state %u (want badbit), chain head 0x%08x (want 0x%08x)\n",
                                                    kase, i, sub.r[0], A, rd32(ios + 0x14), g_top, top0);
            for (uint32_t p : {A, V, S, W, D, X}) gfree(p);
        }
        std::fprintf(stderr, "[eh-selftest] %s: %d/%d passed; %llu raises, %llu context installs\n", kase, N - failures, N,
                     (unsigned long long)(g_raises - raises0), (unsigned long long)(g_installs - installs0));
        total += failures;
    }
    return total ? 1 : 0;
}
void register_unwind() {
    if (const char* e = std::getenv("MEG_TRACE_EH")) g_traceEh = *e && *e != '0';
    reg("__Unwind_SjLj_Register", u_register); reg("__Unwind_SjLj_Unregister", u_unregister);
    reg("__Unwind_SjLj_RaiseException", u_raise); reg("__Unwind_SjLj_Resume", u_resume); reg("__Unwind_SjLj_Resume_or_Rethrow", u_resume_or_rethrow);
    reg("__Unwind_DeleteException", u_delete); reg("__Unwind_GetIP", u_getIP); reg("__Unwind_SetIP", u_setIP); reg("__Unwind_SetGR", u_setGR);
    reg("__Unwind_GetLanguageSpecificData", u_getLSDA); reg("__Unwind_GetRegionStart", u_zero);
    reg("__Unwind_GetDataRelBase", u_zero); reg("__Unwind_GetTextRelBase", u_zero);
}
}
