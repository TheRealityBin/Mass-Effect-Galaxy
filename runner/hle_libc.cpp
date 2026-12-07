// Host implementations of libc / libm / libgcc / pthread / mach imports.
#include "objc_internal.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <unordered_map>
#ifndef _WIN32
#include <execinfo.h>
#endif

namespace fs = std::filesystem;
using namespace megrt;

namespace hle {
bool g_traceFs = false;
static void fstrace(const char* op, const std::string& guestPath, const std::string& result) { if (g_traceFs) std::fprintf(stderr, "[fs] %s(\"%s\") -> %s\n", op, guestPath.c_str(), result.c_str()); }
static std::unordered_map<std::string, Fn>& R() { static std::unordered_map<std::string, Fn> r; return r; }
void reg(const char* n, Fn f) { R()[n] = f; }
Fn find(const std::string& n) { auto i = R().find(n); return i == R().end() ? nullptr : i->second; }

uint32_t call_guest(Cpu* c, uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    Cpu sub = *c; sub.r[0] = a0; sub.r[1] = a1; sub.r[2] = a2; sub.r[3] = a3; sub.r[14] = 0xFFFF0000u;
    call_indirect(&sub, fn); return sub.r[0];
}

// ====================== guest heap ======================================================
static uint32_t g_brk = kHeapBase, g_committed = kHeapBase;
static std::map<uint32_t, std::vector<uint32_t>> g_free;       // block size -> free list
uint32_t gsize(uint32_t p) { return p ? rd32(p - 4) : 0; }
uint32_t gmalloc(uint32_t n) {
    uint32_t sz = (n + 15) & ~15u; if (!sz) sz = 16;
    auto& fl = g_free[sz]; uint32_t p;
    if (!fl.empty()) { p = fl.back(); fl.pop_back(); }
    else {
        if ((uint64_t)g_brk + 16 + sz > kHeapEnd) return 0;
        p = g_brk + 16; g_brk += 16 + sz;
        while (g_committed < g_brk) { mem_map(g_committed, 0x1000000); g_committed += 0x1000000; }
        wr32(p - 4, sz);
    }
    return p;
}
void gfree(uint32_t p) { if (p) g_free[rd32(p - 4)].push_back(p); }
uint32_t grealloc(uint32_t p, uint32_t n) {
    if (!p) return gmalloc(n);
    uint32_t old = rd32(p - 4); if (n <= old) return p;
    uint32_t q = gmalloc(n); if (!q) return 0;
    std::memcpy(P(q), P(p), old); gfree(p); return q;
}

// ====================== errno / misc state ==============================================
static uint32_t g_errnoAddr = 0;
static void set_errno(int e) { if (g_errnoAddr) wr32(g_errnoAddr, (uint32_t)e); }

// ====================== printf engine ===================================================
struct ArgSrc {                                     // direct call (regs+stack) or va_list (guest pointer)
    Cpu* c; int idx; uint32_t va; bool isVa;
    uint32_t n32() { if (isVa) { uint32_t v = rd32(va); va += 4; return v; } return arg(c, idx++); }
    uint64_t n64() { uint64_t lo = n32(); uint64_t hi = n32(); return lo | hi << 32; }   // Apple ARM: no 8-byte alignment
};
std::string (*g_objDesc)(uint32_t) = nullptr;
static std::string do_format(const std::string& fmt, ArgSrc& a) {
    std::string out;
    for (size_t i = 0; i < fmt.size(); i++) {
        if (fmt[i] != '%') { out += fmt[i]; continue; }
        if (++i >= fmt.size()) break;
        if (fmt[i] == '%') { out += '%'; continue; }
        std::string flags; while (i < fmt.size() && std::strchr("-+ #0", fmt[i])) flags += fmt[i++];
        std::string width, prec; bool hasPrec = false;
        if (i < fmt.size() && fmt[i] == '*') { int w = (int)a.n32(); if (w < 0) { flags += '-'; w = -w; } width = std::to_string(w); i++; }
        else while (i < fmt.size() && isdigit((unsigned char)fmt[i])) width += fmt[i++];
        if (i < fmt.size() && fmt[i] == '.') {
            hasPrec = true; i++;
            if (i < fmt.size() && fmt[i] == '*') { int p = (int)a.n32(); prec = std::to_string(p < 0 ? 0 : p); i++; }
            else while (i < fmt.size() && isdigit((unsigned char)fmt[i])) prec += fmt[i++];
        }
        int lng = 0; bool half = false, hh = false;
        while (i < fmt.size() && std::strchr("hlLqjzt", fmt[i])) {
            if (fmt[i] == 'l' || fmt[i] == 'q' || fmt[i] == 'j') lng++; else if (fmt[i] == 'h') { if (half) hh = true; half = true; }
            i++;
        }
        if (i >= fmt.size()) break;
        char cv = fmt[i], buf[512];
        std::string spec = "%" + flags + width + (hasPrec ? "." + (prec.empty() ? "0" : prec) : "");
        switch (cv) {
            case 'd': case 'i': {
                long long v = lng >= 2 ? (long long)a.n64() : (int32_t)a.n32();
                if (hh) v = (int8_t)v; else if (half) v = (int16_t)v;
                std::snprintf(buf, sizeof buf, (spec + "lld").c_str(), v); out += buf; break; }
            case 'u': case 'x': case 'X': case 'o': {
                unsigned long long v = lng >= 2 ? a.n64() : a.n32();
                if (hh) v = (uint8_t)v; else if (half) v = (uint16_t)v;
                std::snprintf(buf, sizeof buf, (spec + "ll" + cv).c_str(), v); out += buf; break; }
            case 'c': { std::snprintf(buf, sizeof buf, (spec + "c").c_str(), (int)a.n32()); out += buf; break; }
            case 's': {
                uint32_t p = a.n32(); std::string s = p ? std::string(P(p)) : "(null)";
                std::snprintf(buf, sizeof buf, (spec + "s").c_str(), s.c_str());
                out += (s.size() > 400 && !hasPrec && width.empty()) ? s : std::string(buf); break; }
            case 'p': { std::snprintf(buf, sizeof buf, "0x%x", a.n32()); out += buf; break; }
            case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
                uint64_t b = a.n64(); double d; std::memcpy(&d, &b, 8);
                std::snprintf(buf, sizeof buf, (spec + cv).c_str(), d); out += buf; break; }
            case '@': { uint32_t o = a.n32(); out += g_objDesc ? g_objDesc(o) : std::string("<object>"); break; }
            case 'n': (void)a.n32(); break;
            default: out += '%'; out += cv; break;
        }
    }
    return out;
}
std::string format_args(const std::string& fmt, Cpu* c, int firstArg) { ArgSrc a{c, firstArg, 0, false}; return do_format(fmt, a); }
std::string format_args(Cpu* c, int firstArg, const std::string& fmt) { ArgSrc a{c, firstArg, 0, false}; return do_format(fmt, a); }
std::string format_va(const std::string& fmt, uint32_t va) { ArgSrc a{nullptr, 0, va, true}; return do_format(fmt, a); }
static uint32_t emit_to_buf(uint32_t dst, uint32_t cap, const std::string& s, bool bounded) {
    if (!dst) return (uint32_t)s.size();
    uint32_t n = (uint32_t)s.size();
    if (bounded) { if (cap) { uint32_t k = std::min(n, cap - 1); std::memcpy(P(dst), s.data(), k); P(dst)[k] = 0; } }
    else { std::memcpy(P(dst), s.data(), n); P(dst)[n] = 0; }
    return n;
}

// ====================== stdio ===========================================================
static std::vector<FILE*> g_files = {stdin, stdout, stderr};
static uint32_t g_fileBlock[3];
static FILE* F(uint32_t blk) { uint32_t id = rd32(blk); return id < g_files.size() ? g_files[id] : nullptr; }
static uint32_t new_file(FILE* f) {
    if (!f) return 0;
    uint32_t id = (uint32_t)g_files.size(); g_files.push_back(f);
    uint32_t b = gmalloc(32); wr32(b, id); return b;
}

// ====================== function bodies =================================================
#define FN(n) static void n(Cpu* c)
FN(h_malloc)  { ret(c, gmalloc(arg(c, 0))); }
FN(h_calloc)  { uint64_t n = (uint64_t)arg(c, 0) * arg(c, 1); uint32_t p = n > 0xffffffffu ? 0 : gmalloc((uint32_t)n); if (p) std::memset(P(p), 0, (size_t)n); ret(c, p); }
FN(h_realloc) { ret(c, grealloc(arg(c, 0), arg(c, 1))); }
FN(h_free)    { gfree(arg(c, 0)); }
FN(h_memcpy)  { std::memmove(P(arg(c, 0)), P(arg(c, 1)), arg(c, 2)); /* r0 unchanged */ }
FN(h_memset)  { std::memset(P(arg(c, 0)), (int)arg(c, 1), arg(c, 2)); }
FN(h_memcmp)  { ret(c, (uint32_t)std::memcmp(P(arg(c, 0)), P(arg(c, 1)), arg(c, 2))); }
FN(h_memchr)  { void* r = std::memchr(P(arg(c, 0)), (int)arg(c, 1), arg(c, 2)); ret(c, r ? (uint32_t)((char*)r - (char*)g_mem) : 0); }
FN(h_strlen)  { ret(c, (uint32_t)std::strlen(P(arg(c, 0)))); }
FN(h_strcmp)  { ret(c, (uint32_t)std::strcmp(P(arg(c, 0)), P(arg(c, 1)))); }
FN(h_strncmp) { ret(c, (uint32_t)std::strncmp(P(arg(c, 0)), P(arg(c, 1)), arg(c, 2))); }
FN(h_strcpy)  { std::strcpy(P(arg(c, 0)), P(arg(c, 1))); }
FN(h_strncpy) { std::strncpy(P(arg(c, 0)), P(arg(c, 1)), arg(c, 2)); }
FN(h_strcat)  { std::strcat(P(arg(c, 0)), P(arg(c, 1))); }
FN(h_strncat) { std::strncat(P(arg(c, 0)), P(arg(c, 1)), arg(c, 2)); }
FN(h_strchr)  { char* r = std::strchr(P(arg(c, 0)), (int)arg(c, 1)); ret(c, r ? (uint32_t)(r - (char*)g_mem) : 0); }
FN(h_strrchr) { char* r = std::strrchr(P(arg(c, 0)), (int)arg(c, 1)); ret(c, r ? (uint32_t)(r - (char*)g_mem) : 0); }
FN(h_strstr)  { char* r = std::strstr(P(arg(c, 0)), P(arg(c, 1))); ret(c, r ? (uint32_t)(r - (char*)g_mem) : 0); }
FN(h_strcspn) { ret(c, (uint32_t)std::strcspn(P(arg(c, 0)), P(arg(c, 1)))); }
FN(h_strdup)  { size_t n = std::strlen(P(arg(c, 0))) + 1; uint32_t p = gmalloc((uint32_t)n); if (p) std::memcpy(P(p), P(arg(c, 0)), n); ret(c, p); }
FN(h_strlcpy) { uint32_t d = arg(c, 0), n = arg(c, 2); size_t l = std::strlen(P(arg(c, 1)));
                if (n) { size_t k = std::min<size_t>(l, n - 1); std::memcpy(P(d), P(arg(c, 1)), k); P(d)[k] = 0; } ret(c, (uint32_t)l); }
FN(h_strlcat) { uint32_t d = arg(c, 0), n = arg(c, 2); size_t dl = strnlen(P(d), n), sl = std::strlen(P(arg(c, 1)));
                if (dl < n) { size_t k = std::min<size_t>(sl, n - dl - 1); std::memcpy(P(d) + dl, P(arg(c, 1)), k); P(d)[dl + k] = 0; } ret(c, (uint32_t)(dl + sl)); }
FN(h_strxfrm) { uint32_t d = arg(c, 0), n = arg(c, 2); size_t l = std::strlen(P(arg(c, 1))); if (n) { size_t k = std::min<size_t>(l, n - 1); std::memcpy(P(d), P(arg(c, 1)), k); P(d)[k] = 0; } ret(c, (uint32_t)l); }
static uint32_t g_tok = 0;
FN(h_strtok)  { uint32_t s = arg(c, 0) ? arg(c, 0) : g_tok; if (!s) { ret(c, 0); return; }
                const char* d = P(arg(c, 1)); char* p = P(s); p += std::strspn(p, d);
                if (!*p) { g_tok = 0; ret(c, 0); return; }
                char* e = p + std::strcspn(p, d); if (*e) { *e = 0; g_tok = (uint32_t)(e + 1 - (char*)g_mem); } else g_tok = 0;
                ret(c, (uint32_t)(p - (char*)g_mem)); }
FN(h_tolower) { uint32_t v = arg(c, 0); ret(c, v < 128 ? (uint32_t)std::tolower((int)v) : v); }
FN(h_toupper) { uint32_t v = arg(c, 0); ret(c, v < 128 ? (uint32_t)std::toupper((int)v) : v); }
// BSD rune class bits for ASCII. Used by ___maskrune AND by the _DefaultRuneLocale data table, which inline isalpha()/isdigit()/... macros read directly.
static uint32_t rune_flags(uint32_t ch) {
    if (ch >= 128) return 0; int x = (int)ch; uint32_t f = 0;
    if (std::isalpha(x)) f |= 0x100; if (std::iscntrl(x)) f |= 0x200; if (std::isdigit(x)) f |= 0x400;
    if (std::isgraph(x)) f |= 0x800; if (std::islower(x)) f |= 0x1000; if (std::ispunct(x)) f |= 0x2000;
    if (std::isspace(x)) f |= 0x4000; if (std::isupper(x)) f |= 0x8000; if (std::isxdigit(x)) f |= 0x10000;
    if (x == ' ' || x == '\t') f |= 0x20000; if (std::isprint(x)) f |= 0x40000;
    if (std::isdigit(x)) f |= (uint32_t)(x - '0');                       // digits and hex letters carry their numeric value in the low byte
    else if (x >= 'a' && x <= 'f') f |= (uint32_t)(x - 'a' + 10); else if (x >= 'A' && x <= 'F') f |= (uint32_t)(x - 'A' + 10);
    return f;
}
FN(h_maskrune){ ret(c, rune_flags(arg(c, 0)) & arg(c, 1)); }
FN(h_atoi)    { ret(c, (uint32_t)std::atoi(P(arg(c, 0)))); }
FN(h_atof)    { retd(c, std::atof(P(arg(c, 0)))); }
FN(h_strtod)  { char* e; double d = std::strtod(P(arg(c, 0)), &e); if (arg(c, 1)) wr32(arg(c, 1), (uint32_t)(e - (char*)g_mem)); retd(c, d); }
FN(h_strtof)  { char* e; float f = std::strtof(P(arg(c, 0)), &e); if (arg(c, 1)) wr32(arg(c, 1), (uint32_t)(e - (char*)g_mem)); retf(c, f); }
FN(h_getenv)  { ret(c, 0); }
FN(h_setlocale){ static uint32_t s = 0; if (!s) { s = gdata(2); P(s)[0] = 'C'; } ret(c, s); }
FN(h_abort)   { std::fprintf(stderr, "guest abort()\n"); std::fflush(stderr); std::exit(134); }
FN(h_exit)    { std::fflush(nullptr); std::exit((int)arg(c, 0)); }
FN(h_assert)  { std::fprintf(stderr, "guest assertion failed: %s:%u: %s (in %s)\n", cstr(arg(c, 1)).c_str(), arg(c, 2), cstr(arg(c, 3)).c_str(), cstr(arg(c, 0)).c_str()); std::exit(134); }
FN(h_error)   { if (!g_errnoAddr) g_errnoAddr = gdata(4); ret(c, g_errnoAddr); }
static std::vector<std::pair<uint32_t, uint32_t>> g_atexit;
FN(h_cxa_atexit) { g_atexit.push_back({arg(c, 0), arg(c, 1)}); ret(c, 0); }
FN(h_atexit)  { g_atexit.push_back({arg(c, 0), 0}); ret(c, 0); }

// ---- printf family --------------------------------------------------------------------
FN(h_printf)   { ArgSrc a{c, 1, 0, false}; std::string s = do_format(cstr(arg(c, 0)), a); std::fwrite(s.data(), 1, s.size(), stdout); ret(c, (uint32_t)s.size()); }
FN(h_vprintf)  { ArgSrc a{c, 0, arg(c, 1), true}; std::string s = do_format(cstr(arg(c, 0)), a); std::fwrite(s.data(), 1, s.size(), stdout); ret(c, (uint32_t)s.size()); }
FN(h_fprintf)  { ArgSrc a{c, 2, 0, false}; std::string s = do_format(cstr(arg(c, 1)), a); if (FILE* f = F(arg(c, 0))) std::fwrite(s.data(), 1, s.size(), f); ret(c, (uint32_t)s.size()); }
FN(h_sprintf)  { ArgSrc a{c, 2, 0, false}; ret(c, emit_to_buf(arg(c, 0), 0, do_format(cstr(arg(c, 1)), a), false)); }
FN(h_snprintf) { ArgSrc a{c, 3, 0, false}; ret(c, emit_to_buf(arg(c, 0), arg(c, 1), do_format(cstr(arg(c, 2)), a), true)); }
FN(h_vsprintf) { ArgSrc a{c, 0, arg(c, 2), true}; ret(c, emit_to_buf(arg(c, 0), 0, do_format(cstr(arg(c, 1)), a), false)); }
FN(h_vsnprintf){ ArgSrc a{c, 0, arg(c, 3), true}; ret(c, emit_to_buf(arg(c, 0), arg(c, 1), do_format(cstr(arg(c, 2)), a), true)); }
FN(h_puts)     { std::puts(P(arg(c, 0))); ret(c, 1); }
FN(h_putchar)  { std::putchar((int)arg(c, 0)); ret(c, arg(c, 0)); }

// ---- stdio ------------------------------------------------------------------------------
FN(h_fopen)   { std::string gp = cstr(arg(c, 0)), p = host_path(gp); FILE* f = std::fopen(p.c_str(), P(arg(c, 1))); if (!f) set_errno(2); fstrace("fopen", gp, f ? "ok" : "FAILED (host: " + p + ")"); ret(c, new_file(f)); }
FN(h_fclose)  { uint32_t b = arg(c, 0); FILE* f = F(b); uint32_t id = rd32(b); int r = -1; if (f && id > 2) { r = std::fclose(f); g_files[id] = nullptr; } gfree(b); ret(c, (uint32_t)r); }
FN(h_fread)   { FILE* f = F(arg(c, 3)); ret(c, f ? (uint32_t)std::fread(P(arg(c, 0)), arg(c, 1), arg(c, 2), f) : 0); }
FN(h_fwrite)  { FILE* f = F(arg(c, 3)); ret(c, f ? (uint32_t)std::fwrite(P(arg(c, 0)), arg(c, 1), arg(c, 2), f) : 0); }
FN(h_fseek)   { FILE* f = F(arg(c, 0)); ret(c, f ? (uint32_t)std::fseek(f, (int32_t)arg(c, 1), (int)arg(c, 2)) : (uint32_t)-1); }
FN(h_ftell)   { FILE* f = F(arg(c, 0)); ret(c, f ? (uint32_t)std::ftell(f) : (uint32_t)-1); }
FN(h_fflush)  { FILE* f = arg(c, 0) ? F(arg(c, 0)) : nullptr; ret(c, (uint32_t)(f ? std::fflush(f) : std::fflush(nullptr))); }
FN(h_fgetc)   { FILE* f = F(arg(c, 0)); ret(c, f ? (uint32_t)std::fgetc(f) : (uint32_t)-1); }
FN(h_fputc)   { FILE* f = F(arg(c, 1)); ret(c, f ? (uint32_t)std::fputc((int)arg(c, 0), f) : (uint32_t)-1); }
FN(h_fputs)   { FILE* f = F(arg(c, 1)); ret(c, f ? (uint32_t)std::fputs(P(arg(c, 0)), f) : (uint32_t)-1); }
FN(h_ungetc)  { FILE* f = F(arg(c, 1)); ret(c, f ? (uint32_t)std::ungetc((int)arg(c, 0), f) : (uint32_t)-1); }
FN(h_fileno)  { uint32_t id = rd32(arg(c, 0)); ret(c, id); }
FN(h_remove)  { std::error_code ec; fs::remove(host_path(cstr(arg(c, 0))), ec); ret(c, ec ? (uint32_t)-1 : 0); }
FN(h_tmpfile) { ret(c, new_file(std::tmpfile())); }
FN(h_write)   { uint32_t fd = arg(c, 0); FILE* f = fd < g_files.size() ? g_files[fd] : nullptr; ret(c, f ? (uint32_t)std::fwrite(P(arg(c, 1)), 1, arg(c, 2), f) : (uint32_t)-1); }
FN(h_close)   { ret(c, 0); }
FN(h_mkdir)   { std::error_code ec; fs::create_directories(host_path(cstr(arg(c, 0))), ec); ret(c, ec ? (uint32_t)-1 : 0); }
FN(h_getcwd)  {                                              // BSD getcwd(NULL, size) allocates the buffer (size 0 = PATH_MAX)
    uint32_t b = arg(c, 0), n = arg(c, 1);
    if (!b) { if (!n) n = 1024; b = gmalloc(n); }
    if (!b || n < 5) { set_errno(34 /* ERANGE */); ret(c, 0); return; }
    std::strcpy(P(b), "/app"); ret(c, b); }
FN(h_neg1)    { set_errno(38); ret(c, (uint32_t)-1); }          // ENOSYS: sockets, ioctl, chdir, system, ...
FN(h_zero)    { ret(c, 0); }
// iOS struct stat (64-bit-inode layout, 108 bytes): st_dev@0 st_mode@4(u16) st_nlink@6(u16) st_ino@8(u64) st_uid@16 st_gid@20 st_rdev@24
// atime@28 mtime@36 ctime@44 birthtime@52 (timespec = sec,nsec) st_size@60(i64) st_blocks@68(i64) st_blksize@76 st_flags@80 st_gen@84.
static void write_stat(uint32_t buf, bool dir, uint64_t size, int64_t mtime) {
    std::memset(P(buf), 0, 108);
    wr16(buf + 4, dir ? 040755 : 0100644); wr16(buf + 6, 1);
    wr32(buf + 8, 1);                                                                   // st_ino (low word; must be non-zero)
    wr32(buf + 28, (uint32_t)mtime); wr32(buf + 36, (uint32_t)mtime); wr32(buf + 44, (uint32_t)mtime); wr32(buf + 52, (uint32_t)mtime);
    wr32(buf + 60, (uint32_t)size); wr32(buf + 64, (uint32_t)(size >> 32));
    uint64_t blocks = (size + 511) / 512; wr32(buf + 68, (uint32_t)blocks); wr32(buf + 72, (uint32_t)(blocks >> 32));
    wr32(buf + 76, 4096);
}
static void fill_stat(uint32_t buf, const fs::path& p, bool& ok) {
    std::error_code ec; auto st = fs::status(p, ec); ok = !ec && fs::exists(st);
    if (!ok) { set_errno(2); return; }
    bool dir = fs::is_directory(st); uint64_t sz = dir ? 0 : (uint64_t)fs::file_size(p, ec);
    int64_t t = 0; auto ft = fs::last_write_time(p, ec); if (!ec) t = std::chrono::duration_cast<std::chrono::seconds>(ft.time_since_epoch()).count();
    write_stat(buf, dir, sz, t);
}
FN(h_stat)    { bool ok; std::string gp = cstr(arg(c, 0)); fill_stat(arg(c, 1), host_path(gp), ok); fstrace("stat", gp, ok ? "ok" : "FAILED (host: " + host_path(gp) + ")"); ret(c, ok ? 0 : (uint32_t)-1); }
struct DirEntry { std::string name; bool dir; };
struct DirH { std::vector<DirEntry> ents; size_t pos = 0; };
static std::vector<DirH*> g_dirs; static uint32_t g_dirent = 0;
FN(h_opendir) { std::error_code ec; std::string gp = cstr(arg(c, 0)); fs::path p = host_path(gp);
                if (!fs::is_directory(p, ec)) { fstrace("opendir", gp, "FAILED (host: " + p.string() + ")"); set_errno(2); ret(c, 0); return; }
                fstrace("opendir", gp, "ok");
                auto* d = new DirH; d->ents = {{".", true}, {"..", true}};
                for (auto& e : fs::directory_iterator(p, ec)) d->ents.push_back({e.path().filename().string(), e.is_directory(ec)});
                g_dirs.push_back(d); uint32_t h = gmalloc(16); wr32(h, (uint32_t)g_dirs.size() - 1); ret(c, h); }
// The game's SDK uses the 64-bit-inode struct dirent: {u64 d_ino; u64 d_seekoff; u16 d_reclen; u16 d_namlen; u8 d_type; char d_name[1024]},
// i.e. d_name at offset 21. (Found the hard way: with the 32-bit layout every name was read from the wrong offset.)
FN(h_readdir) { uint32_t h = arg(c, 0); DirH* d = g_dirs.at(rd32(h)); if (d->pos >= d->ents.size()) { ret(c, 0); return; }
                if (!g_dirent) g_dirent = gdata(1056); const DirEntry& e = d->ents[d->pos++];
                std::memset(P(g_dirent), 0, 1056);
                wr32(g_dirent, (uint32_t)d->pos);                                  // d_ino (low word)
                wr16(g_dirent + 16, 1056); wr16(g_dirent + 18, (uint32_t)e.name.size());
                P(g_dirent)[20] = e.dir ? 4 /* DT_DIR */ : 8 /* DT_REG */;
                std::strncpy(P(g_dirent) + 21, e.name.c_str(), 1023); ret(c, g_dirent); }
FN(h_closedir){ uint32_t h = arg(c, 0); delete g_dirs.at(rd32(h)); g_dirs[rd32(h)] = nullptr; gfree(h); ret(c, 0); }

// ---- time / mach ----------------------------------------------------------------------
static auto g_t0 = std::chrono::steady_clock::now();
FN(h_time)    { uint32_t t = (uint32_t)std::time(nullptr); if (arg(c, 0)) wr32(arg(c, 0), t); ret(c, t); }
FN(h_gettimeofday) { auto n = std::chrono::system_clock::now().time_since_epoch(); auto us = std::chrono::duration_cast<std::chrono::microseconds>(n).count();
                     if (arg(c, 0)) { wr32(arg(c, 0), (uint32_t)(us / 1000000)); wr32(arg(c, 0) + 4, (uint32_t)(us % 1000000)); } ret(c, 0); }
FN(h_localtime_r) { time_t t = (time_t)(int32_t)rd32(arg(c, 0)); struct tm tmv;
#ifdef _WIN32
                    localtime_s(&tmv, &t);
#else
                    localtime_r(&t, &tmv);
#endif
                    uint32_t o = arg(c, 1); int v[9] = {tmv.tm_sec, tmv.tm_min, tmv.tm_hour, tmv.tm_mday, tmv.tm_mon, tmv.tm_year, tmv.tm_wday, tmv.tm_yday, tmv.tm_isdst};
                    for (int i = 0; i < 9; i++) wr32(o + 4 * i, (uint32_t)v[i]); wr32(o + 36, 0); wr32(o + 40, 0); ret(c, o); }
FN(h_mach_abs){ ret64(c, (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - g_t0).count()); }
FN(h_mach_tb) { wr32(arg(c, 0), 1); wr32(arg(c, 0) + 4, 1); ret(c, 0); }
FN(h_mach_host){ ret(c, 1); }

// ---- pthread (single-threaded for now) ---------------------------------------------------
static std::map<uint32_t, uint32_t> g_tls; static uint32_t g_nextKey = 1;
FN(h_pt_key_create) { wr32(arg(c, 0), g_nextKey++); ret(c, 0); }
FN(h_pt_getspecific){ auto i = g_tls.find(arg(c, 0)); ret(c, i == g_tls.end() ? 0 : i->second); }
FN(h_pt_setspecific){ g_tls[arg(c, 0)] = arg(c, 1); ret(c, 0); }
FN(h_pt_once)  { uint32_t ctl = arg(c, 0), fn = arg(c, 1); if (!rd32(ctl + 4)) { wr32(ctl + 4, 1); wr32(ctl, 0x30B1BCBA); call_guest(c, fn); } ret(c, 0); }
FN(h_pt_self)  { ret(c, 1); }
FN(h_pt_equal) { ret(c, arg(c, 0) == arg(c, 1)); }
FN(h_pt_create){ std::fprintf(stderr, "[hle] pthread_create called (threads not supported yet) -> EAGAIN\n"); ret(c, 35); }

// ---- math (softfp: floats in r0.., doubles in r0:r1 / r2:r3) -----------------------------
#define F1(n, e) FN(n) { float x = argf(c, 0); retf(c, e); }
F1(h_sinf, std::sin(x)) F1(h_cosf, std::cos(x)) F1(h_tanf, std::tan(x)) F1(h_acosf, std::acos(x)) F1(h_asinf, std::asin(x))
F1(h_sqrtf, std::sqrt(x)) F1(h_floorf, std::floor(x)) F1(h_ceilf, std::ceil(x)) F1(h_roundf, std::round(x)) F1(h_logf, std::log(x))
FN(h_lroundf) { ret(c, (uint32_t)(int32_t)std::lround(argf(c, 0))); }
FN(h_sin)  { retd(c, std::sin(argd(c, 0))); }
FN(h_cos)  { retd(c, std::cos(argd(c, 0))); }
FN(h_pow)  { retd(c, std::pow(argd(c, 0), argd(c, 2))); }
FN(h_atan2){ retd(c, std::atan2(argd(c, 0), argd(c, 2))); }
FN(h_fmod) { retd(c, std::fmod(argd(c, 0), argd(c, 2))); }

// ---- libgcc / compiler-rt helpers ----------------------------------------------------------
#define S2(n, e) FN(n) { float a = argf(c, 0), b = argf(c, 1); retf(c, e); }
S2(h_addsf, a + b) S2(h_subsf, a - b) S2(h_mulsf, a * b) S2(h_divsf, a / b)
#define SC(n, e) FN(n) { float a = argf(c, 0), b = argf(c, 1); ret(c, (e) ? 1u : 0u); }   // compiler-rt *vfp: boolean result
SC(h_eqsf, a == b) SC(h_nesf, a != b) SC(h_gesf, a >= b) SC(h_gtsf, a > b) SC(h_lesf, a <= b) SC(h_ltsf, a < b) SC(h_unordsf, a != a || b != b)
#define D2(n, e) FN(n) { double a = argd(c, 0), b = argd(c, 2); retd(c, e); }
D2(h_adddf, a + b) D2(h_muldf, a * b)
FN(h_extendsfdf) { retd(c, (double)argf(c, 0)); }
FN(h_truncdfsf)  { retf(c, (float)argd(c, 0)); }
FN(h_floatsisf)  { retf(c, (float)(int32_t)arg(c, 0)); }
FN(h_floatsidf)  { retd(c, (double)(int32_t)arg(c, 0)); }
FN(h_floatdidf)  { retd(c, (double)(int64_t)arg64(c, 0)); }
static uint32_t f2u(double x) { if (x != x || x <= 0) return 0; if (x >= 4294967296.0) return 0xffffffffu; return (uint32_t)x; }
static uint32_t f2s(double x) { if (x != x) return 0; if (x >= 2147483648.0) return 0x7fffffffu; if (x <= -2147483648.0) return 0x80000000u; return (uint32_t)(int32_t)x; }
FN(h_fixsfsi)    { ret(c, f2s(argf(c, 0))); }
FN(h_fixunssfsi) { ret(c, f2u(argf(c, 0))); }
FN(h_fixdfdi)    { double d = argd(c, 0); int64_t v = d != d ? 0 : d >= 9.2233720368547758e18 ? INT64_MAX : d <= -9.2233720368547758e18 ? INT64_MIN : (int64_t)d; ret64(c, (uint64_t)v); }
FN(h_divsi3)  { int32_t a = (int32_t)arg(c, 0), b = (int32_t)arg(c, 1); ret(c, b ? (uint32_t)(b == -1 ? (int32_t)(0u - (uint32_t)a) : a / b) : 0); }
FN(h_modsi3)  { int32_t a = (int32_t)arg(c, 0), b = (int32_t)arg(c, 1); ret(c, b && b != -1 ? (uint32_t)(a % b) : 0); }
FN(h_udivsi3) { uint32_t b = arg(c, 1); ret(c, b ? arg(c, 0) / b : 0); }
FN(h_umodsi3) { uint32_t b = arg(c, 1); ret(c, b ? arg(c, 0) % b : 0); }
FN(h_divdi3)  { int64_t a = (int64_t)arg64(c, 0), b = (int64_t)arg64(c, 2); ret64(c, b ? (uint64_t)(b == -1 ? (int64_t)(0 - (uint64_t)a) : a / b) : 0); }
FN(h_moddi3)  { int64_t a = (int64_t)arg64(c, 0), b = (int64_t)arg64(c, 2); ret64(c, b && b != -1 ? (uint64_t)(a % b) : 0); }
FN(h_udivdi3) { uint64_t b = arg64(c, 2); ret64(c, b ? arg64(c, 0) / b : 0); }
FN(h_umoddi3) { uint64_t b = arg64(c, 2); ret64(c, b ? arg64(c, 0) % b : 0); }
FN(h_cmpdi2)  { int64_t a = (int64_t)arg64(c, 0), b = (int64_t)arg64(c, 2); ret(c, a < b ? 0 : a == b ? 1 : 2); }

FN(h_qsort) {
    uint32_t base = arg(c, 0), n = arg(c, 1), sz = arg(c, 2), cmp = arg(c, 3); if (n < 2) return;
    std::vector<uint32_t> idx(n); for (uint32_t i = 0; i < n; i++) idx[i] = i;
    std::stable_sort(idx.begin(), idx.end(), [&](uint32_t x, uint32_t y) { return (int32_t)call_guest(c, cmp, base + x * sz, base + y * sz) < 0; });
    std::vector<uint8_t> tmp((size_t)n * sz);
    for (uint32_t i = 0; i < n; i++) std::memcpy(&tmp[(size_t)i * sz], P(base + idx[i] * sz), sz);
    std::memcpy(P(base), tmp.data(), tmp.size());
}
FN(h_rand)  { ret(c, (uint32_t)std::rand()); }
FN(h_srand) { std::srand(arg(c, 0)); }


// ---- wide characters (C locale: ASCII only, wchar_t = 32-bit as on Darwin) ---------------------
FN(h_btowc)   { uint32_t ch = arg(c, 0); ret(c, ch < 128 ? ch : (uint32_t)-1); }
FN(h_wctob)   { uint32_t wc = arg(c, 0); ret(c, wc < 128 ? wc : (uint32_t)-1); }
FN(h_mbrtowc) { uint32_t pwc = arg(c, 0), s = arg(c, 1), n = arg(c, 2);
                if (!s) { ret(c, 0); return; }
                if (!n) { ret(c, (uint32_t)-2); return; }
                uint8_t b = (uint8_t)*P(s);
                if (b >= 128) { set_errno(92); ret(c, (uint32_t)-1); return; }
                if (pwc) wr32(pwc, b);
                ret(c, b ? 1u : 0u); }
FN(h_wcrtomb) { uint32_t s = arg(c, 0), wc = arg(c, 1);
                if (!s) { ret(c, 1); return; }
                if (wc >= 128) { set_errno(92); ret(c, (uint32_t)-1); return; }
                *P(s) = (char)wc; ret(c, 1); }
FN(h_wcslen)  { uint32_t p = arg(c, 0), n = 0; while (rd32(p + 4 * n)) n++; ret(c, n); }
FN(h_wmemchr) { uint32_t p = arg(c, 0), ch = arg(c, 1), n = arg(c, 2); for (uint32_t i = 0; i < n; i++) if (rd32(p + 4 * i) == ch) { ret(c, p + 4 * i); return; } ret(c, 0); }
FN(h_wmemcpy) { std::memmove(P(arg(c, 0)), P(arg(c, 1)), (size_t)arg(c, 2) * 4); }
FN(h_wmemset) { uint32_t p = arg(c, 0), v = arg(c, 1), n = arg(c, 2); for (uint32_t i = 0; i < n; i++) wr32(p + 4 * i, v); }
FN(h_wcscoll) { uint32_t a = arg(c, 0), b = arg(c, 1); for (;; a += 4, b += 4) { int32_t x = (int32_t)rd32(a), y = (int32_t)rd32(b); if (x != y) { ret(c, x < y ? (uint32_t)-1 : 1u); return; } if (!x) break; } ret(c, 0); }
FN(h_wcsxfrm) { uint32_t d = arg(c, 0), s = arg(c, 1), n = arg(c, 2), l = 0; while (rd32(s + 4 * l)) l++;
                if (d) for (uint32_t i = 0; i < n && i <= l; i++) wr32(d + 4 * i, i < l ? rd32(s + 4 * i) : 0); ret(c, l); }
FN(h_weof)    { ret(c, (uint32_t)-1); }
FN(h_strerror){ static std::map<int, uint32_t> m; int e = (int)arg(c, 0); auto it = m.find(e);
                if (it == m.end()) { std::string t = e == 0 ? "Undefined error: 0" : e == 2 ? "No such file or directory" : "Error " + std::to_string(e);
                                     uint32_t p = gdata((uint32_t)t.size() + 1); std::memcpy(P(p), t.c_str(), t.size() + 1); it = m.emplace(e, p).first; }
                ret(c, it->second); }

// ---- fstat / sscanf --------------------------------------------------------------------------
FN(h_fstat) {                                                // fstat(fd, struct stat*): fds are indexes into our FILE table
    uint32_t fd = arg(c, 0), buf = arg(c, 1); FILE* f = fd < g_files.size() ? g_files[fd] : nullptr;
    if (!f) { set_errno(9 /* EBADF */); ret(c, (uint32_t)-1); return; }
    long cur = std::ftell(f); std::fseek(f, 0, SEEK_END); long size = std::ftell(f); std::fseek(f, cur, SEEK_SET);
    write_stat(buf, false, (uint64_t)size, (int64_t)std::time(nullptr)); ret(c, 0);
}
static int do_scanf(const char* s, const std::string& f, ArgSrc& a) {
    const char* p = s; int count = 0;
    for (size_t i = 0; i < f.size(); i++) {
        char ch = f[i];
        if (std::isspace((unsigned char)ch)) { while (std::isspace((unsigned char)*p)) p++; continue; }
        if (ch != '%') { if (*p != ch) return count ? count : (*p ? 0 : -1); p++; continue; }
        if (++i >= f.size()) break;
        if (f[i] == '%') { if (*p != '%') return count; p++; continue; }
        bool suppress = false; if (f[i] == '*') { suppress = true; i++; }
        int width = 0; while (i < f.size() && std::isdigit((unsigned char)f[i])) width = width * 10 + (f[i++] - '0');
        int lng = 0; bool half = false;
        while (i < f.size() && std::strchr("hlLqjzt", f[i])) { if (f[i] == 'l' || f[i] == 'q' || f[i] == 'j') lng++; else if (f[i] == 'h') half = true; i++; }
        if (i >= f.size()) break;
        char cv = f[i];
        if (cv != 'c' && cv != '[' && cv != 'n') while (std::isspace((unsigned char)*p)) p++;
        if (cv != 'n' && !*p) return count ? count : -1;                          // input exhausted before a conversion
        auto token = [&](size_t maxlen) { return std::string(p, std::min<size_t>(std::strlen(p), maxlen)); };
        switch (cv) {
            case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': {
                std::string t = token(width ? (size_t)width : (size_t)64); char* e = nullptr;
                int base = (cv == 'x' || cv == 'X') ? 16 : cv == 'o' ? 8 : cv == 'i' ? 0 : 10;
                long long v = (cv == 'd' || cv == 'i') ? std::strtoll(t.c_str(), &e, base) : (long long)std::strtoull(t.c_str(), &e, base);
                if (e == t.c_str()) return count;
                p += e - t.c_str();
                if (!suppress) { uint32_t d = a.n32(); if (lng >= 2) { wr32(d, (uint32_t)v); wr32(d + 4, (uint32_t)((unsigned long long)v >> 32)); } else if (half) wr16(d, (uint32_t)v); else wr32(d, (uint32_t)v); count++; }
                break; }
            case 'f': case 'e': case 'g': case 'E': case 'G': case 'a': {
                std::string t = token(width ? (size_t)width : (size_t)64); char* e = nullptr; double v = std::strtod(t.c_str(), &e);
                if (e == t.c_str()) return count;
                p += e - t.c_str();
                if (!suppress) { uint32_t d = a.n32(); if (lng) { uint64_t b; std::memcpy(&b, &v, 8); wr32(d, (uint32_t)b); wr32(d + 4, (uint32_t)(b >> 32)); } else { float fv = (float)v; uint32_t b; std::memcpy(&b, &fv, 4); wr32(d, b); } count++; }
                break; }
            case 's': {
                size_t n = 0; while (p[n] && !std::isspace((unsigned char)p[n]) && (!width || (int)n < width)) n++;
                if (!suppress) { uint32_t d = a.n32(); std::memcpy(P(d), p, n); P(d)[n] = 0; count++; }
                p += n; break; }
            case 'c': {
                int n = width ? width : 1; if ((int)std::strlen(p) < n) return count ? count : -1;
                if (!suppress) { uint32_t d = a.n32(); std::memcpy(P(d), p, (size_t)n); count++; }
                p += n; break; }
            case '[': {
                bool neg = false; size_t j = i + 1; if (j < f.size() && f[j] == '^') { neg = true; j++; }
                std::string set; if (j < f.size() && f[j] == ']') set += f[j++];
                while (j < f.size() && f[j] != ']') { if (f[j] == '-' && !set.empty() && j + 1 < f.size() && f[j + 1] != ']') { for (char x = set.back() + 1; x <= f[j + 1]; x++) set += x; j += 2; } else set += f[j++]; }
                i = j; size_t n = 0;
                while (p[n] && (!width || (int)n < width) && ((set.find(p[n]) != std::string::npos) != neg)) n++;
                if (!n) return count;
                if (!suppress) { uint32_t d = a.n32(); std::memcpy(P(d), p, n); P(d)[n] = 0; count++; }
                p += n; break; }
            case 'n': if (!suppress) wr32(a.n32(), (uint32_t)(p - s)); break;
            default: return count;
        }
    }
    return count;
}
FN(h_sscanf)  { ArgSrc a{c, 2, 0, false}; ret(c, (uint32_t)do_scanf(P(arg(c, 0)), cstr(arg(c, 1)), a)); }
FN(h_vsscanf) { ArgSrc a{c, 0, arg(c, 2), true}; ret(c, (uint32_t)do_scanf(P(arg(c, 0)), cstr(arg(c, 1)), a)); }

// longjmp: host longjmp back into the lifted function that ran setjmp (see megrt::JmpSlot). The value 0 becomes 1, as in C.
FN(h_longjmp) {
    JmpSlot* js = jmp_find(arg(c, 0));
    if (!js) { std::fprintf(stderr, "guest longjmp(0x%08x) without a matching setjmp\n", arg(c, 0)); std::fflush(nullptr); std::_Exit(139); }
    js->value = arg(c, 1) ? arg(c, 1) : 1; std::longjmp(js->env, 1);
}
FN(h_setjmp_notlifted) { std::fprintf(stderr, "guest _setjmp reached the HLE: it must be lifted inline (regenerate with --imports)\n"); std::fflush(nullptr); std::_Exit(139); }

// ---- mach host info (the game checks free memory before loading a level) ----
FN(h_host_page_size) { wr32(arg(c, 1), 4096); ret(c, 0); }                          // host_page_size(host, vm_size_t*) -> KERN_SUCCESS
FN(h_host_statistics) {                                                              // host_statistics(host, flavor, host_info_t out, count*)
    if (arg(c, 1) != 2 /* HOST_VM_INFO */) { ret(c, 4 /* KERN_INVALID_ARGUMENT */); return; }
    // struct vm_statistics: free active inactive wire zero_fill reactivations pageins pageouts faults cow_faults lookups hits (12 x 32-bit page counts).
    // Report a comfortable 128 MB device: ~60 MB free (15000 pages of 4 KB), so the game never takes its low-memory path.
    static const uint32_t v[12] = {15000, 12000, 3000, 6000, 40000, 500, 800, 0, 90000, 2000, 150000, 120000};
    uint32_t out = arg(c, 2); for (int i = 0; i < 12; i++) wr32(out + 4 * i, v[i]);
    if (arg(c, 3)) wr32(arg(c, 3), 12); ret(c, 0);
}
// ---- strftime / putwc / inet ----
FN(h_strftime) {                                                                     // strftime(buf, maxsize, format, const struct tm*)  (Darwin tm: 9 ints, gmtoff, zone)
    uint32_t buf = arg(c, 0), max = arg(c, 1), tmp = arg(c, 3); struct tm t; std::memset(&t, 0, sizeof t);
    int* f[9] = {&t.tm_sec, &t.tm_min, &t.tm_hour, &t.tm_mday, &t.tm_mon, &t.tm_year, &t.tm_wday, &t.tm_yday, &t.tm_isdst};
    for (int i = 0; i < 9; i++) *f[i] = (int)rd32(tmp + 4 * i);
    std::vector<char> tmpbuf(max ? max : 1); size_t n = std::strftime(tmpbuf.data(), tmpbuf.size(), cstr(arg(c, 2)).c_str(), &t);
    if (max) { std::memcpy(P(buf), tmpbuf.data(), n); P(buf)[n] = 0; } ret(c, (uint32_t)n);
}
FN(h_putwc) { FILE* f = F(arg(c, 1)); if (f) std::fputc((int)(arg(c, 0) & 0xff), f); ret(c, arg(c, 0)); }
static bool parse_ipv4(const std::string& s, uint32_t& netOrder) {
    unsigned a, b, d, e; char x; if (std::sscanf(s.c_str(), "%u.%u.%u.%u%c", &a, &b, &d, &e, &x) != 4 || a > 255 || b > 255 || d > 255 || e > 255) return false;
    netOrder = a | b << 8 | d << 16 | (uint32_t)e << 24; return true;               // network byte order read as a little-endian word
}
FN(h_inet_addr) { uint32_t v; ret(c, parse_ipv4(cstr(arg(c, 0)), v) ? v : 0xffffffffu); }
FN(h_inet_aton) { uint32_t v; if (!parse_ipv4(cstr(arg(c, 0)), v)) { ret(c, 0); return; } wr32(arg(c, 1), v); ret(c, 1); }
FN(h_inet_ntoa) { static uint32_t buf = 0; if (!buf) buf = gdata(20); uint32_t v = arg(c, 0);   // struct in_addr passed by value in r0
                  std::snprintf(P(buf), 20, "%u.%u.%u.%u", v & 0xff, (v >> 8) & 0xff, (v >> 16) & 0xff, v >> 24); ret(c, buf); }

void init_libc_data(Image& img) {
    const char* names[3] = {"___stdinp", "___stdoutp", "___stderrp"};
    for (int i = 0; i < 3; i++) {
        g_fileBlock[i] = gmalloc(32); wr32(g_fileBlock[i], (uint32_t)i);
        auto it = img.importAddr.find(names[i]); if (it != img.importAddr.end()) wr32(it->second, g_fileBlock[i]);
    }
    // _DefaultRuneLocale (Darwin _RuneLocale): magic@0 encoding@8 invalid_rune@48 __runetype[256]@52 __maplower[256]@1076 __mapupper[256]@2100.
    for (const char* nm : {"_DefaultRuneLocale", "__DefaultRuneLocale"})
        if (auto it = img.importAddr.find(nm); it != img.importAddr.end()) {
            uint32_t b = it->second; std::memcpy(P(b), "RuneMagA", 8); std::memcpy(P(b + 8), "UTF-8", 6); wr32(b + 48, 0xFFFD);
            for (uint32_t ch = 0; ch < 256; ch++) {
                wr32(b + 52 + 4 * ch, rune_flags(ch));
                wr32(b + 1076 + 4 * ch, ch < 128 ? (uint32_t)std::tolower((int)ch) : ch);
                wr32(b + 2100 + 4 * ch, ch < 128 ? (uint32_t)std::toupper((int)ch) : ch);
            }
        }
    if (auto it = img.importAddr.find("___mb_cur_max"); it != img.importAddr.end()) wr32(it->second, 1);
    if (auto it = img.importAddr.find("__mb_cur_max"); it != img.importAddr.end()) wr32(it->second, 1);
    if (auto it = img.importAddr.find("_environ"); it != img.importAddr.end()) wr32(it->second, gdata(8));
    if (!g_errnoAddr) g_errnoAddr = gdata(4);
}
uint32_t atexit_count() { return (uint32_t)g_atexit.size(); }

void register_libc() {
    struct { const char* n; Fn f; } t[] = {
        {"_malloc", h_malloc}, {"_calloc", h_calloc}, {"_realloc", h_realloc}, {"_free", h_free},
        {"_memcpy", h_memcpy}, {"_memmove", h_memcpy}, {"_memset", h_memset}, {"_memcmp", h_memcmp}, {"_memchr", h_memchr},
        {"_strlen", h_strlen}, {"_strcmp", h_strcmp}, {"_strcoll", h_strcmp}, {"_strncmp", h_strncmp}, {"_strcpy", h_strcpy}, {"_strncpy", h_strncpy},
        {"_strcat", h_strcat}, {"_strncat", h_strncat}, {"_strchr", h_strchr}, {"_strrchr", h_strrchr}, {"_strstr", h_strstr}, {"_strcspn", h_strcspn},
        {"_strdup", h_strdup}, {"_strlcpy", h_strlcpy}, {"_strlcat", h_strlcat}, {"_strxfrm", h_strxfrm}, {"_strtok", h_strtok},
        {"_tolower", h_tolower}, {"___tolower", h_tolower}, {"_toupper", h_toupper}, {"___toupper", h_toupper}, {"___maskrune", h_maskrune},
        {"_atoi", h_atoi}, {"_atof", h_atof}, {"_strtod", h_strtod}, {"_strtold", h_strtod}, {"_strtof", h_strtof},
        {"_getenv", h_getenv}, {"_setlocale", h_setlocale}, {"_abort", h_abort}, {"_exit", h_exit}, {"___assert_rtn", h_assert}, {"___error", h_error},
        {"___cxa_atexit", h_cxa_atexit}, {"_atexit", h_atexit},
        {"_printf", h_printf}, {"_vprintf", h_vprintf}, {"_fprintf", h_fprintf}, {"_sprintf", h_sprintf}, {"_snprintf", h_snprintf},
        {"_vsprintf", h_vsprintf}, {"_vsnprintf", h_vsnprintf}, {"_puts", h_puts}, {"_putchar", h_putchar},
        {"_fopen", h_fopen}, {"_fclose", h_fclose}, {"_fread", h_fread}, {"_fwrite", h_fwrite}, {"_fseek", h_fseek}, {"_ftell", h_ftell},
        {"_fflush", h_fflush}, {"_fgetc", h_fgetc}, {"_getc", h_fgetc}, {"_fputc", h_fputc}, {"_putc", h_fputc}, {"_fputs", h_fputs},
        {"_ungetc", h_ungetc}, {"_fileno", h_fileno}, {"_remove", h_remove}, {"_tmpfile", h_tmpfile}, {"_write", h_write}, {"_close", h_close},
        {"_mkdir", h_mkdir}, {"_getcwd", h_getcwd}, {"_stat", h_stat}, {"_opendir", h_opendir}, {"_readdir", h_readdir}, {"_closedir", h_closedir},
        {"_chdir", h_neg1}, {"_system", h_neg1}, {"_ioctl", h_neg1}, {"_socket", h_neg1}, {"_bind", h_neg1}, {"_listen", h_neg1}, {"_accept", h_neg1},
        {"_connect", h_neg1}, {"_send", h_neg1}, {"_recv", h_neg1}, {"_sendto", h_neg1}, {"_setsockopt", h_neg1}, {"_gethostbyname", h_zero},
        {"_time", h_time}, {"_gettimeofday", h_gettimeofday}, {"_localtime_r", h_localtime_r},
        {"_mach_absolute_time", h_mach_abs}, {"_mach_timebase_info", h_mach_tb}, {"_mach_host_self", h_mach_host},
        {"_pthread_key_create", h_pt_key_create}, {"_pthread_getspecific", h_pt_getspecific}, {"_pthread_setspecific", h_pt_setspecific},
        {"_pthread_once", h_pt_once}, {"_pthread_self", h_pt_self}, {"_pthread_equal", h_pt_equal}, {"_pthread_create", h_pt_create},
        {"_pthread_mutex_init", h_zero}, {"_pthread_mutex_destroy", h_zero}, {"_pthread_mutex_lock", h_zero}, {"_pthread_mutex_unlock", h_zero},
        {"_pthread_mutex_trylock", h_zero}, {"_pthread_mutexattr_init", h_zero}, {"_pthread_mutexattr_destroy", h_zero},
        {"_pthread_mutexattr_settype", h_zero}, {"_pthread_cond_init", h_zero}, {"_pthread_cond_destroy", h_zero},
        {"_pthread_cond_signal", h_zero}, {"_pthread_cond_wait", h_zero},
        {"_sinf", h_sinf}, {"_cosf", h_cosf}, {"_tanf", h_tanf}, {"_acosf", h_acosf}, {"_asinf", h_asinf}, {"_sqrtf", h_sqrtf}, {"_floorf", h_floorf},
        {"_ceilf", h_ceilf}, {"_roundf", h_roundf}, {"_logf", h_logf}, {"_lroundf", h_lroundf}, {"_sin", h_sin}, {"_cos", h_cos},
        {"_pow", h_pow}, {"_atan2", h_atan2}, {"_fmod", h_fmod},
        {"___addsf3vfp", h_addsf}, {"___subsf3vfp", h_subsf}, {"___mulsf3vfp", h_mulsf}, {"___divsf3vfp", h_divsf},
        {"___eqsf2vfp", h_eqsf}, {"___nesf2vfp", h_nesf}, {"___gesf2vfp", h_gesf}, {"___gtsf2vfp", h_gtsf}, {"___lesf2vfp", h_lesf},
        {"___ltsf2vfp", h_ltsf}, {"___unordsf2vfp", h_unordsf}, {"___adddf3vfp", h_adddf}, {"___muldf3vfp", h_muldf},
        {"___extendsfdf2vfp", h_extendsfdf}, {"___truncdfsf2vfp", h_truncdfsf}, {"___floatsisfvfp", h_floatsisf}, {"___floatsidfvfp", h_floatsidf},
        {"___floatdidf", h_floatdidf}, {"___fixsfsivfp", h_fixsfsi}, {"___fixunssfsivfp", h_fixunssfsi}, {"___fixdfdi", h_fixdfdi},
        {"___divsi3", h_divsi3}, {"___modsi3", h_modsi3}, {"___udivsi3", h_udivsi3}, {"___umodsi3", h_umodsi3},
        {"___divdi3", h_divdi3}, {"___moddi3", h_moddi3}, {"___udivdi3", h_udivdi3}, {"___umoddi3", h_umoddi3}, {"___cmpdi2", h_cmpdi2},
        {"_btowc", h_btowc}, {"_wctob", h_wctob}, {"_mbrtowc", h_mbrtowc}, {"_wcrtomb", h_wcrtomb}, {"_wcslen", h_wcslen},
        {"_wmemchr", h_wmemchr}, {"_wmemcpy", h_wmemcpy}, {"_wmemmove", h_wmemcpy}, {"_wmemset", h_wmemset}, {"_wcscoll", h_wcscoll},
        {"_wcsxfrm", h_wcsxfrm}, {"_getwc", h_weof}, {"_ungetwc", h_weof}, {"_wcsftime", h_zero}, {"_strerror", h_strerror},
        {"_fstat", h_fstat}, {"_sscanf", h_sscanf}, {"_vsscanf", h_vsscanf},
        {"_longjmp", h_longjmp}, {"_siglongjmp", h_longjmp}, {"_setjmp", h_setjmp_notlifted},
        {"_host_page_size", h_host_page_size}, {"_host_statistics", h_host_statistics}, {"_strftime", h_strftime}, {"_putwc", h_putwc},
        {"_inet_addr", h_inet_addr}, {"_inet_aton", h_inet_aton}, {"_inet_ntoa", h_inet_ntoa},
        {"_qsort", h_qsort}, {"_rand", h_rand}, {"_srand", h_srand},
    };
    for (auto& e : t) reg(e.n, e.f);
}
}
