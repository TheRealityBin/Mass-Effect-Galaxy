// CoreFoundation functions beyond the bundle/path basics in hle_objc.cpp: string and URL construction, string operations, locale/error helpers,
// and the HTTP stream API. HTTP is deliberately a failing implementation: it served EA's "More Games" feature and online services that no
// longer exist, so CFReadStreamOpen reports failure and the game takes its offline path instead of waiting for data that will never arrive.
#include "objc_internal.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#ifdef _WIN32
#include <string.h>
#define strcasecmp _stricmp   // MSVC spelling
#else
#include <strings.h>
#endif

using namespace megrt;

namespace hle {
namespace {
constexpr uint32_t kCompareCaseInsensitive = 1;
constexpr uint32_t kStreamStatusError = 7;
#define FN(n) void n(Cpu* c)

std::string text_of(uint32_t p) { return str_of(p); }
uint32_t new_cfstring(const std::string& s) { return new_obj("CFString", s); }
std::string bytes_to_string(uint32_t p, uint32_t n) { return p ? std::string(P(p), n) : std::string(); }

// ---- bundle / URL ----
FN(cf_bundleExecutableURL) { ret(c, new_obj("CFURL", "/app/MEGalaxy")); }
FN(cf_urlFromFileSystemRep) { ret(c, new_obj("CFURL", bytes_to_string(arg(c, 1), arg(c, 2)))); }       // (alloc, UInt8* buffer, CFIndex len, Boolean isDirectory)
FN(cf_urlWithString) { ret(c, new_obj("CFURL", text_of(arg(c, 1)))); }                                  // (alloc, CFStringRef, baseURL): base URLs are not used by the game

// ---- strings ----
FN(cf_stringWithBytes) { ret(c, new_cfstring(bytes_to_string(arg(c, 1), arg(c, 2)))); }                  // (alloc, bytes, numBytes, encoding, isExternalRep)
FN(cf_stringGetLength) { ret(c, (uint32_t)text_of(arg(c, 0)).size()); }
FN(cf_stringMaxSize) { ret(c, arg(c, 0) * 4 + 1); }                                                       // (length, encoding): worst case for UTF-8, plus the terminator
FN(cf_stringAppend) { if (HostObj* o = obj_of(arg(c, 0))) o->str += text_of(arg(c, 1)); }
FN(cf_stringInsert) {                                                                                     // (CFMutableStringRef, CFIndex idx, CFStringRef inserted)
    if (HostObj* o = obj_of(arg(c, 0))) { size_t i = std::min<size_t>(arg(c, 1), o->str.size()); o->str.insert(i, text_of(arg(c, 2))); } }
FN(cf_stringHasPrefix) { std::string a = text_of(arg(c, 0)), b = text_of(arg(c, 1)); ret(c, a.compare(0, b.size(), b) == 0 ? 1u : 0u); }
FN(cf_stringCompare) {                                                                                    // (a, b, CFStringCompareFlags) -> CFComparisonResult
    std::string a = text_of(arg(c, 0)), b = text_of(arg(c, 1));
    int r = (arg(c, 2) & kCompareCaseInsensitive) ? strcasecmp(a.c_str(), b.c_str()) : a.compare(b);
    ret(c, (uint32_t)(r < 0 ? -1 : r > 0 ? 1 : 0)); }
FN(cf_stringExternalRep) {                                                                                // (alloc, CFStringRef, encoding, lossByte) -> CFDataRef
    std::string s = text_of(arg(c, 1)); uint32_t d = new_obj("NSMutableData"); obj_of(d)->bytes.assign(s.begin(), s.end()); ret(c, d); }

// ---- locale / error / run loop ----
FN(cf_localeCanonical) { std::string in = text_of(arg(c, 1)); static int n = 0; if (n++ < 5) std::fprintf(stderr, "[cf] CFLocaleCreateCanonicalLocaleIdentifierFromString(\"%s\")\n", in.c_str()); ret(c, new_cfstring(in)); }                                      // (alloc, CFStringRef): identifiers are already canonical
FN(cf_errorDescription) { ret(c, new_cfstring("error")); }
FN(cf_runLoopGetCurrent) { static uint32_t rl = 0; if (!rl) rl = new_obj("CFRunLoop"); ret(c, rl); }

// ---- HTTP (always fails; see file comment) ----
FN(cf_httpCreate) { ret(c, new_obj("CFHTTPMessage")); }
FN(cf_readStreamCreate) { ret(c, new_obj("CFReadStream")); }
FN(cf_readStreamOpen) { ret(c, 0); }                                                                       // Boolean false: the stream could not be opened
FN(cf_readStreamStatus) { ret(c, kStreamStatusError); }
FN(cf_readStreamRead) { ret(c, (uint32_t)-1); }                                                            // CFIndex -1: error
FN(cf_zero) { ret(c, 0); }
FN(cf_noop) { }
}

void register_cf() {
    add_super("CFRunLoop", "NSObject"); add_super("CFHTTPMessage", "NSObject"); add_super("CFReadStream", "NSObject");
    struct { const char* n; void (*f)(Cpu*); } t[] = {
        {"_CFBundleCopyExecutableURL", cf_bundleExecutableURL}, {"_CFURLCreateFromFileSystemRepresentation", cf_urlFromFileSystemRep},
        {"_CFURLCreateWithString", cf_urlWithString}, {"_CFStringCreateWithBytes", cf_stringWithBytes}, {"_CFStringGetLength", cf_stringGetLength},
        {"_CFStringGetMaximumSizeForEncoding", cf_stringMaxSize}, {"_CFStringAppend", cf_stringAppend}, {"_CFStringInsert", cf_stringInsert},
        {"_CFStringHasPrefix", cf_stringHasPrefix}, {"_CFStringCompare", cf_stringCompare}, {"_CFStringCreateExternalRepresentation", cf_stringExternalRep},
        {"_CFLocaleCreateCanonicalLocaleIdentifierFromString", cf_localeCanonical}, {"_CFErrorCopyDescription", cf_errorDescription},
        {"_CFRunLoopGetCurrent", cf_runLoopGetCurrent},
        {"_CFHTTPMessageCreateRequest", cf_httpCreate}, {"_CFHTTPMessageSetBody", cf_noop}, {"_CFHTTPMessageSetHeaderFieldValue", cf_noop},
        {"_CFReadStreamCreateForHTTPRequest", cf_readStreamCreate}, {"_CFReadStreamOpen", cf_readStreamOpen}, {"_CFReadStreamGetStatus", cf_readStreamStatus},
        {"_CFReadStreamHasBytesAvailable", cf_zero}, {"_CFReadStreamRead", cf_readStreamRead}, {"_CFReadStreamClose", cf_noop}, {"_CFReadStreamCopyError", cf_zero},
    };
    for (auto& e : t) reg(e.n, e.f);
}
}
