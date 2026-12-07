// megrecomp-difftest: runs lifted functions on prepared inputs and prints final CPU state +
// memory checksums so tests/difftest.py can compare them against a reference ARM emulator.
//
//   megrecomp-difftest --macho BIN --vectors FILE [--start N]
//
// Vector line (hex): fn seed r0 r1 ... r12 sp
// Result line      : R fn seed r0..r12 sp lr crc_scratch crc_stack crc_data
#include "macho.h"
#include "megrt/rt.h"
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#ifndef _WIN32
#include <csignal>
#include <unistd.h>
#endif

using namespace megrt;

static const uint32_t kScratch = 0x40000000, kScratchSize = 0x10000;
static const uint32_t kStack   = 0x7fff0000, kStackSize   = 0x10000;
static const uint32_t kSentinel = 0xFFFF0000;

static uint64_t splitmix(uint64_t x) {
    uint64_t z = x + 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}
// Identical to the Python side: 8-byte little-endian blocks of splitmix64(base + i*GOLDEN).
static void fill(uint32_t addr, uint32_t size, uint64_t base) {
    for (uint32_t i = 0; i < size / 8; i++) {
        uint64_t v = splitmix(base + (uint64_t)i * 0x9E3779B97F4A7C15ull);
        std::memcpy(g_mem + addr + i * 8, &v, 8);
    }
}
// VFP register seeding (mirrored exactly in difftest.py). Mixes raw bits, integer-valued and quarter-step
// floats, and a table of edge cases (zeros, +-inf, quiet/signalling NaN, denormals, +-2^31, 2^32, ...).
// The table words double as the high word of interesting doubles (0x7ff00000 = +inf, 0x7ff80000 = qNaN, ...).
static const uint32_t kSpecial[24] = {
    0x00000000, 0x80000000, 0x3f800000, 0xbf800000, 0x7f800000, 0xff800000, 0x7fc00000, 0x7fa00000,
    0x00000001, 0x007fffff, 0x7f7fffff, 0x4f000000, 0xcf000000, 0x4f800000, 0x7ff00000, 0x7ff80000,
    0x7ff40000, 0xfff00000, 0x3ff00000, 0x40000000, 0x41e00000, 0xc1e00000, 0x00100000, 0x000fffff};
static uint32_t vfpSeed(uint32_t seed, int i) {
    uint64_t x = splitmix((uint64_t)seed * 0x2545F4914F6CDD1Dull + 0x3333 + (uint64_t)i * 0x9E3779B97F4A7C15ull);
    uint32_t lo = (uint32_t)x, mode = (uint32_t)(x >> 32) & 3; float f;
    if (mode == 0) return lo;
    if (mode == 1) return kSpecial[((uint32_t)(x >> 40) & 0xff) % 24];
    f = (float)((int32_t)lo >> 20); if (mode == 3) f *= 0.25f;
    uint32_t u; std::memcpy(&u, &f, 4); return u;
}
static uint32_t crc32(const uint8_t* p, size_t n) {
    static uint32_t T[256]; static bool init = false;
    if (!init) { for (uint32_t i = 0; i < 256; i++) { uint32_t c = i; for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1; T[i] = c; } init = true; }
    uint32_t c = 0xFFFFFFFFu; for (size_t i = 0; i < n; i++) c = T[(c ^ p[i]) & 0xff] ^ (c >> 8); return c ^ 0xFFFFFFFFu;
}

#ifndef _WIN32
static void onCrash(int) { static const char m[] = "CRASH\n"; (void)!write(1, m, sizeof m - 1); _exit(3); }
#endif

int main(int argc, char** argv) {
    std::string macho, vecs; size_t start = 0;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--macho" && i + 1 < argc) macho = argv[++i];
        else if (a == "--vectors" && i + 1 < argc) vecs = argv[++i];
        else if (a == "--start" && i + 1 < argc) start = std::stoul(argv[++i]);
    }
    Macho m; std::string err;
    if (!m.load(macho, err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
    if (!mem_init()) { std::fprintf(stderr, "cannot reserve guest memory\n"); return 1; }
    const MachoSeg* data = nullptr;
    for (auto& s : m.segs) {
        if (!s.vmsize || !s.initprot) continue;
        if (s.name == "__LINKEDIT") continue;
        mem_map(s.vmaddr, s.vmsize);
        if (s.name == "__DATA") data = &s;
    }
    mem_map(kScratch, kScratchSize); mem_map(kStack, kStackSize);
    auto loadImage = [&]() {
        for (auto& s : m.segs) {
            if (!s.vmsize || !s.initprot || s.name == "__LINKEDIT") continue;
            std::memset(g_mem + s.vmaddr, 0, s.vmsize);
            if (s.filesize) std::memcpy(g_mem + s.vmaddr, &m.data[s.fileoff], s.filesize);
        }
    };
#ifndef _WIN32
    for (int sg : {SIGSEGV, SIGABRT, SIGALRM, SIGILL, SIGFPE, SIGBUS, SIGTRAP}) std::signal(sg, onCrash);
#endif
    std::ifstream f(vecs); std::string line; size_t idx = 0;
    while (std::getline(f, line)) {
        if (idx++ < start) continue;
        std::istringstream ss(line); uint64_t v[16]; bool ok = true;
        for (int i = 0; i < 16; i++) { std::string t; if (!(ss >> t)) { ok = false; break; } v[i] = std::stoull(t, nullptr, 16); }
        if (!ok) continue;
        uint32_t fn = (uint32_t)v[0]; uint32_t seed = (uint32_t)v[1];
        std::printf("B %zu\n", idx - 1); std::fflush(stdout);
        loadImage();
        fill(kScratch, kScratchSize, (uint64_t)seed * 0x2545F4914F6CDD1Dull + 0x1111);
        fill(kStack, kStackSize, (uint64_t)seed * 0x2545F4914F6CDD1Dull + 0x2222);
        Cpu c; std::memset(&c, 0, sizeof c);
        for (int i = 0; i < 13; i++) c.r[i] = (uint32_t)v[2 + i];
        c.r[13] = (uint32_t)v[15]; c.r[14] = kSentinel;
        for (int i = 0; i < 32; i++) c.s[i] = vfpSeed(seed, i);
        GuestFn fnp = lookup_fn(fn);
        if (!fnp) { std::printf("X %zu nofn\n", idx - 1); continue; }
#ifndef _WIN32
        alarm(2);
#endif
        fnp(&c);
#ifndef _WIN32
        alarm(0);
#endif
        std::printf("R %x %x", fn, seed);
        for (int i = 0; i < 15; i++) std::printf(" %x", c.r[i]);
        std::printf(" %x %x %x", crc32(g_mem + kScratch, kScratchSize), crc32(g_mem + kStack, kStackSize),
                    data ? crc32(g_mem + data->vmaddr, data->vmsize) : 0);
        for (int i = 0; i < 32; i++) std::printf(" %x", c.s[i]);
        std::printf(" %x\n", c.fpscr);
        std::fflush(stdout);
    }
    std::printf("DONE\n");
    return 0;
}
