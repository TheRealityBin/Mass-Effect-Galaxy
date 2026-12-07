#include "megrt/rt.h"
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <unordered_map>
#ifdef _WIN32
  #define WIN32_LEAN_AND_MEAN
  #include <windows.h>
#else
  #include <sys/mman.h>
  #include <unistd.h>
#endif

namespace megrt {
uint8_t* g_mem = nullptr;
static const uint64_t kReserve = 0x100000000ull;   // 4 GiB

bool mem_init() {
    if (g_mem) return true;
#ifdef _WIN32
    g_mem = (uint8_t*)VirtualAlloc(nullptr, kReserve, MEM_RESERVE, PAGE_NOACCESS);
#else
    void* p = mmap(nullptr, kReserve, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    g_mem = (p == MAP_FAILED) ? nullptr : (uint8_t*)p;
#endif
    return g_mem != nullptr;
}

bool mem_map(uint32_t addr, uint32_t size) {
    if (!g_mem) return false;
    const uint32_t page = 0x1000;
    uint64_t lo = addr & ~(uint64_t)(page - 1);
    uint64_t hi = ((uint64_t)addr + size + page - 1) & ~(uint64_t)(page - 1);
    if (hi > kReserve) return false;
#ifdef _WIN32
    return VirtualAlloc(g_mem + lo, (SIZE_T)(hi - lo), MEM_COMMIT, PAGE_READWRITE) != nullptr;
#else
    return mprotect(g_mem + lo, (size_t)(hi - lo), PROT_READ | PROT_WRITE) == 0;
#endif
}

void mem_shutdown() {
    if (!g_mem) return;
#ifdef _WIN32
    VirtualFree(g_mem, 0, MEM_RELEASE);
#else
    munmap(g_mem, kReserve);
#endif
    g_mem = nullptr;
}

// ---- call tracing ---
uint32_t g_traceMode = 0; bool g_traceRootsConfigured = false;
static std::unordered_map<uint32_t, bool> g_traceRoots; static bool g_traceAll = false, g_traceActive = false;
static int g_traceDepth = 0, g_traceRootDepth = 0; static uint32_t g_traceLines = 0, g_traceMax = 3000;
void trace_config(const uint32_t* roots, size_t n, bool all, uint32_t maxLines) {
    for (size_t i = 0; i < n; i++) g_traceRoots[roots[i]] = true;
    g_traceAll = all; g_traceMax = maxLines; g_traceMode = (all || n) ? 1 : 0; g_traceRootsConfigured = g_traceMode != 0;
}
static void trace_indent(int d) { for (int i = 0; i < d && i < 40; i++) std::fputs("  ", stderr); }
void trace_enter(uint32_t a, Cpu* c) {
    bool root = g_traceRoots.count(a) != 0;
    if (!g_traceActive && !g_traceAll && !root) { g_traceDepth++; return; }
    if (root && !g_traceActive) { g_traceActive = true; g_traceRootDepth = g_traceDepth; }
    if (g_traceLines < g_traceMax) {
        std::fputs("[call] ", stderr); trace_indent(g_traceDepth - g_traceRootDepth);
        std::fprintf(stderr, "0x%08x (r0=%x r1=%x r2=%x r3=%x | s0=%x s1=%x)\n", a, c->r[0], c->r[1], c->r[2], c->r[3], rd32(c->r[13]), rd32(c->r[13] + 4));   // s0/s1 = first two stack arguments
        if (++g_traceLines == g_traceMax) std::fprintf(stderr, "[call] ... trace limit reached (%u lines)\n", g_traceMax);
    }
    g_traceDepth++;
}
void trace_exit(uint32_t a, Cpu* c) {
    g_traceDepth--;
    if (g_traceActive || g_traceAll) {
        if (g_traceLines < g_traceMax) { std::fputs("[ret ]  ", stderr); trace_indent(g_traceDepth - g_traceRootDepth); std::fprintf(stderr, "0x%08x = 0x%x\n", a, c->r[0]); }
        if (g_traceActive && g_traceDepth == g_traceRootDepth && g_traceRoots.count(a)) g_traceActive = false;
    }
}

// ---- setjmp slots ---
static std::unordered_map<uint32_t, std::unique_ptr<JmpSlot>>& jmp_table() { static std::unordered_map<uint32_t, std::unique_ptr<JmpSlot>> t; return t; }
JmpSlot* jmp_slot(uint32_t b) { auto& t = jmp_table(); auto it = t.find(b); if (it == t.end()) it = t.emplace(b, std::make_unique<JmpSlot>()).first; return it->second.get(); }
[[noreturn]] void sjlj_bad_resume(uint32_t fc, uint32_t label, uint32_t fn) {
    std::fprintf(stderr, "FATAL: C++ exception landing pad 0x%08x (frame context 0x%08x) is not a resume label the lifter found in fn_%08x\n", label, fc, fn);
    std::abort();
}
[[noreturn]] void build_mismatch(uint32_t addr) {
    std::fprintf(stderr, "FATAL: the game code at 0x%08x is not any of the builds this recompilation was made from\n", addr);
    std::abort();
}
JmpSlot* jmp_find(uint32_t b) { auto& t = jmp_table(); auto it = t.find(b); return it == t.end() ? nullptr : it->second.get(); }

// ---- dispatch ---------------------------------------------------------------
void (*g_unresolved_hook)(uint32_t, const char*) = nullptr;
bool (*g_import_hook)(Cpu*, uint32_t) = nullptr;
bool (*g_indirect_hook)(Cpu*, uint32_t) = nullptr;

GuestFn lookup_fn(uint32_t addr) {
    addr &= ~1u;
    uint32_t lo = 0, hi = g_fn_count;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (g_fn_table[mid].addr < addr) lo = mid + 1; else hi = mid;
    }
    return (lo < g_fn_count && g_fn_table[lo].addr == addr) ? g_fn_table[lo].fn : nullptr;
}

void call_indirect(Cpu* c, uint32_t target) {
    if (GuestFn f = lookup_fn(target)) { f(c); return; }
    if (g_indirect_hook && g_indirect_hook(c, target)) return;
    if (g_unresolved_hook) g_unresolved_hook(target, "indirect");
    std::fprintf(stderr, "megrt: unresolved indirect call target 0x%08x\n", target);
    std::abort();
}

void call_import(Cpu* c, uint32_t stub) {
    if (g_import_hook && g_import_hook(c, stub)) return;
    if (g_unresolved_hook) g_unresolved_hook(stub, "import");
    std::fprintf(stderr, "megrt: unimplemented import stub 0x%08x\n", stub);
    std::abort();
}

void unsupported(Cpu* c, uint32_t fn, const char* why) {
    (void)c;
    if (g_unresolved_hook) g_unresolved_hook(fn, "unsupported");
    std::fprintf(stderr, "megrt: function 0x%08x not lifted (%s)\n", fn, why);
    std::abort();
}
} // namespace megrt
