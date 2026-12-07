// megrecomp-run: boots the recompiled game on the host.
//   megrecomp-run --macho BIN --report lift_report.csv --root <bundle dir> [--trace] [--continue] [--stop-at-main]
#include "hle.h"
#include "objc_internal.h"
#include <algorithm>
#include <csignal>
#ifndef _WIN32
#include <execinfo.h>
#endif
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>

using namespace megrt;
namespace hle { void print_obj_stats(); void dump_host_methods(const char* path); uint32_t atexit_count(); uint64_t sjlj_registrations(); int eh_selftest(megrt::Cpu* c, const std::string& mode); }

static hle::Image g_image;
static std::map<std::string, uint64_t> g_calls;
static std::set<std::string> g_missing;
static std::set<uint32_t> g_unsupported;
static bool g_trace = false, g_continue = false, g_stopAtUIApp = false;
static std::string g_phase = "startup";
static std::string g_lastImport = "(none)";

static std::vector<uint32_t> g_peeks;                       // --peek ADDR: print the C string at ADDR in the final summary (import-area strings are permanent)
static void summary(const char* why) {
    if (std::getenv("MEG_OBJ_STATS")) hle::print_obj_stats();
    std::fflush(stdout);
    for (uint32_t a : g_peeks) std::fprintf(stderr, "[peek] 0x%08x = \"%s\"\n", a, hle::cstr(a).c_str());
    std::fprintf(stderr, "\n==== %s ====\n", why);
    std::fprintf(stderr, "phase: %s | last import: %s\n", g_phase.c_str(), g_lastImport.c_str());
    std::vector<std::pair<uint64_t, std::string>> v;
    uint64_t total = 0; for (auto& kv : g_calls) { v.push_back({kv.second, kv.first}); total += kv.second; }
    std::sort(v.rbegin(), v.rend());
    std::fprintf(stderr, "import calls: %llu total, %zu distinct\n", (unsigned long long)total, v.size());
    for (size_t i = 0; i < v.size() && i < 25; i++) std::fprintf(stderr, "  %9llu  %s%s\n", (unsigned long long)v[i].first, v[i].second.c_str(), hle::find(v[i].second) ? "" : "   <-- MISSING");
    if (!g_missing.empty()) { std::fprintf(stderr, "missing imports hit (%zu):", g_missing.size()); for (auto& m : g_missing) std::fprintf(stderr, " %s", m.c_str()); std::fprintf(stderr, "\n"); }
    std::fprintf(stderr, "atexit registrations: %u | SjLj frame registrations: %llu\n", hle::atexit_count(), (unsigned long long)hle::sjlj_registrations());
}

#ifdef _WIN32
namespace platform { void install_fault_handlers(void (*cb)(const char*, uintptr_t)); }
static void onWinFault(const char* kind, uintptr_t a) {
    uintptr_t base = (uintptr_t)g_mem;
    if (g_mem && a >= base && a < base + 0x100000000ull) std::fprintf(stderr, "\nFATAL: %s, guest address 0x%08x (outside mapped memory)\n", kind, (uint32_t)(a - base));
    else std::fprintf(stderr, "\nFATAL: %s at host address %p\n", kind, (void*)a);
    summary("crash"); std::fflush(nullptr); std::_Exit(3);
}
#else
static void onFault(int sig, siginfo_t* si, void*) {
    uintptr_t a = (uintptr_t)si->si_addr, base = (uintptr_t)g_mem;
    if (g_mem && a >= base && a < base + 0x100000000ull) std::fprintf(stderr, "\nFATAL: signal %d, guest address 0x%08x (outside mapped memory)\n", sig, (uint32_t)(a - base));
    else std::fprintf(stderr, "\nFATAL: signal %d at host address %p\n", sig, si->si_addr);
#ifndef _WIN32
    // Host backtrace: lifted functions are named fn_XXXXXXXX (their guest address); tools/symbolize.py maps them to source symbols.
    void* frames[48]; int n = backtrace(frames, 48);
    std::fprintf(stderr, "guest call stack (innermost first):\n"); std::fflush(stderr);
    backtrace_symbols_fd(frames, n, 2);
#endif
    summary("crash"); std::_Exit(3);
}
#endif

// --watch ADDR: report whenever a guest word changes. Checked at every import call, which brackets the writer well enough to find it.
struct Watch { uint32_t addr, last; };
static std::vector<Watch> g_watches;
static void check_watches(const std::string& during) {
    for (auto& w : g_watches) { uint32_t v = megrt::rd32(w.addr); if (v != w.last) { std::fprintf(stderr, "[watch] 0x%08x: 0x%08x -> 0x%08x (noticed at import %s, phase: %s)\n", w.addr, w.last, v, during.c_str(), g_phase.c_str()); w.last = v; } }
}
// --break-on TEXT: when the game prints console text containing TEXT, dump a guest call stack (then keep running). Pair with tools/symbolize.py.
static std::string g_breakOn; static int g_breakCount = 0;
static void check_break(Cpu* c, const std::string& name) {
    std::string text;
    if (name == "_puts" || name == "_fputs") text = hle::cstr(c->r[0]);
    else if (name == "_vprintf") text = hle::format_va(hle::cstr(c->r[0]), c->r[1]);
    else if (name == "_printf") text = hle::format_args(hle::cstr(c->r[0]), c, 1);
    else if (name == "_fprintf") text = hle::format_args(hle::cstr(c->r[1]), c, 2);
    else if (name == "_fwrite") text = std::string(hle::P(c->r[0]), (size_t)c->r[1] * c->r[2]);
    else return;
    if (text.find(g_breakOn) == std::string::npos || g_breakCount >= 3) return;
    g_breakCount++; std::fprintf(stderr, "\n[break] game printed \"%s\" -- guest call stack (innermost first):\n", g_breakOn.c_str()); std::fflush(stderr);
#ifndef _WIN32
    void* fr[48]; int n = backtrace(fr, 48); backtrace_symbols_fd(fr, n, 2);
#endif
}
static bool dispatch(Cpu* c, const std::string& name) {
    if (!g_breakOn.empty()) check_break(c, name);
    if (!g_watches.empty()) check_watches(name);
    g_calls[name]++; g_lastImport = name;
    if (g_trace) std::fprintf(stderr, "[import] %s(0x%x, 0x%x, 0x%x, 0x%x)\n", name.c_str(), c->r[0], c->r[1], c->r[2], c->r[3]);
    if (name == "_UIApplicationMain" && g_stopAtUIApp) {
        uint32_t del = c->r[3];
        std::fprintf(stderr, "\n*** REACHED UIApplicationMain(argc=%u, argv=0x%08x, principal=0x%08x, delegate=\"%s\") ***\n",
                     c->r[0], c->r[1], c->r[2], del ? hle::cstr(megrt::rd32(del + 8)).c_str() : "(nil)");
        summary("milestone reached"); std::fflush(nullptr); std::_Exit(0);
    }
    if (hle::Fn f = hle::find(name)) {
        f(c);
        // MEG_GL_CHECK=1 (debug): after each GL call, ask the driver for an error and name the call that raised it (first 20).
        static const bool glCheck = std::getenv("MEG_GL_CHECK") != nullptr;
        if (glCheck && name.compare(0, 3, "_gl") == 0 && name != "_glGetError") {
            uint32_t e = hle::gl_peek_error();
            static int shown = 0;
            if (e && shown++ < 20) std::fprintf(stderr, "[glcheck] %s(0x%x, 0x%x, 0x%x, 0x%x) -> GL error 0x%x\n", name.c_str(), c->r[0], c->r[1], c->r[2], c->r[3], e);
        }
        return true;
    }
    g_missing.insert(name);
    if (name == "_objc_msgSend" || name == "_objc_msgSendSuper" || name == "_objc_msgSend_stret")
        std::fprintf(stderr, "[MISSING IMPORT] %s  recv=0x%x sel=\"%s\" (phase: %s)\n", name.c_str(), c->r[0], hle::cstr(c->r[1]).c_str(), g_phase.c_str());
    else
    std::fprintf(stderr, "[MISSING IMPORT] %s  args: 0x%x 0x%x 0x%x 0x%x  (phase: %s)\n", name.c_str(), c->r[0], c->r[1], c->r[2], c->r[3], g_phase.c_str());
    if (g_continue) { c->r[0] = 0; return true; }
    summary("stopped at first missing import"); std::fflush(nullptr); std::_Exit(2);
}
static bool importHook(Cpu* c, uint32_t stub) {
    auto it = g_image.stubName.find(stub); if (it == g_image.stubName.end()) return false;
    return dispatch(c, it->second);
}
static bool indirectHook(Cpu* c, uint32_t t) {
    auto it = g_image.thunkName.find(t); if (it == g_image.thunkName.end()) return false;
    return dispatch(c, it->second);
}

// Which known build of the game is loaded? Compares the read-only segments against the fingerprint the lifter generated (lifted_table.cpp):
// returns the build index (0 = the primary build the code was lifted from), or -1 if the code is not one this recompilation knows.
static int identify_build() {
    using namespace megrt;
    uint64_t h = 1469598103934665603ull; uint32_t vi = 1;                       // var addresses are sorted ascending, as are the ranges
    for (uint32_t r = 0; r < g_build_range_count; r++)
        for (uint32_t a = g_build_ranges[r][0]; a < g_build_ranges[r][1]; a += 4) {
            uint32_t w = rd32(a);
            while (vi <= g_build_var_count && g_build_var_addr[vi] < a) vi++;
            if (vi <= g_build_var_count && g_build_var_addr[vi] == a) w = 0;
            for (int k = 0; k < 4; k++) { h ^= (w >> (8 * k)) & 0xff; h *= 1099511628211ull; }
        }
    if (h != g_build_hash) return -1;
    for (uint32_t b = 0; b < g_build_count; b++) {
        bool all = true;
        for (uint32_t i = 1; i <= g_build_var_count && all; i++) all = rd32(g_build_var_addr[i]) == g_build_var_word[1 + b * g_build_var_count + (i - 1)];
        if (all) return (int)b;
    }
    return -1;
}

int main(int argc, char** argv) {
    std::string ehSelftest; bool anyBuild = false;     // --any-build: run even if the game is not a build this recompilation knows                             // --eh-selftest [caught|uncaught]: test C++ exception unwinding after the static initializers
    std::string macho, report, root = ".", docs = "./docs", dumpDir, language; bool dumpLayers = false; bool maxFramesGiven = false; std::vector<uint32_t> traceRoots; bool traceAll = false; uint32_t traceLimit = 3000; int dumpEvery = 1, dumpMax = 20;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i]; auto nx = [&]() { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
        if (a == "--macho") macho = nx(); else if (a == "--report") report = nx(); else if (a == "--root") root = nx();
        else if (a == "--docs") docs = nx(); else if (a == "--trace") g_trace = true; else if (a == "--continue") g_continue = true;
        else if (a == "--watch") g_watches.push_back({(uint32_t)std::stoul(nx(), nullptr, 16), 0}); else if (a == "--overlay") hle::g_overlayRoot = nx(); else if (a == "--language") language = nx(); else if (a == "--peek") g_peeks.push_back((uint32_t)std::stoul(nx(), nullptr, 16)); else if (a == "--break-on") g_breakOn = nx();
        else if (a == "--trace-fn") { std::stringstream ss(nx()); std::string t; while (std::getline(ss, t, ',')) traceRoots.push_back((uint32_t)std::stoul(t, nullptr, 16)); }
        else if (a == "--trace-after") hle::g_traceAfterFrame = std::stoi(nx()); else if (a == "--trace-all") traceAll = true; else if (a == "--trace-limit") traceLimit = (uint32_t)std::stoul(nx()); else if (a == "--dump-layers") dumpLayers = true; else if (a == "--ui-reveal") hle::g_uiRevealFrame = std::stoi(nx()); else if (a == "--no-ui") hle::g_compositeUI = false; else if (a == "--no-gl") hle::g_glRequested = false; else if (a == "--no-audio") hle::g_alRequested = false; else if (a == "--skip-movies") hle::g_skipAnyMovie = true; else if (a == "--any-build") anyBuild = true;
        else if (a == "--eval") { std::string v = nx(); size_t k = v.find(':'); if (k != std::string::npos) hle::g_evals.push_back({std::stoi(v.substr(0, k)), v.substr(k + 1)}); } else if (a == "--dump-frames") dumpDir = nx();
        else if (a == "--dump-every") dumpEvery = std::stoi(nx()); else if (a == "--dump-max") dumpMax = std::stoi(nx());
        else if (a == "--max-frames") { hle::g_maxTimerFirings = std::stoi(nx()); maxFramesGiven = true; } else if (a == "--realtime") hle::g_realtime = true; else if (a == "--inject") hle::input_inject_parse(nx()); else if (a == "--move") hle::input_script_moves(nx(), false); else if (a == "--tilt") hle::input_script_moves(nx(), true); else if (a == "--tilt-model") hle::input_set_tilt_model(nx()); else if (a == "--trace-touch") hle::g_traceTouch = true; else if (a == "--trace-fs") hle::g_traceFs = true; else if (a == "--trace-objc") hle::g_traceObjc = true; else if (a == "--stop-at-uiapp") g_stopAtUIApp = true; else if (a == "--eh-selftest") { ehSelftest = "caught"; if (i + 1 < argc && argv[i + 1][0] != '-') ehSelftest = argv[++i]; }
        else { std::fprintf(stderr, "unknown arg %s\n", a.c_str()); return 2; }
    }
    if (macho.empty()) { std::fprintf(stderr, "usage: megrecomp-run --macho BIN [--report lift_report.csv] [--root DIR] [--trace] [--continue]\n"); return 2; }
    hle::g_bundleRoot = root; hle::g_docsRoot = docs;
    hle::g_dumpLayers = dumpLayers;
    if (hle::g_realtime && !maxFramesGiven) hle::g_maxTimerFirings = 0x7fffffff;      // interactive: run until the window is closed
    if (!language.empty()) { std::string err; if (!hle::make_language_overlay(language, err)) { std::fprintf(stderr, "--language %s: %s\n", language.c_str(), err.c_str()); return 2; } }
    if (!traceRoots.empty() || traceAll) { megrt::trace_config(traceRoots.data(), traceRoots.size(), traceAll, traceLimit); if (hle::g_traceAfterFrame > 0) megrt::g_traceMode = 0; }
    if (!dumpDir.empty()) hle::gl_set_dump(dumpDir, dumpEvery, dumpMax);
    if (!report.empty()) {
        std::ifstream f(report); std::string ln; std::getline(f, ln);
        while (std::getline(f, ln)) { std::stringstream ss(ln); std::string addr, size, st; std::getline(ss, addr, ','); std::getline(ss, size, ','); std::getline(ss, st, ',');
            if (st != "ok") g_unsupported.insert((uint32_t)std::stoul(addr, nullptr, 16)); }
    }
#ifdef _WIN32
    platform::install_fault_handlers(onWinFault);
#else
    struct sigaction sa; std::memset(&sa, 0, sizeof sa); sa.sa_sigaction = onFault; sa.sa_flags = SA_SIGINFO;
    for (int s : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGABRT}) sigaction(s, &sa, nullptr);
#endif

    std::string err;
    if (!hle::load_image(macho, g_image, err)) { std::fprintf(stderr, "load failed: %s\n", err.c_str()); return 1; }
    hle::g_continueOnMissing = g_continue; hle::g_summaryHook = []() { summary("fatal runtime error"); };
    hle::register_libc(); hle::register_unwind(); hle::register_objc(); hle::register_gl(); hle::register_al(); hle::register_zlib(); hle::register_coreaudio(); hle::register_cf(); hle::register_ui_controls(); hle::init_libc_data(g_image);
    g_import_hook = importHook; g_indirect_hook = indirectHook;
    std::fprintf(stderr, "image loaded: %zu stubs, %u pointer slots bound, %u relocations, %zu distinct imports, %zu initializers, main=0x%08x\n",
                 g_image.stubName.size(), g_image.slotsBound, g_image.relocsApplied, g_image.importAddr.size(), g_image.modInit.size(), g_image.mainAddr);
    {
        int b = identify_build();
        if (b >= 0) std::fprintf(stderr, "game build: known build %d of %u (%s)\n", b, megrt::g_build_count, b == 0 ? "the build the code was lifted from" : "a supported variant");
        else if (anyBuild) std::fprintf(stderr, "WARNING: this MEGalaxy executable is not a build this recompilation was made from; continuing because of --any-build\n");
        else {
            std::fprintf(stderr, "\nThis MEGalaxy executable is not one of the %u game builds this recompilation was made from.\n"
                                 "Its code differs, so the recompiled code would not match it. Use a supported copy of the game\n"
                                 "(see README), or start with --any-build to try anyway.\n", megrt::g_build_count);
            return 4;
        }
    }

    for (auto& w : g_watches) w.last = megrt::rd32(w.addr);
    mem_map(hle::kStackTop - hle::kStackSize, hle::kStackSize);
    Cpu c; std::memset(&c, 0, sizeof c); c.r[13] = hle::kStackTop - 64; c.r[14] = 0xFFFF0000u;

    g_phase = "static initializers";
    int ran = 0, skipped = 0;
    for (size_t i = 0; i < g_image.modInit.size(); i++) {
        uint32_t p = g_image.modInit[i];
        if ((p & 1) || g_unsupported.count(p & ~1u)) { skipped++; if (g_trace) std::fprintf(stderr, "[init %zu] 0x%08x skipped (not lifted: Thumb / unsupported)\n", i, p); continue; }
        if (g_trace) std::fprintf(stderr, "[init %zu] 0x%08x\n", i, p);
        g_phase = "static initializer #" + std::to_string(i);
        Cpu sub = c; sub.r[14] = 0xFFFF0000u; call_indirect(&sub, p); ran++;
    }
    std::fprintf(stderr, "static initializers: %d ran, %d skipped\n", ran, skipped);
    if (!ehSelftest.empty()) { g_phase = "eh-selftest"; return hle::eh_selftest(&c, ehSelftest); }
    if (const char* p = std::getenv("MEG_DUMP_METHODS")) { hle::dump_host_methods(p); std::fprintf(stderr, "host methods written to %s\n", p); return 0; }

    g_phase = "main";
    uint32_t av = hle::gdata(16), as = hle::gdata(16); std::strcpy(hle::P(as), "/app/MEGalaxy"); megrt::wr32(av, as);
    c.r[0] = 1; c.r[1] = av; c.r[2] = 0; c.r[14] = 0xFFFF0000u;
    call_indirect(&c, g_image.mainAddr);
    summary("main returned without reaching UIApplicationMain");
    return 0;
}
