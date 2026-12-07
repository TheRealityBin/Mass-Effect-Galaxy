// High-level emulation (HLE) layer: host implementations of imported functions.
// Guest ABI (iPhone OS ARM): args in r0-r3 then stack at [sp]; result in r0 (r0:r1 for 64-bit);
// floats/doubles travel in core registers (softfp), VFP is used only inside functions.
#pragma once
#include "megrt/rt.h"
#include "macho.h"
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace hle {
using megrt::Cpu;
using Fn = void (*)(Cpu*);

// ---- argument / result helpers ----------------------------------------------------------
inline uint32_t arg(Cpu* c, int i) { return i < 4 ? c->r[i] : megrt::rd32(c->r[13] + 4 * (i - 4)); }
inline uint64_t arg64(Cpu* c, int i) { return (uint64_t)arg(c, i) | (uint64_t)arg(c, i + 1) << 32; }
inline float  argf(Cpu* c, int i) { uint32_t v = arg(c, i); float f; std::memcpy(&f, &v, 4); return f; }
inline double argd(Cpu* c, int i) { uint64_t v = arg64(c, i); double d; std::memcpy(&d, &v, 8); return d; }
inline void ret(Cpu* c, uint32_t v) { c->r[0] = v; }
inline void ret64(Cpu* c, uint64_t v) { c->r[0] = (uint32_t)v; c->r[1] = (uint32_t)(v >> 32); }
inline void retf(Cpu* c, float f) { uint32_t v; std::memcpy(&v, &f, 4); c->r[0] = v; }
inline void retd(Cpu* c, double d) { uint64_t v; std::memcpy(&v, &d, 8); ret64(c, v); }
inline char* P(uint32_t a) { return (char*)megrt::g_mem + a; }
inline std::string cstr(uint32_t a) { return a ? std::string(P(a)) : std::string("(null)"); }

// Call a guest function from inside an HLE function (qsort comparators, pthread_once, ...).
uint32_t call_guest(Cpu* c, uint32_t fn, uint32_t a0 = 0, uint32_t a1 = 0, uint32_t a2 = 0, uint32_t a3 = 0);

// ---- registry ---------------------------------------------------------------------------
void reg(const char* rawName, Fn fn);                // raw Mach-O symbol name, e.g. "_malloc", "___error"
Fn   find(const std::string& rawName);
void register_libc();
void register_unwind();                              // C++ exceptions: libgcc's SjLj unwinder (hle_unwind.cpp)
void register_zlib();                                // zlib -> host zlib with z_stream marshalling (zlib_backend.cpp)
void register_al();                                  // OpenAL -> OpenAL Soft (al_backend.cpp)
uint32_t gl_peek_error();                            // gl_backend.cpp: debug (MEG_GL_CHECK)
extern bool g_skipAnyMovie;
extern std::vector<std::pair<int, std::string>> g_evals;   // runner --eval FIRING:statement (Torque console, for testing)                          // runner --skip-movies: every cutscene can be skipped
extern bool g_alRequested;                           // runner --no-audio
uint32_t al_stream_new(bool privateCtx = false);     // OpenAL streaming source (0 = no output); privateCtx: never in the game's context (movies)
void al_stream_pause(uint32_t src, bool pause);
bool al_stream_push(uint32_t src, const int16_t* pcm, size_t frames, unsigned ch, unsigned rate);
int  al_stream_reap(uint32_t src);                   // number of pushed chunks that finished playing since the last call
void al_stream_gain(uint32_t src, float gain);
void al_stream_free(uint32_t src);
void register_objc();                                // objc_msgSend dispatcher, NSObject basics, CoreFoundation paths
extern bool g_continueOnMissing;
extern bool g_traceObjc;
extern int g_traceAfterFrame;                        // runner --trace-after N: enable call tracing only from timer firing N
extern int g_maxTimerFirings;                        // runner --max-frames: stop the headless loop after this many timer firings
extern bool g_traceFs;                               // runner --trace-fs: log every file-system call with its path                              // runner --trace-objc: log every objc_msgSend
extern void (*g_summaryHook)();                       // runner prints its import summary through this on fatal errors
extern bool g_traceObjc;                             // runner --trace-objc: log every message send
extern std::string (*g_objDesc)(uint32_t);           // %@ formatting hook (set by the ObjC layer)
std::string format_args(const std::string& fmt, Cpu* c, int firstArg);   // printf-style, args from regs/stack
std::string format_va(const std::string& fmt, uint32_t vaList);   // printf-style with a guest va_list pointer
void ui_application_main(Cpu* c);                    // our UIApplicationMain: what MainWindow.nib + UIKit would do                     // runner --continue: unknown imports/selectors return 0                                // memory, string, stdio, math, time, pthread, libgcc helpers

// ---- guest memory regions ---------------------------------------------------------------
constexpr uint32_t kHeapBase = 0x10000000, kHeapEnd = 0x60000000;
constexpr uint32_t kStackTop = 0x7f800000, kStackSize = 0x800000;
constexpr uint32_t kImportData = 0xE0000000, kImportDataSize = 0x200000;
constexpr uint32_t kThunkBase = 0xF0000000;          // fake addresses that stand for imported functions

uint32_t gmalloc(uint32_t n);                        // returns 0 on failure
void     gfree(uint32_t p);
uint32_t grealloc(uint32_t p, uint32_t n);
uint32_t gsize(uint32_t p);
uint32_t gdata(uint32_t n, uint32_t align = 16);     // permanent allocation in the import data area (zeroed)

// ---- loaded image -----------------------------------------------------------------------
struct Image {
    Macho m;
    std::map<uint32_t, std::string> stubName;        // __symbol_stub4 address -> raw symbol
    std::map<uint32_t, std::string> thunkName;       // fake function address -> raw symbol
    std::map<std::string, uint32_t> importAddr;      // raw symbol -> thunk (function) or data block (data)
    std::map<std::string, uint32_t> classObj;        // external ObjC class -> fake class object address
    std::vector<uint32_t> modInit;                   // __mod_init_func entries, in order
    uint32_t mainAddr = 0;
    uint32_t relocsApplied = 0, slotsBound = 0;
};
bool load_image(const std::string& path, Image& img, std::string& err);
bool is_data_symbol(const std::string& raw);
uint32_t import_address(Image& img, const std::string& raw);
extern Image* g_img;

// ---- file system mapping ----------------------------------------------------------------
extern std::string g_bundleRoot;                     // host directory that "/app" maps to
extern std::string g_docsRoot;                       // host directory that "/docs" maps to
std::string host_path(const std::string& guest);
extern std::string g_overlayRoot;                    // files here shadow the same relative path in the bundle (runner --overlay / --language)
// Build an overlay that makes the game load the translation table for `lang` (en, fr, de, it) instead of its built-in default.
// Returns false and fills `err` if the data does not contain that language.
bool make_language_overlay(const std::string& lang, std::string& err);
void init_libc_data(Image& img);                     // wire FILE*/errno/locale data symbols
}
