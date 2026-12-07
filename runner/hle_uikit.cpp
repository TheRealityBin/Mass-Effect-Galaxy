// Host class library: Foundation basics, UIKit/CoreAnimation state objects, image decoding, audio-session stubs.
// Rendering is NOT implemented here: layers and views only record state so the game's own code can run.
#include "objc_internal.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <thread>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#include "third_party/stb_image.h"

using namespace megrt;

namespace hle {
#define FN(n) static void n(Cpu* c)

static uint32_t nsstr(const std::string& s) { return new_obj("NSString", s); }
static uint32_t array_of(std::vector<uint32_t> items) { uint32_t a = new_obj("NSMutableArray"); obj_of(a)->items = std::move(items); return a; }

// Write `n` words from a property (or zeros) to a guest struct-return pointer.
static void write_struct(Cpu* c, uint32_t out, uint32_t self, const char* key, int n) {
    auto& p = props(self); auto it = p.find(key);
    for (int i = 0; i < n; i++) wr32(out + 4 * i, it != p.end() && (size_t)i < it->second.size() ? it->second[i] : 0);
    (void)c;
}
// stret getters: r0 = result pointer, r1 = self
// Struct-returning getters whose default is the IDENTITY, not zeros: [view transform] feeds CGAffineTransformRotate in the game's rotateByAngle:. Returning garbage
// there (as the generic one-word getter did) made the GL view's rotation nonsense. n = 6 for CGAffineTransform, 16 for CATransform3D.
static void identity_getter(const char* cls, const char* sel, const char* key, int n) {
    inst_method(cls, sel, [key, n](Cpu* c) {
        auto& p = props(c->r[1]); auto it = p.find(key); uint32_t out = c->r[0];                // stret: r0 = out, r1 = self
        for (int i = 0; i < n; i++) {
            uint32_t w; if (it != p.end() && (int)it->second.size() >= n) w = it->second[(size_t)i];
            else { float v = n == 6 ? (i == 0 || i == 3 ? 1.f : 0.f) : (i % 5 == 0 ? 1.f : 0.f); std::memcpy(&w, &v, 4); }
            wr32(out + 4 * (uint32_t)i, w);
        }
    });
}
static void struct_getter(const char* cls, const char* sel, const char* key, int n) {
    inst_method(cls, sel, [key, n](Cpu* c) { write_struct(c, c->r[0], c->r[1], key, n); });
}
static std::vector<uint32_t> frame_args(Cpu* c) {          // CGRect by value: r2, r3, [sp], [sp+4]
    return {c->r[2], c->r[3], rd32(c->r[13]), rd32(c->r[13] + 4)};
}

// ---------------------------------------------------------------- Foundation
FN(h_NSString_initWithString) { HostObj* o = obj_of(c->r[0]); if (o) o->str = str_of(c->r[2]); }
FN(h_NSString_stringWithString) { ret(c, nsstr(str_of(c->r[2]))); }
FN(h_NSString_stringWithFormat) { ret(c, nsstr(format_args(c, 3, str_of(c->r[2])))); }
FN(h_NSString_initWithFormat) { if (HostObj* o = obj_of(c->r[0])) o->str = format_args(c, 3, str_of(c->r[2])); }
FN(h_NSString_append) { ret(c, nsstr(str_of(c->r[0]) + str_of(c->r[2]))); }
FN(h_NSString_appendPath) { std::string a = str_of(c->r[0]), b = str_of(c->r[2]); if (!a.empty() && a.back() != '/') a += '/'; ret(c, nsstr(a + b)); }
FN(h_NSString_hasPrefix) { std::string a = str_of(c->r[0]), b = str_of(c->r[2]); ret(c, a.compare(0, b.size(), b) == 0 ? 1u : 0u); }
FN(h_NSString_hasSuffix) { std::string a = str_of(c->r[0]), b = str_of(c->r[2]); ret(c, a.size() >= b.size() && a.compare(a.size() - b.size(), b.size(), b) == 0 ? 1u : 0u); }
FN(h_copy) { if (HostObj* o = obj_of(c->r[0])) { uint32_t n = new_obj(o->cls, o->str); *obj_of(n) = *o; obj_of(n)->rc = 1; ret(c, n); } else ret(c, send(c, c->r[0], "copyWithZone:", 0)); }

FN(h_NSArray_arrayWithObjects) { std::vector<uint32_t> v; for (int i = 2; arg(c, i); i++) { v.push_back(arg(c, i)); send(c, arg(c, i), "retain"); } ret(c, array_of(v)); }
FN(h_NSArray_array) { ret(c, array_of({})); }
FN(h_NSArray_count) { HostObj* o = obj_of(c->r[0]); ret(c, o ? (uint32_t)o->items.size() : 0); }
FN(h_NSArray_objectAtIndex) { HostObj* o = obj_of(c->r[0]); uint32_t i = c->r[2]; ret(c, o && i < o->items.size() ? o->items[i] : 0); }
FN(h_NSArray_lastObject) { HostObj* o = obj_of(c->r[0]); ret(c, o && !o->items.empty() ? o->items.back() : 0); }
FN(h_NSArray_addObject) { HostObj* o = obj_of(c->r[0]); if (o) { send(c, c->r[2], "retain"); o->items.push_back(c->r[2]); } }
FN(h_NSArray_insert) { HostObj* o = obj_of(c->r[0]); if (o && c->r[3] <= o->items.size()) { send(c, c->r[2], "retain"); o->items.insert(o->items.begin() + c->r[3], c->r[2]); } }
FN(h_NSArray_removeAt) { HostObj* o = obj_of(c->r[0]); uint32_t i = c->r[2]; if (o && i < o->items.size()) { uint32_t x = o->items[i]; o->items.erase(o->items.begin() + i); send(c, x, "release"); } }
FN(h_NSArray_removeAll) { HostObj* o = obj_of(c->r[0]); if (!o) return; auto v = std::move(o->items); o->items.clear(); for (uint32_t x : v) send(c, x, "release"); }

// NSFastEnumeration: for (x in array). NSFastEnumerationState (32-bit) = {state, itemsPtr, mutationsPtr, extra[5]}.
// We hand back all items in one batch (a guest buffer remembered in extra[0]), then 0 on the next call and free the buffer.
FN(h_NSArray_fastEnum) {
    HostObj* o = obj_of(c->r[0]); uint32_t st = c->r[2];
    if (!o || rd32(st) != 0) { if (uint32_t buf = rd32(st + 12)) { gfree(buf); wr32(st + 12, 0); } ret(c, 0); return; }
    uint32_t n = (uint32_t)o->items.size(), buf = gmalloc(4 * std::max(n, 1u));
    for (uint32_t i = 0; i < n; i++) wr32(buf + 4 * i, o->items[i]);
    static uint32_t mutations = 0; if (!mutations) mutations = gdata(4);   // loop reads *mutationsPtr each pass; it never changes
    wr32(st, 1); wr32(st + 4, buf); wr32(st + 8, mutations); wr32(st + 12, buf);
    ret(c, n);
}

// ---- NSString path helpers (POSIX-style paths) ----
static std::string std_path(const std::string& in) {          // stringByStandardizingPath: collapse //, drop ".", resolve ".."
    bool abs = !in.empty() && in[0] == '/'; std::vector<std::string> out; size_t i = 0;
    while (i <= in.size()) {
        size_t j = in.find('/', i); if (j == std::string::npos) j = in.size();
        std::string part = in.substr(i, j - i); i = j + 1;
        if (part.empty() || part == ".") continue;
        if (part == ".." && !out.empty() && out.back() != "..") out.pop_back(); else if (part == ".." && abs) continue; else out.push_back(part);
    }
    std::string r = abs ? "/" : ""; for (size_t k = 0; k < out.size(); k++) r += (k ? "/" : "") + out[k]; return r.empty() && !abs ? "." : r;
}
static std::string last_comp(const std::string& p) { std::string s = p; while (s.size() > 1 && s.back() == '/') s.pop_back(); size_t i = s.rfind('/'); return i == std::string::npos ? s : (s.size() == 1 ? s : s.substr(i + 1)); }
static std::string del_last(const std::string& p) { std::string s = p; while (s.size() > 1 && s.back() == '/') s.pop_back(); size_t i = s.rfind('/'); if (i == std::string::npos) return ""; return i == 0 ? "/" : s.substr(0, i); }
static std::string path_ext(const std::string& p) { std::string l = last_comp(p); size_t i = l.rfind('.'); return i == std::string::npos || i == 0 ? "" : l.substr(i + 1); }
FN(h_NSString_stdPath)     { ret(c, nsstr(std_path(str_of(c->r[0])))); }
FN(h_NSString_lastComp)    { ret(c, nsstr(last_comp(str_of(c->r[0])))); }
FN(h_NSString_delLast)     { ret(c, nsstr(del_last(str_of(c->r[0])))); }
FN(h_NSString_pathExt)     { ret(c, nsstr(path_ext(str_of(c->r[0])))); }
FN(h_NSString_delExt)      { std::string p = str_of(c->r[0]), e = path_ext(p); ret(c, nsstr(e.empty() ? p : p.substr(0, p.size() - e.size() - 1))); }
FN(h_NSString_appendExt)   { ret(c, nsstr(str_of(c->r[0]) + "." + str_of(c->r[2]))); }

// ---------------------------------------------------------------- NSDictionary
// Stored as alternating key,value words in HostObj::items. Keys match by string content when both are strings (the common case),
// otherwise by identity. Keys and values are retained on insert and released on removal, like Foundation.
static bool key_equal(uint32_t a, uint32_t b) {
    if (a == b) return true;
    HostObj* x = obj_of(a); HostObj* y = obj_of(b);
    auto isstr = [](HostObj* o) { return o && o->cls.find("String") != std::string::npos; };
    bool sa = isstr(x) || (!x && !str_of(a).empty()), sb = isstr(y) || (!y && !str_of(b).empty());
    return sa && sb && str_of(a) == str_of(b);
}
static long dict_find(HostObj* d, uint32_t key) { for (size_t i = 0; i + 1 < d->items.size(); i += 2) if (key_equal(d->items[i], key)) return (long)i; return -1; }
static void dict_set(Cpu* c, HostObj* d, uint32_t key, uint32_t val) {
    long i = dict_find(d, key);
    if (i >= 0) { uint32_t old = d->items[(size_t)i + 1]; send(c, val, "retain"); d->items[(size_t)i + 1] = val; send(c, old, "release"); return; }
    send(c, key, "retain"); send(c, val, "retain"); d->items.push_back(key); d->items.push_back(val);
}
FN(h_NSDict_new)      { ret(c, new_obj(c->r[0] == class_addr("NSMutableDictionary") ? "NSMutableDictionary" : "NSDictionary")); }
FN(h_NSDict_withObjectsAndKeys) {                            // +dictionaryWithObjectsAndKeys: obj1, key1, obj2, key2, ..., nil
    uint32_t d = new_obj(c->r[0] == class_addr("NSMutableDictionary") ? "NSMutableDictionary" : "NSDictionary"); HostObj* o = obj_of(d);
    for (int i = 2; arg(c, i) && arg(c, i + 1); i += 2) dict_set(c, o, arg(c, i + 1), arg(c, i));
    ret(c, d); }
FN(h_NSDict_withObjectForKey) { uint32_t d = new_obj("NSDictionary"); dict_set(c, obj_of(d), c->r[3], c->r[2]); ret(c, d); }
FN(h_NSDict_objectForKey) { HostObj* d = obj_of(c->r[0]); long i = d ? dict_find(d, c->r[2]) : -1; ret(c, i >= 0 ? d->items[(size_t)i + 1] : 0); }
FN(h_NSDict_setObjectForKey) { if (HostObj* d = obj_of(c->r[0])) dict_set(c, d, c->r[3], c->r[2]); }
FN(h_NSDict_removeObjectForKey) {
    HostObj* d = obj_of(c->r[0]); long i = d ? dict_find(d, c->r[2]) : -1; if (i < 0) return;
    uint32_t k = d->items[(size_t)i], v = d->items[(size_t)i + 1]; d->items.erase(d->items.begin() + i, d->items.begin() + i + 2); send(c, k, "release"); send(c, v, "release"); }
FN(h_NSDict_count) { HostObj* d = obj_of(c->r[0]); ret(c, d ? (uint32_t)(d->items.size() / 2) : 0); }
FN(h_NSDict_allKeys) { HostObj* d = obj_of(c->r[0]); std::vector<uint32_t> v; if (d) for (size_t i = 0; i < d->items.size(); i += 2) v.push_back(d->items[i]); ret(c, array_of(v)); }
FN(h_NSDict_allValues) { HostObj* d = obj_of(c->r[0]); std::vector<uint32_t> v; if (d) for (size_t i = 1; i < d->items.size(); i += 2) v.push_back(d->items[i]); ret(c, array_of(v)); }
FN(h_NSDict_fastEnum) {                                      // for (key in dict): enumerates the keys
    HostObj* d = obj_of(c->r[0]); uint32_t st = c->r[2];
    if (!d || rd32(st) != 0) { if (uint32_t buf = rd32(st + 12)) { gfree(buf); wr32(st + 12, 0); } ret(c, 0); return; }
    uint32_t n = (uint32_t)(d->items.size() / 2), buf = gmalloc(4 * std::max(n, 1u));
    for (uint32_t i = 0; i < n; i++) wr32(buf + 4 * i, d->items[2 * i]);
    static uint32_t mutations = 0; if (!mutations) mutations = gdata(4);
    wr32(st, 1); wr32(st + 4, buf); wr32(st + 8, mutations); wr32(st + 12, buf); ret(c, n); }

// ---- NSString constructors / slicing / comparison, NSData, NSMutableArray replace ----
static std::string utf16_to_utf8(uint32_t p, uint32_t n) {
    std::string o; for (uint32_t i = 0; i < n; i++) { uint32_t u = rd16(p + 2 * i);
        if (u < 0x80) o += (char)u; else if (u < 0x800) { o += (char)(0xC0 | (u >> 6)); o += (char)(0x80 | (u & 0x3F)); }
        else { o += (char)(0xE0 | (u >> 12)); o += (char)(0x80 | ((u >> 6) & 0x3F)); o += (char)(0x80 | (u & 0x3F)); } }
    return o; }
static std::string bytes_str(uint32_t p, uint32_t n) { return p ? std::string(P(p), n) : std::string(); }
FN(h_NSString_initUTF8) { if (HostObj* o = obj_of(c->r[0])) o->str = c->r[2] ? cstr(c->r[2]) : ""; }
FN(h_NSString_initChars) { if (HostObj* o = obj_of(c->r[0])) o->str = utf16_to_utf8(c->r[2], c->r[3]); }
FN(h_NSString_withCStringLen) { ret(c, nsstr(bytes_str(c->r[2], c->r[3]))); }
FN(h_NSString_withChars) { ret(c, nsstr(utf16_to_utf8(c->r[2], c->r[3]))); }
FN(h_NSString_withCapacity) { ret(c, new_obj("NSMutableString", "")); }
FN(h_NSString_appendString) { if (HostObj* o = obj_of(c->r[0])) o->str += str_of(c->r[2]); }
FN(h_NSString_charAt) { std::string t = str_of(c->r[0]); ret(c, c->r[2] < t.size() ? (uint32_t)(uint8_t)t[c->r[2]] : 0u); }
FN(h_NSString_compare) { int r = str_of(c->r[0]).compare(str_of(c->r[2])); ret(c, (uint32_t)(r < 0 ? -1 : r > 0 ? 1 : 0)); }   // NSComparisonResult
FN(h_NSString_substrFrom) { std::string t = str_of(c->r[0]); ret(c, nsstr(c->r[2] <= t.size() ? t.substr(c->r[2]) : "")); }
FN(h_NSString_substrTo) { std::string t = str_of(c->r[0]); ret(c, nsstr(t.substr(0, std::min<size_t>(c->r[2], t.size())))); }
FN(h_NSString_pathComponents) {
    std::string t = str_of(c->r[0]); std::vector<uint32_t> v; size_t i = 0;
    if (!t.empty() && t[0] == '/') { v.push_back(nsstr("/")); i = 1; }
    while (i < t.size()) { size_t j = t.find('/', i); if (j == std::string::npos) j = t.size(); if (j > i) v.push_back(nsstr(t.substr(i, j - i))); i = j + 1; }
    ret(c, array_of(v)); }
// NSData: bytes live in HostObj::bytes; -bytes hands out a guest copy (refreshed on every call).
FN(h_NSString_dataUsingEncoding) { std::string t = str_of(c->r[0]); uint32_t d = new_obj("NSMutableData"); HostObj* o = obj_of(d); o->bytes.assign(t.begin(), t.end()); ret(c, d); }
FN(h_NSData_length) { HostObj* o = obj_of(c->r[0]); ret(c, o ? (uint32_t)o->bytes.size() : 0); }
FN(h_NSData_bytes) {
    HostObj* o = obj_of(c->r[0]); if (!o) { ret(c, 0); return; }
    auto& p = props(c->r[0])["guestbuf"]; if (p.empty()) p.push_back(0);
    if (p[0]) gfree(p[0]);
    p[0] = gmalloc((uint32_t)std::max<size_t>(o->bytes.size(), 1)); if (!o->bytes.empty()) std::memcpy(P(p[0]), o->bytes.data(), o->bytes.size());
    ret(c, p[0]); }
FN(h_NSData_appendData) { HostObj* o = obj_of(c->r[0]); HostObj* a = obj_of(c->r[2]); if (o && a) o->bytes.insert(o->bytes.end(), a->bytes.begin(), a->bytes.end()); }
FN(h_NSMArray_replace) { HostObj* o = obj_of(c->r[0]); uint32_t i = c->r[2], n = c->r[3]; if (!o || i >= o->items.size()) return;
                         uint32_t old = o->items[i]; send(c, n, "retain"); o->items[i] = n; send(c, old, "release"); }

// ---- Foundation C functions ----
FN(h_NSLog) { std::fprintf(stderr, "NSLog: %s\n", format_args(c, 1, str_of(c->r[0])).c_str()); }                  // NSLog(NSString* format, ...)
FN(h_NSTemporaryDirectory) { static uint32_t s = 0; if (!s) s = nsstr("/tmp/"); ret(c, s); }

static uint32_t g_mainBundleObj = 0;
static uint32_t main_bundle() { if (!g_mainBundleObj) g_mainBundleObj = new_obj("NSBundle", "/app"); return g_mainBundleObj; }
FN(h_NSBundle_main) { ret(c, main_bundle()); }
FN(h_NSBundle_path) { ret(c, nsstr("/app")); }
FN(h_NSBundle_pathForResource) {                            // -pathForResource:ofType:
    std::string name = str_of(c->r[2]), ext = c->r[3] ? str_of(c->r[3]) : "", rel = name + (ext.empty() ? "" : "." + ext);
    std::error_code ec; if (!std::filesystem::exists(host_path("/app/" + rel), ec)) { ret(c, 0); return; }
    ret(c, nsstr("/app/" + rel)); }
FN(h_NSBundle_pathInDir) {                                  // -pathForResource:ofType:inDirectory:
    std::string name = str_of(c->r[2]), ext = c->r[3] ? str_of(c->r[3]) : "", dir = arg(c, 4) ? str_of(arg(c, 4)) : "";
    std::string rel = (dir.empty() ? "" : dir + "/") + name + (ext.empty() ? "" : "." + ext);
    std::error_code ec; if (!std::filesystem::exists(host_path("/app/" + rel), ec)) { ret(c, 0); return; }
    ret(c, nsstr("/app/" + rel)); }
FN(h_NSURL_fileURL) { ret(c, new_obj("NSURL", str_of(c->r[2]))); }
FN(h_NSURL_path) { ret(c, nsstr(str_of(c->r[0]))); }
FN(h_NSURL_abs) { ret(c, nsstr("file://" + str_of(c->r[0]))); }
FN(h_NSSearchPath) {                                        // NSSearchPathForDirectoriesInDomains(directory, domainMask, expandTilde)
    static const std::map<uint32_t, std::string> dirs = {{9, "/docs"}, {5, "/docs/Library"}, {13, "/docs/Library/Caches"}};
    auto it = dirs.find(c->r[0]); std::string p = it == dirs.end() ? "/docs" : it->second;
    std::error_code ec; std::filesystem::create_directories(host_path(p), ec); ret(c, array_of({nsstr(p)})); }

// ---------------------------------------------------------------- UIKit state objects
FN(h_UIView_initWithFrame) { props(c->r[0])["frame"] = frame_args(c); }
FN(h_UIImage_fromFile) {
    std::string path = host_path(str_of(c->r[2]));
    int w = 0, h = 0, n = 0; unsigned char* px = stbi_load(path.c_str(), &w, &h, &n, 4);
    if (!px) { std::fprintf(stderr, "[uikit] UIImage: cannot decode '%s'\n", path.c_str()); ret(c, 0); return; }
    uint32_t o = new_obj("UIImage", path); HostObj* ho = obj_of(o); ho->w = w; ho->h = h; ho->bytes.assign(px, px + (size_t)w * h * 4); stbi_image_free(px); ret(c, o); }
FN(h_UIImage_CGImage) { /* a CGImageRef is the same host object */ }
FN(h_UIImage_size) { HostObj* o = obj_of(c->r[1]); float w = o ? (float)o->w : 0, h = o ? (float)o->h : 0; std::memcpy(P(c->r[0]), &w, 4); std::memcpy(P(c->r[0]) + 4, &h, 4); }
FN(h_CGImageRetain) { if (HostObj* o = obj_of(c->r[0])) o->rc++; }
FN(h_CGImageRelease) { if (HostObj* o = obj_of(c->r[0])) o->rc--; }
FN(h_CGImageGetWidth) { HostObj* o = obj_of(c->r[0]); ret(c, o ? (uint32_t)o->w : 0); }
FN(h_CGImageGetHeight) { HostObj* o = obj_of(c->r[0]); ret(c, o ? (uint32_t)o->h : 0); }

FN(h_CALayer_layer) { ret(c, new_obj("CALayer")); }
// Layer hierarchy lives in the property bag (not HostObj::items): the game subclasses CALayer (GaugeComponent, CombatGauge),
// and those instances are guest-allocated, so they have no host object to hold items.
static void layer_detach(uint32_t l) {
    auto& pl = props(l); auto it = pl.find("superlayer");
    if (it == pl.end() || it->second.empty() || !it->second[0]) return;
    auto& sl = props(it->second[0])["sublayers"]; sl.erase(std::remove(sl.begin(), sl.end(), l), sl.end()); it->second.clear();
}
static void layer_insert(Cpu* c, uint32_t self, uint32_t sub, long index /* -1 = append */) {
    if (!sub) return; layer_detach(sub); auto& v = props(self)["sublayers"];
    if (index < 0 || (size_t)index > v.size()) index = (long)v.size();
    v.insert(v.begin() + index, sub); props(sub)["superlayer"] = {self}; send(c, sub, "retain");
}
static long layer_index_of(uint32_t self, uint32_t sibling) {
    auto& v = props(self)["sublayers"]; auto it = std::find(v.begin(), v.end(), sibling); return it == v.end() ? -1 : (long)(it - v.begin());
}
FN(h_CALayer_addSublayer) { layer_insert(c, c->r[0], c->r[2], -1); }
FN(h_CALayer_insertAtIndex) { layer_insert(c, c->r[0], c->r[2], (long)c->r[3]); }
FN(h_CALayer_insertAbove) { long i = layer_index_of(c->r[0], c->r[3]); layer_insert(c, c->r[0], c->r[2], i < 0 ? -1 : i + 1); }
FN(h_CALayer_insertBelow) { long i = layer_index_of(c->r[0], c->r[3]); layer_insert(c, c->r[0], c->r[2], i < 0 ? 0 : i); }
FN(h_CALayer_removeFromSuperlayer) { uint32_t self = c->r[0]; auto& p = props(self)["superlayer"]; bool had = !p.empty() && p[0]; layer_detach(self); if (had) send(c, self, "release"); }
FN(h_CALayer_sublayers) { auto& v = props(c->r[0])["sublayers"]; ret(c, v.empty() ? 0 : array_of(v)); }   // UIKit returns nil when there are none
FN(h_CALayer_superlayer) { auto& p = props(c->r[0]); auto it = p.find("superlayer"); ret(c, it != p.end() && !it->second.empty() ? it->second[0] : 0); }
FN(h_noop) { }
FN(h_CAAnimation_animation) { auto it = class_addr("CAKeyframeAnimation"); (void)it; ret(c, new_obj("CAKeyframeAnimation")); }
FN(h_NSValue_CATransform3D) { uint32_t v = new_obj("NSValue"); std::vector<uint32_t> w = {c->r[2], c->r[3]}; for (int i = 0; i < 14; i++) w.push_back(rd32(c->r[13] + 4 * i)); props(v)["value"] = w; ret(c, v); }

// CATransform3DMakeRotation(angle, x, y, z): returns a 4x4 float matrix through r0 (struct return); angle=r1, x=r2, y=r3, z=[sp]
FN(h_CATransform3DMakeRotation) {
    float a = argf(c, 1), x = argf(c, 2), y = argf(c, 3), z = argf(c, 4), m[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    float len = std::sqrt(x * x + y * y + z * z);
    if (len > 0) {
        x /= len; y /= len; z /= len; float cs = std::cos(a), sn = std::sin(a), t = 1 - cs;
        float r[16] = {t*x*x + cs, t*x*y + sn*z, t*x*z - sn*y, 0,  t*x*y - sn*z, t*y*y + cs, t*y*z + sn*x, 0,  t*x*z + sn*y, t*y*z - sn*x, t*z*z + cs, 0,  0,0,0,1};
        std::memcpy(m, r, sizeof m);
    }
    std::memcpy(P(c->r[0]), m, sizeof m);
}

// ---------------------------------------------------------------- CoreAnimation / CoreGraphics transforms
// Matrices are row-major with the row-vector convention (v' = v * M), as in Apple's headers. Structs larger than 4 bytes are
// returned through a hidden pointer in r0 and passed by value as consecutive words (r1..r3, then the stack).
static float bf(uint32_t v) { float f; std::memcpy(&f, &v, 4); return f; }
static uint32_t word(Cpu* c, int i) { return i < 3 ? c->r[1 + i] : rd32(c->r[13] + 4 * (i - 3)); }   // i-th word after the return pointer
static void m4_mul(const float a[16], const float b[16], float o[16]) {                              // o = a x b
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) { float s = 0; for (int k = 0; k < 4; k++) s += a[4 * i + k] * b[4 * k + j]; o[4 * i + j] = s; }
}
static void m4_rotation(float a, float x, float y, float z, float m[16]) {
    static const float id[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1}; std::memcpy(m, id, sizeof id);
    float len = std::sqrt(x * x + y * y + z * z); if (len <= 0) return;
    x /= len; y /= len; z /= len; float cs = std::cos(a), sn = std::sin(a), t = 1 - cs;
    float r[16] = {t*x*x + cs, t*x*y + sn*z, t*x*z - sn*y, 0,  t*x*y - sn*z, t*y*y + cs, t*y*z + sn*x, 0,  t*x*z + sn*y, t*y*z - sn*x, t*z*z + cs, 0,  0,0,0,1};
    std::memcpy(m, r, sizeof r);
}
FN(h_CATransform3DRotate) {                                  // (t, angle, x, y, z): t' = rotation * t
    float t[16], r[16], o[16]; for (int i = 0; i < 16; i++) t[i] = bf(word(c, i));
    m4_rotation(bf(word(c, 16)), bf(word(c, 17)), bf(word(c, 18)), bf(word(c, 19)), r); m4_mul(r, t, o); std::memcpy(P(c->r[0]), o, sizeof o); }
FN(h_CATransform3DScale) {                                   // (t, sx, sy, sz): scale * t  == rows 1..3 of t scaled by sx, sy, sz
    float t[16]; for (int i = 0; i < 16; i++) t[i] = bf(word(c, i));
    float s[3] = {bf(word(c, 16)), bf(word(c, 17)), bf(word(c, 18))};
    for (int row = 0; row < 3; row++) for (int col = 0; col < 4; col++) t[4 * row + col] *= s[row];
    std::memcpy(P(c->r[0]), t, sizeof t); }
static void affine_out(Cpu* c, float a, float b, float cc, float d, float tx, float ty) { float v[6] = {a, b, cc, d, tx, ty}; std::memcpy(P(c->r[0]), v, sizeof v); }
static void affine_in(Cpu* c, float t[6]) { for (int i = 0; i < 6; i++) t[i] = bf(word(c, i)); }
// t1 x t2 for {a b c d tx ty}
static void affine_concat(const float t1[6], const float t2[6], float o[6]) {
    o[0] = t1[0]*t2[0] + t1[1]*t2[2]; o[1] = t1[0]*t2[1] + t1[1]*t2[3];
    o[2] = t1[2]*t2[0] + t1[3]*t2[2]; o[3] = t1[2]*t2[1] + t1[3]*t2[3];
    o[4] = t1[4]*t2[0] + t1[5]*t2[2] + t2[4]; o[5] = t1[4]*t2[1] + t1[5]*t2[3] + t2[5];
}
FN(h_CGAffineMakeRotation) { float a = argf(c, 1); affine_out(c, std::cos(a), std::sin(a), -std::sin(a), std::cos(a), 0, 0); }
FN(h_CGAffineMakeScale) { affine_out(c, argf(c, 1), 0, 0, argf(c, 2), 0, 0); }
FN(h_CGAffineRotate) { float t[6], r[6], o[6], a = bf(word(c, 6)); affine_in(c, t); r[0] = std::cos(a); r[1] = std::sin(a); r[2] = -std::sin(a); r[3] = std::cos(a); r[4] = r[5] = 0;
                       affine_concat(r, t, o); affine_out(c, o[0], o[1], o[2], o[3], o[4], o[5]); }
FN(h_CGAffineTranslate) { float t[6], r[6] = {1, 0, 0, 1, bf(word(c, 6)), bf(word(c, 7))}, o[6]; affine_in(c, t); affine_concat(r, t, o); affine_out(c, o[0], o[1], o[2], o[3], o[4], o[5]); }
FN(h_CGColorSpaceCreate) { ret(c, new_obj("CGColorSpace")); }
// The game imports no CGContext* drawing functions (only this accessor), so a single opaque handle is enough until rendering exists.
FN(h_UIGraphicsGetCurrentContext) { static uint32_t ctx = 0; if (!ctx) ctx = new_obj("CGContext"); ret(c, ctx); }
static void init_float_const(const char* sym, std::initializer_list<float> v) {
    auto it = g_img->importAddr.find(sym); if (it == g_img->importAddr.end()) return;
    uint32_t a = it->second; for (float f : v) { uint32_t w; std::memcpy(&w, &f, 4); wr32(a, w); a += 4; }
}

// ---------------------------------------------------------------- audio session / run loop / misc C
FN(h_ret0) { ret(c, 0); }
// NOTE: nested run-loop slices must NOT deliver queued events. The game pumps CFRunLoopRunInMode for a few milliseconds inside
// applicationDidFinishLaunching: (e.g. to flush UI); a cutscene takes seconds, so its "finished" notification can only arrive after
// launch and engine initialisation are complete. Events are delivered by the top-level loop (run_loop_pending) instead.
FN(h_CFRunLoopRunInMode) { /* (mode, seconds in r1:r2 -- Apple ARM does not align 64-bit args, seconds, returnAfterSourceHandled) */ ret(c, 3 /* kCFRunLoopRunTimedOut */); }
FN(h_gcvt) {                                                // gcvt(double value, int ndigit, char* buf)
    double v = argd(c, 0); int nd = (int)c->r[2]; uint32_t buf = c->r[3];
    std::snprintf(P(buf), 64, "%.*g", nd, v); ret(c, buf); }

// z-order: later subviews are on top. bringSubviewToFront: matters for hit-testing (the game raises the command wheel above the OpenGL view).
FN(h_UIView_bringToFront) { auto& v = props(c->r[0])["subviews"]; auto it = std::find(v.begin(), v.end(), c->r[2]); if (it != v.end()) { v.erase(it); v.push_back(c->r[2]); } }
FN(h_UIView_sendToBack)   { auto& v = props(c->r[0])["subviews"]; auto it = std::find(v.begin(), v.end(), c->r[2]); if (it != v.end()) { v.erase(it); v.insert(v.begin(), c->r[2]); } }
// ---------------------------------------------------------------- layout pass
// UIKit calls -layoutSubviews on the run loop when a view first appears in a window or is marked dirty. The game creates its OpenGL framebuffer
// there (-[iPhoneOGLVideo layoutSubviews] -> createFramebuffer), so without this pass nothing is ever drawn. Parents are laid out before children.
static std::vector<uint32_t> g_layoutQueue;
static void mark_layout(uint32_t v) { if (v && std::find(g_layoutQueue.begin(), g_layoutQueue.end(), v) == g_layoutQueue.end()) g_layoutQueue.push_back(v); }
static void mark_layout_tree(uint32_t v, int depth = 0) {
    if (!v || depth > 64) return;
    mark_layout(v); auto it = props(v).find("subviews"); if (it == props(v).end()) return;
    std::vector<uint32_t> kids = it->second; for (uint32_t k : kids) mark_layout_tree(k, depth + 1);
}
static void layout_pass(Cpu* c) {
    for (int guard = 0; guard < 8 && !g_layoutQueue.empty(); guard++) {              // layout may dirty views again; bound the loop
        std::vector<uint32_t> q; q.swap(g_layoutQueue);
        for (uint32_t v : q) send(c, v, "layoutSubviews");
    }
}
FN(h_UIView_setNeedsLayout) { mark_layout(c->r[0]); }
FN(h_UIView_layoutIfNeeded) { auto it = std::find(g_layoutQueue.begin(), g_layoutQueue.end(), c->r[0]); if (it != g_layoutQueue.end()) { g_layoutQueue.erase(it); send(c, c->r[0], "layoutSubviews"); } }
FN(h_UIWindow_makeKeyAndVisible) { mark_layout_tree(c->r[0]); }

// ---------------------------------------------------------------- view hierarchy
// Hierarchy is recorded in the property bag so it works for host views (UIWindow) and for guest-allocated instances of game
// subclasses (ResponseSensor : UIView). Nothing is drawn here; the structure is needed so the game's own code can run.
static void detach(uint32_t v) {
    auto& pv = props(v); auto it = pv.find("superview");
    if (it == pv.end() || it->second.empty() || !it->second[0]) return;
    auto& sv = props(it->second[0])["subviews"]; sv.erase(std::remove(sv.begin(), sv.end(), v), sv.end()); it->second.clear();
}
FN(h_UIView_addSubview) {
    uint32_t self = c->r[0], sub = c->r[2]; if (!sub) return;
    detach(sub); props(self)["subviews"].push_back(sub); props(sub)["superview"] = {self}; send(c, sub, "retain"); mark_layout_tree(sub); }
FN(h_UIView_insertSubviewAt) {                               // -insertSubview:atIndex:
    uint32_t self = c->r[0], sub = c->r[2]; if (!sub) return;
    detach(sub); auto& v = props(self)["subviews"]; v.insert(v.begin() + std::min<size_t>(c->r[3], v.size()), sub);
    props(sub)["superview"] = {self}; send(c, sub, "retain"); }
FN(h_UIView_removeFromSuperview) { uint32_t self = c->r[0]; bool had = !props(self)["superview"].empty() && props(self)["superview"][0]; detach(self); if (had) send(c, self, "release"); }
FN(h_UIView_superview) { auto& p = props(c->r[0]); auto it = p.find("superview"); ret(c, it != p.end() && !it->second.empty() ? it->second[0] : 0); }
FN(h_UIView_subviews) { ret(c, array_of(props(c->r[0])["subviews"])); }
FN(h_UIView_window) {
    for (uint32_t v = c->r[0], guard = 0; v && guard < 256; guard++) {
        HostObj* o = obj_of(v); if (o && o->cls == "UIWindow") { ret(c, v); return; }
        auto& p = props(v); auto it = p.find("superview"); v = it != p.end() && !it->second.empty() ? it->second[0] : 0;
    }
    ret(c, 0); }
FN(h_UIView_layer) {                                         // a view owns one layer for its lifetime
    auto& p = props(c->r[0]); auto it = p.find("layer");
    if (it == p.end() || it->second.empty()) { uint32_t l = new_obj("CALayer"); props(l)["owner"] = {c->r[0]}; it = p.insert({"layer", {l}}).first; }   // layer remembers its view (its size comes from the view)
    ret(c, it->second[0]); }

static std::vector<std::function<void(Cpu*)>> g_pending;     // callbacks to run from the top-level loop, in order

// ---------------------------------------------------------------- UIColor / UIFont / text measurement
// Colours keep RGBA floats in the property bag. Fonts keep name and point size. Until there is a text renderer, text width is
// ESTIMATED as 0.5 em per character (line height 1.2 em), so layout is approximately right but not glyph-exact.
static uint32_t fbits(float f) { uint32_t w; std::memcpy(&w, &f, 4); return w; }
static uint32_t make_color(float r, float g, float b, float a) { uint32_t o = new_obj("UIColor"); props(o)["rgba"] = {fbits(r), fbits(g), fbits(b), fbits(a)}; return o; }
#define COLOR_FN(name, r, g, b, a) FN(name) { ret(c, make_color(r, g, b, a)); }
COLOR_FN(h_color_black, 0, 0, 0, 1) COLOR_FN(h_color_white, 1, 1, 1, 1) COLOR_FN(h_color_clear, 0, 0, 0, 0) COLOR_FN(h_color_gray, 0.5f, 0.5f, 0.5f, 1)
COLOR_FN(h_color_red, 1, 0, 0, 1) COLOR_FN(h_color_green, 0, 1, 0, 1) COLOR_FN(h_color_magenta, 1, 0, 1, 1) COLOR_FN(h_color_darkText, 0, 0, 0, 1)
FN(h_color_rgba) { ret(c, make_color(argf(c, 2), argf(c, 3), argf(c, 4), argf(c, 5))); }              // +colorWithRed:green:blue:alpha:
FN(h_color_white_alpha) { ret(c, make_color(argf(c, 2), argf(c, 2), argf(c, 2), argf(c, 3))); }       // +colorWithWhite:alpha:
static uint32_t make_font(const std::string& name, float size) { uint32_t o = new_obj("UIFont", name); props(o)["size"] = {fbits(size)}; return o; }
static float font_size(uint32_t f) { auto& p = props(f); auto it = p.find("size"); if (it == p.end() || it->second.empty()) return 12.f; float v; std::memcpy(&v, &it->second[0], 4); return v; }
FN(h_font_named) { ret(c, make_font(str_of(c->r[2]), argf(c, 3))); }
FN(h_font_system) { ret(c, make_font("Helvetica", argf(c, 2))); }
FN(h_font_bold) { ret(c, make_font("Helvetica-Bold", argf(c, 2))); }
FN(h_font_withSize) { HostObj* o = obj_of(c->r[0]); ret(c, make_font(o ? o->str : "Helvetica", argf(c, 2))); }
FN(h_font_labelSize) { retf(c, 17.0f); }
FN(h_font_pointSize) { retf(c, font_size(c->r[0])); }
FN(h_font_name) { HostObj* o = obj_of(c->r[0]); ret(c, nsstr(o ? o->str : "Helvetica")); }
static void put_size(uint32_t out, float w, float h) { std::memcpy(P(out), &w, 4); std::memcpy(P(out) + 4, &h, 4); }
FN(h_str_sizeWithFont) {                                                  // struct return: r0 = out, r1 = self, r3 = font
    float sz = font_size(c->r[3]); put_size(c->r[0], (float)str_of(c->r[1]).size() * sz * 0.5f, sz * 1.2f); }
FN(h_str_sizeWithFontConstrained) {                                       // r3 = font, [sp] = constrained w, [sp+4] = h, [sp+8] = line break mode
    float sz = font_size(c->r[3]), maxw = bf(rd32(c->r[13])); float w = (float)str_of(c->r[1]).size() * sz * 0.5f, lh = sz * 1.2f;
    if (maxw > 0 && w > maxw) { int lines = (int)std::ceil(w / maxw); put_size(c->r[0], maxw, lh * (float)lines); } else put_size(c->r[0], w, lh); }

// ---------------------------------------------------------------- UIView animation blocks
// There is no clock or renderer yet, so animations complete instantly: property changes were already applied by the property
// bag when they were made, and commitAnimations queues the delegate's did-stop callback for the top-level loop (so the game's
// "animation finished, do the next step" logic still runs, and never re-enters guest code from inside the commit call).
struct AnimTxn { uint32_t id = 0, ctx = 0, delegate = 0; std::string stopSel; };
static std::vector<AnimTxn> g_anim;
static uint32_t make_number(double v, bool isBool) { uint32_t n = new_obj("NSNumber"); uint32_t w[2]; std::memcpy(w, &v, 8); props(n)["value"] = {w[0], w[1], isBool ? 1u : 0u}; return n; }
static double number_value(uint32_t n) { auto& p = props(n)["value"]; if (p.size() < 2) return 0; uint32_t w[2] = {p[0], p[1]}; double v; std::memcpy(&v, w, 8); return v; }
FN(h_UIView_beginAnimations) { AnimTxn t; t.id = c->r[2]; t.ctx = c->r[3]; g_anim.push_back(t); }
FN(h_UIView_setAnimationDelegate) { if (!g_anim.empty()) g_anim.back().delegate = c->r[2]; }
FN(h_UIView_setAnimationDidStopSelector) { if (!g_anim.empty()) g_anim.back().stopSel = c->r[2] ? sel_name(c->r[2]) : std::string(); }
FN(h_UIView_commitAnimations) {
    if (g_anim.empty()) return;
    AnimTxn t = g_anim.back(); g_anim.pop_back();
    if (!t.delegate || t.stopSel.empty()) return;
    g_pending.push_back([t](Cpu* cc) {                       // -animationDidStop:(NSString*)id finished:(NSNumber*)finished context:(void*)ctx
        send(cc, t.delegate, t.stopSel.c_str(), t.id, make_number(1, true));       // the trailing context argument is not used by the game
    });
}
FN(h_NSNumber_bool) { ret(c, make_number(number_value(c->r[0]) != 0, true)); }
FN(h_NSNumber_boolValue) { ret(c, number_value(c->r[0]) != 0 ? 1u : 0u); }
FN(h_NSNumber_intValue) { ret(c, (uint32_t)(int32_t)number_value(c->r[0])); }
FN(h_NSNumber_floatValue) { retf(c, (float)number_value(c->r[0])); }
FN(h_NSNumber_doubleValue) { retd(c, number_value(c->r[0])); }
FN(h_NSNumber_withInt) { ret(c, make_number((double)(int32_t)c->r[2], false)); }
FN(h_NSNumber_withBool) { ret(c, make_number(c->r[2] & 0xff ? 1 : 0, true)); }
FN(h_NSNumber_withFloat) { ret(c, make_number((double)argf(c, 2), false)); }

// ---------------------------------------------------------------- UIAlertView
// No dialog is shown; title and message are logged so we can see what the game is reporting.
FN(h_UIAlert_init) {                                         // -initWithTitle:message:delegate:cancelButtonTitle:otherButtonTitles:...
    uint32_t self = c->r[0]; auto& p = props(self);
    p["title"] = {c->r[2]}; p["message"] = {c->r[3]}; p["delegate"] = {arg(c, 4)};
    std::fprintf(stderr, "[alert] created: \"%s\" -- %s\n", str_of(c->r[2]).c_str(), str_of(c->r[3]).c_str()); }
FN(h_UIAlert_show) { auto& p = props(c->r[0]); std::fprintf(stderr, "[alert] shown: \"%s\" -- %s\n", str_of(p["title"].empty() ? 0 : p["title"][0]).c_str(), str_of(p["message"].empty() ? 0 : p["message"][0]).c_str()); }

// ---------------------------------------------------------------- NSTimer + virtual-time run loop
// The game's frame loop is an NSTimer. Time here is virtual: the loop jumps straight to the next due timer, so headless runs are
// deterministic and fast. A windowed build will pace against the real clock instead.
int g_maxTimerFirings = 3;
int g_uiRevealFrame = 0;
int g_traceAfterFrame = 0;
bool g_realtime = false;
struct Timer { uint32_t obj, target, userInfo; std::string sel; double interval, due; bool repeats, valid; };
static std::vector<Timer> g_timers;
static double g_vnow = 0;
static uint32_t add_timer(Cpu* c, bool scheduled) {
    (void)scheduled; double interval = argd(c, 2);                                  // NSTimeInterval: r2:r3 (Apple ARM does not align 64-bit args)
    Timer t; t.target = arg(c, 4); t.sel = sel_name(arg(c, 5)); t.userInfo = arg(c, 6); t.repeats = (arg(c, 7) & 0xff) != 0;
    t.interval = interval > 0 ? interval : 0.001; t.due = g_vnow + t.interval; t.valid = true; t.obj = new_obj("NSTimer");
    props(t.obj)["userInfo"] = {t.userInfo}; send(c, t.target, "retain");
    g_timers.push_back(t); return t.obj;
}
FN(h_NSTimer_scheduled) { ret(c, add_timer(c, true)); }
FN(h_NSTimer_invalidate) { for (auto& t : g_timers) if (t.obj == c->r[0]) t.valid = false; }
FN(h_NSTimer_isValid) { for (auto& t : g_timers) if (t.obj == c->r[0]) { ret(c, t.valid ? 1u : 0u); return; } ret(c, 0); }
FN(h_NSTimer_userInfo) { auto& p = props(c->r[0]); auto it = p.find("userInfo"); ret(c, it != p.end() && !it->second.empty() ? it->second[0] : 0); }
void run_timers(Cpu* c, int maxFirings) {
    int fired = 0;
    while (fired < maxFirings) {
        Timer* next = nullptr; for (auto& t : g_timers) if (t.valid && (!next || t.due < next->due)) next = &t;
        if (!next) { std::fprintf(stderr, "[loop] no active timers after %d firings; run loop would now go idle\n", fired); return; }
        if (g_realtime) {                                                          // pace to the wall clock; keep the window responsive while waiting
            static auto t0 = std::chrono::steady_clock::now(); double due = next->due;
            // A long frame (level/scene load) leaves the schedule behind the wall clock. NSTimer skips missed firings rather than catching
            // up; firing back to back instead ran everything driven by run-loop time (cutscenes, queue timing) fast-forward afterwards
            // (user report 2026-11-13: in-game cutscenes far too fast). So when more than 0.1 s behind, move the schedule's origin forward.
            { double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
              static const bool noRebase = std::getenv("MEG_NO_REBASE") != nullptr;   // debug: the old catch-up behaviour, for comparison
              if (el - due > 0.1 && !noRebase) t0 += std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(el - due)); }
            for (;;) { double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); if (el >= due) break;
                       input_pump_sdl(); std::this_thread::sleep_for(std::chrono::microseconds(500)); }
        }
        if (g_traceAfterFrame && fired + 1 == g_traceAfterFrame && megrt::g_traceRootsConfigured) megrt::g_traceMode = 1;
        if (g_uiRevealFrame && fired + 1 == g_uiRevealFrame) {                      // debug: --ui-reveal F un-hides every window subview so the compositor output can be inspected
            for (uint32_t r : ui_view_roots()) { HostObj* o = obj_of(r); if (!o || o->cls != "UIWindow") continue;
                auto kids = props(r)["subviews"]; uint32_t glv = gl_geometry().view;
                for (uint32_t v : kids) { auto& pv = props(v); pv.erase("hidden"); uint32_t one; float f = 1.f; std::memcpy(&one, &f, 4); pv["alpha"] = {one}; }
                auto& sv = props(r)["subviews"]; for (uint32_t v : kids) if (v != glv) { sv.erase(std::find(sv.begin(), sv.end(), v)); sv.push_back(v); } }   // raise them above the GL view, as the game's bringSubviewToFront: does
            std::fprintf(stderr, "[ui] revealed all window subviews at firing %d\n", fired + 1);
        }
        if (static const char* st = std::getenv("MEG_STALL_AT"); st) {              // debug: MEG_STALL_AT=FIRING:MS makes one frame slow (like a scene load)
            int at = std::atoi(st), ms = std::atoi(std::strchr(st, ':') ? std::strchr(st, ':') + 1 : "0");
            if (fired + 1 == at) { std::fprintf(stderr, "[loop] stalling %d ms at firing %d\n", ms, at); std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
        }
        input_tick(fired + 1);                                                      // scripted (--inject) mouse events due at this firing
        for (auto& ev : g_evals) if (ev.first == fired + 1) {                        // --eval: run a Torque console statement (debug/testing)
            uint32_t str = gdata((uint32_t)ev.second.size() + 1); std::memcpy(P(str), ev.second.c_str(), ev.second.size() + 1);
            std::fprintf(stderr, "[eval] firing %d: %s\n", fired + 1, ev.second.c_str());
            call_guest(c, 0x00281e90u /* Con::evaluate(const char*, bool echo, const char* file) */, str, 1, 0);
        }
        g_vnow = next->due; uint32_t obj = next->obj, target = next->target; std::string sel = next->sel;
        if (next->repeats) next->due += next->interval; else next->valid = false;
        if (!g_realtime) std::fprintf(stderr, "[loop] t=%.3fs firing timer -> -[0x%08x %s]  (firing %d)\n", g_vnow, target, sel.c_str(), fired + 1);
        send(c, target, sel.c_str(), obj);                                          // may add/invalidate timers: `next` must not be used after this
        run_loop_pending(c); input_accel_tick(c, g_vnow); aq_tick(c, g_vnow); movie_tick(c, g_vnow); fired++;
        // Drop finished timers. The game schedules a new one-shot timer every frame; keeping them all leaked one host object per frame
        // (the "import data area exhausted" crashes after long sessions, user reports 2026-11-13) and made this loop's scan slower and slower.
        // As on iOS, the run loop's retain on the target is released; the timer itself is freed unless the game retained it.
        for (size_t k = 0; k < g_timers.size();) {
            if (g_timers[k].valid) { k++; continue; }
            Timer t = g_timers[k]; g_timers.erase(g_timers.begin() + (long)k);
            if (t.target) send(c, t.target, "release");
            HostObj* o = obj_of(t.obj); if (o && o->rc <= 1) free_host_obj(t.obj);
        }
    }
    std::fprintf(stderr, "[loop] stopped after %d timer firings (--max-frames)\n", fired);
}

// ---------------------------------------------------------------- CoreAnimation: layer animations
// There is no compositor, so animations do not run. Layers remember what was added (so removal and queries behave), and a FINITE animation notifies its
// delegate's -animationDidStop:finished: from the run loop, so "animation finished, continue" logic works. Endless animations (repeatCount ~ infinity,
// e.g. spinning icons) never finish, as on a device.
static std::string anim_class_for(uint32_t recv) { return recv == class_addr("CABasicAnimation") ? "CABasicAnimation" : "CAKeyframeAnimation"; }
FN(h_CAAnim_new) { ret(c, new_obj(anim_class_for(c->r[0]))); }                                                  // +animation
FN(h_CAAnim_newKeyPath) { uint32_t a = new_obj(anim_class_for(c->r[0])); props(a)["keyPath"] = {c->r[2]}; ret(c, a); }   // +animationWithKeyPath:
FN(h_CALayer_addAnimation) {                                                                                     // -addAnimation:forKey:
    uint32_t layer = c->r[0], anim = c->r[2], key = c->r[3]; if (!anim) return;
    auto& as = props(layer)["anims"]; auto& ks = props(layer)["animkeys"]; as.push_back(anim); ks.push_back(key); send(c, anim, "retain");
    auto& pa = props(anim); auto del = pa.find("delegate"); auto rc = pa.find("repeatCount");
    float repeat = rc != pa.end() && !rc->second.empty() ? bf(rc->second[0]) : 1.0f;
    if (del == pa.end() || del->second.empty() || !del->second[0] || repeat > 1.0e6f) return;
    uint32_t d = del->second[0];
    g_pending.push_back([d, anim](Cpu* cc) { if (responds(d, "animationDidStop:finished:")) send(cc, d, "animationDidStop:finished:", anim, 1); });
}
FN(h_CALayer_removeAnimation) {                                                                                 // -removeAnimationForKey:
    uint32_t layer = c->r[0]; std::string k = str_of(c->r[2]); auto& as = props(layer)["anims"]; auto& ks = props(layer)["animkeys"];
    for (size_t i = ks.size(); i-- > 0;) if (str_of(ks[i]) == k) { send(c, as[i], "release"); as.erase(as.begin() + i); ks.erase(ks.begin() + i); } }
FN(h_CALayer_removeAll) { uint32_t layer = c->r[0]; auto& as = props(layer)["anims"]; for (uint32_t a : as) send(c, a, "release"); as.clear(); props(layer)["animkeys"].clear(); }
FN(h_CALayer_presentation) { /* the presentation layer reflects in-flight animation; with none running it is the layer itself (r0 unchanged) */ }
FN(h_one) { ret(c, 1); }

// ---------------------------------------------------------------- notifications + pending-event queue
// NSNotificationCenter delivers synchronously on post. Things that are asynchronous on a device (movie playback finishing)
// go through g_pending and are delivered from run_loop_pending(), so guest code is never re-entered from inside the call
// that started them.
struct Observer { uint32_t obs; std::string sel, name; uint32_t obj; };
static std::vector<Observer> g_observers;
// (g_pending is declared above, next to the animation code that also uses it)
static uint32_t g_center = 0;

static void deliver(Cpu* c, const std::string& name, uint32_t obj) {
    uint32_t n = new_obj("NSNotification", name); props(n)["object"] = {obj};
    std::vector<Observer> snapshot = g_observers;              // handlers may add/remove observers while we iterate
    for (auto& o : snapshot) {
        if (!(o.name.empty() || o.name == name) || (o.obj && o.obj != obj)) continue;
        bool still = false; for (auto& x : g_observers) if (x.obs == o.obs && x.sel == o.sel && x.name == o.name) still = true;
        if (still) send(c, o.obs, o.sel.c_str(), n);
    }
}
void run_loop_pending(Cpu* c) {
    input_deliver(c);                                       // mouse -> touches, delivered between guest calls like UIKit does
    layout_pass(c);
    for (int guard = 0; guard < 10000 && !g_pending.empty(); guard++) {
        auto fn = std::move(g_pending.front()); g_pending.erase(g_pending.begin()); fn(c); layout_pass(c);
    }
}
FN(h_NSNC_default) { if (!g_center) g_center = new_obj("NSNotificationCenter"); ret(c, g_center); }
FN(h_NSNC_add) {                                            // -addObserver:selector:name:object:  (name, object are on the stack)
    g_observers.push_back({c->r[2], sel_name(c->r[3]), arg(c, 4) ? str_of(arg(c, 4)) : std::string(), arg(c, 5)}); }
FN(h_NSNC_remove) { uint32_t o = c->r[2]; for (size_t i = g_observers.size(); i-- > 0;) if (g_observers[i].obs == o) g_observers.erase(g_observers.begin() + i); }
FN(h_NSNC_removeNamed) {                                    // -removeObserver:name:object:
    uint32_t o = c->r[2]; std::string nm = c->r[3] ? str_of(c->r[3]) : std::string();
    for (size_t i = g_observers.size(); i-- > 0;) if (g_observers[i].obs == o && (nm.empty() || g_observers[i].name == nm)) g_observers.erase(g_observers.begin() + i); }
FN(h_NSNC_post) { deliver(c, str_of(c->r[2]), c->r[3]); }
FN(h_NSNote_name) { HostObj* o = obj_of(c->r[0]); ret(c, nsstr(o ? o->str : "")); }
FN(h_NSNote_object) { auto& p = props(c->r[0]); auto it = p.find("object"); ret(c, it != p.end() && !it->second.empty() ? it->second[0] : 0); }

// ---------------------------------------------------------------- NSDate / NSRunLoop
// NSDate holds seconds since 2001-01-01 (the reference date) on the wall clock, like gettimeofday. The game reads
// +timeIntervalSinceReferenceDate when a power is used (command wheel); dateWithTimeIntervalSinceNow: is used with runMode:beforeDate:.
static double ns_now() { return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count() - 978307200.0; }
static uint32_t new_date(double t) { uint32_t d = new_obj("NSDate"); uint64_t b; std::memcpy(&b, &t, 8); props(d)["t"] = {(uint32_t)b, (uint32_t)(b >> 32)}; return d; }
static double date_of(uint32_t d) {
    auto& p = props(d); auto it = p.find("t"); if (it == p.end() || it->second.size() < 2) return ns_now();
    uint64_t b = (uint64_t)it->second[1] << 32 | it->second[0]; double t; std::memcpy(&t, &b, 8); return t;
}
FN(h_NSDate_date)          { ret(c, new_date(ns_now())); }
FN(h_NSDate_sinceNow)      { ret(c, new_date(ns_now() + argd(c, 2))); }                 // +dateWithTimeIntervalSinceNow:(NSTimeInterval) in r2:r3
FN(h_NSDate_refNow)        { retd(c, ns_now()); }                                       // +timeIntervalSinceReferenceDate
FN(h_NSDate_ref)           { retd(c, date_of(c->r[0])); }                              // -timeIntervalSinceReferenceDate
FN(h_NSDate_intervalNow)   { retd(c, date_of(c->r[0]) - ns_now()); }                   // -timeIntervalSinceNow
FN(h_NSDate_intervalSince) { retd(c, date_of(c->r[0]) - date_of(c->r[2])); }           // -timeIntervalSinceDate:
FN(h_NSRunLoop_current)    { static uint32_t rl = 0; if (!rl) rl = new_obj("NSRunLoop"); ret(c, rl); }
FN(h_NSRunLoop_runMode)    { ret(c, 1); }   // -runMode:beforeDate: returns at once, like CFRunLoopRunInMode here (nested slices deliver nothing; see above)

// ---------------------------------------------------------------- MediaPlayer (cutscenes)
// -play hands the movie to video_player.cpp (FFmpeg decode, drawn over the game, soundtrack through OpenAL), which posts
// MPMoviePlayerPlaybackDidFinishNotification through movie_post_finished() when the movie ends, is skipped, or is stopped. Without
// FFmpeg (or if the file cannot be opened) the movie completes at once, as before. movieControlMode: 0 Default, 1 VolumeOnly, 2 Hidden;
// with Hidden there was no way to skip on the device, so skipping is offered only for the other modes (or always, with --skip-movies).
bool movie_start(uint32_t player, const std::string& guestPath, bool skippable);
bool movie_active(); void movie_stop(uint32_t player);
bool g_skipAnyMovie = false;
std::vector<std::pair<int, std::string>> g_evals;            // runner --eval FIRING:statement                                // runner --skip-movies: every cutscene can be skipped
void audio_interruption(Cpu* c, bool begin);                // coreaudio_backend.cpp
void movie_post_finished(uint32_t player) {
    g_pending.push_back([player](Cpu* cc) { audio_interruption(cc, false); deliver(cc, "MPMoviePlayerPlaybackDidFinishNotification", player); });
}
FN(h_MP_init) { if (HostObj* o = obj_of(c->r[0])) o->str = str_of(c->r[2]); }
FN(h_MP_setControlMode) { props(c->r[0])["controlMode"] = {c->r[2]}; }
FN(h_MP_controlMode) { auto& p = props(c->r[0]); auto it = p.find("controlMode"); ret(c, it != p.end() && !it->second.empty() ? it->second[0] : 0); }
FN(h_MP_play) {
    HostObj* o = obj_of(c->r[0]); uint32_t self = c->r[0]; std::string url = o ? o->str : std::string();
    auto& p = props(self); auto it = p.find("controlMode"); uint32_t mode = it != p.end() && !it->second.empty() ? it->second[0] : 0;
    if (movie_start(self, url, g_skipAnyMovie || mode != 2)) { g_pending.push_back([](Cpu* cc) { audio_interruption(cc, true); }); return; }
    std::fprintf(stderr, "[media] cutscene '%s' skipped (could not be played)\n", url.c_str());
    movie_post_finished(self);
}
FN(h_MP_stop) { movie_stop(c->r[0]); }

// Some framework constants are variables holding an NSString*; the game reads the pointer out of the symbol.
static void init_string_const(const char* sym, const char* text) {
    auto it = g_img->importAddr.find(sym); if (it != g_img->importAddr.end()) wr32(it->second, nsstr(text));
}

void register_uikit() {
    add_super("NSMutableArray", "NSArray"); add_super("NSArray", "NSObject"); add_super("NSValue", "NSObject");
    add_super("CAAnimation", "NSObject"); add_super("CAKeyframeAnimation", "CAAnimation"); add_super("CABasicAnimation", "CAAnimation");
    add_super("UIImage", "NSObject"); add_super("CATransaction", "NSObject");

    // Foundation
    inst_method("NSString", "initWithString:", h_NSString_initWithString); cls_method("NSString", "stringWithString:", h_NSString_stringWithString);
    cls_method("NSString", "stringWithFormat:", h_NSString_stringWithFormat); inst_method("NSString", "initWithFormat:", h_NSString_initWithFormat);
    inst_method("NSString", "stringByAppendingString:", h_NSString_append); inst_method("NSString", "stringByAppendingPathComponent:", h_NSString_appendPath);
    inst_method("NSString", "hasPrefix:", h_NSString_hasPrefix); inst_method("NSString", "hasSuffix:", h_NSString_hasSuffix);
    inst_method("NSString", "stringByStandardizingPath", h_NSString_stdPath); inst_method("NSString", "stringByExpandingTildeInPath", h_NSString_stdPath);
    inst_method("NSString", "lastPathComponent", h_NSString_lastComp); inst_method("NSString", "stringByDeletingLastPathComponent", h_NSString_delLast);
    inst_method("NSString", "pathExtension", h_NSString_pathExt); inst_method("NSString", "stringByDeletingPathExtension", h_NSString_delExt);
    inst_method("NSString", "stringByAppendingPathExtension:", h_NSString_appendExt);
    add_super("NSDictionary", "NSObject"); add_super("NSMutableDictionary", "NSDictionary");
    cls_method("NSDictionary", "dictionary", h_NSDict_new); cls_method("NSDictionary", "dictionaryWithObjectsAndKeys:", h_NSDict_withObjectsAndKeys);
    cls_method("NSDictionary", "dictionaryWithObject:forKey:", h_NSDict_withObjectForKey);
    inst_method("NSDictionary", "objectForKey:", h_NSDict_objectForKey); inst_method("NSDictionary", "valueForKey:", h_NSDict_objectForKey);
    inst_method("NSDictionary", "count", h_NSDict_count); inst_method("NSDictionary", "allKeys", h_NSDict_allKeys); inst_method("NSDictionary", "allValues", h_NSDict_allValues);
    inst_method("NSDictionary", "countByEnumeratingWithState:objects:count:", h_NSDict_fastEnum);
    inst_method("NSMutableDictionary", "setObject:forKey:", h_NSDict_setObjectForKey); inst_method("NSMutableDictionary", "removeObjectForKey:", h_NSDict_removeObjectForKey);
    inst_method("NSMutableDictionary", "initWithCapacity:", h_noop);
    inst_method("NSString", "initWithUTF8String:", h_NSString_initUTF8); inst_method("NSString", "initWithCharacters:length:", h_NSString_initChars);
    cls_method("NSString", "stringWithCString:length:", h_NSString_withCStringLen); cls_method("NSString", "stringWithFileSystemRepresentation:length:", h_NSString_withCStringLen);
    cls_method("NSString", "stringWithCharacters:length:", h_NSString_withChars); cls_method("NSString", "stringWithCapacity:", h_NSString_withCapacity);
    inst_method("NSMutableString", "appendString:", h_NSString_appendString); inst_method("NSString", "characterAtIndex:", h_NSString_charAt);
    inst_method("NSString", "compare:", h_NSString_compare); inst_method("NSString", "substringFromIndex:", h_NSString_substrFrom);
    inst_method("NSString", "substringToIndex:", h_NSString_substrTo); inst_method("NSString", "pathComponents", h_NSString_pathComponents);
    add_super("NSData", "NSObject"); add_super("NSMutableData", "NSData");
    inst_method("NSString", "dataUsingEncoding:", h_NSString_dataUsingEncoding); inst_method("NSData", "length", h_NSData_length);
    inst_method("NSData", "bytes", h_NSData_bytes); inst_method("NSMutableData", "appendData:", h_NSData_appendData);
    inst_method("NSMutableArray", "replaceObjectAtIndex:withObject:", h_NSMArray_replace);
    inst_method("NSObject", "copy", h_copy);
    cls_method("NSArray", "arrayWithObjects:", h_NSArray_arrayWithObjects); cls_method("NSArray", "array", h_NSArray_array);
    inst_method("NSArray", "count", h_NSArray_count); inst_method("NSArray", "objectAtIndex:", h_NSArray_objectAtIndex);
    inst_method("NSArray", "lastObject", h_NSArray_lastObject); inst_method("NSArray", "countByEnumeratingWithState:objects:count:", h_NSArray_fastEnum); inst_method("NSMutableArray", "addObject:", h_NSArray_addObject);
    inst_method("NSMutableArray", "initWithCapacity:", h_noop); inst_method("NSMutableArray", "insertObject:atIndex:", h_NSArray_insert);
    inst_method("NSMutableArray", "removeObjectAtIndex:", h_NSArray_removeAt); inst_method("NSMutableArray", "removeAllObjects", h_NSArray_removeAll);
    cls_method("NSBundle", "mainBundle", h_NSBundle_main); inst_method("NSBundle", "bundlePath", h_NSBundle_path);
    inst_method("NSBundle", "resourcePath", h_NSBundle_path); inst_method("NSBundle", "pathForResource:ofType:", h_NSBundle_pathForResource);
    inst_method("NSBundle", "pathForResource:ofType:inDirectory:", h_NSBundle_pathInDir);
    cls_method("NSURL", "fileURLWithPath:", h_NSURL_fileURL); cls_method("NSURL", "URLWithString:", h_NSURL_fileURL);
    inst_method("NSURL", "path", h_NSURL_path); inst_method("NSURL", "absoluteString", h_NSURL_abs);
    cls_method("NSValue", "valueWithCATransform3D:", h_NSValue_CATransform3D);
    reg("_NSSearchPathForDirectoriesInDomains", h_NSSearchPath);

    // UIKit
    inst_method("UIView", "initWithFrame:", h_UIView_initWithFrame);
    struct_getter("UIView", "frame", "frame", 4); inst_method("UIView", "bounds", [](Cpu* c) {                                             // bounds = (0, 0, w, h) unless explicitly set (origin is not the frame origin)
        auto& p = props(c->r[1]); auto b = p.find("bounds"); uint32_t out = c->r[0];
        if (b != p.end() && b->second.size() >= 4) { for (int i = 0; i < 4; i++) wr32(out + 4 * (uint32_t)i, b->second[(size_t)i]); return; }
        auto f = p.find("frame"); wr32(out, 0); wr32(out + 4, 0);
        wr32(out + 8, f != p.end() && f->second.size() >= 4 ? f->second[2] : 0); wr32(out + 12, f != p.end() && f->second.size() >= 4 ? f->second[3] : 0); });
    identity_getter("UIView", "transform", "transform", 6); identity_getter("CALayer", "transform", "transform", 16); identity_getter("CALayer", "sublayerTransform", "sublayerTransform", 16); struct_getter("UIView", "center", "center", 2);
    cls_method("UIImage", "imageWithContentsOfFile:", h_UIImage_fromFile); inst_method("UIImage", "CGImage", h_UIImage_CGImage);
    inst_method("UIImage", "size", h_UIImage_size);
    reg("_CGImageRetain", h_CGImageRetain); reg("_CGImageRelease", h_CGImageRelease);
    reg("_CGImageGetWidth", h_CGImageGetWidth); reg("_CGImageGetHeight", h_CGImageGetHeight);

    // CoreAnimation (state only)
    cls_method("CALayer", "layer", h_CALayer_layer); inst_method("CALayer", "addSublayer:", h_CALayer_addSublayer);
    inst_method("CALayer", "insertSublayer:atIndex:", h_CALayer_insertAtIndex); inst_method("CALayer", "insertSublayer:above:", h_CALayer_insertAbove);
    inst_method("CALayer", "insertSublayer:below:", h_CALayer_insertBelow); inst_method("CALayer", "removeFromSuperlayer", h_CALayer_removeFromSuperlayer);
    inst_method("CALayer", "sublayers", h_CALayer_sublayers); inst_method("CALayer", "superlayer", h_CALayer_superlayer);
    struct_getter("CALayer", "frame", "frame", 4); struct_getter("CALayer", "bounds", "bounds", 4);
    struct_getter("CALayer", "position", "position", 2); struct_getter("CALayer", "anchorPoint", "anchorPoint", 2);
    cls_method("CATransaction", "begin", h_noop); cls_method("CATransaction", "commit", h_noop);
    cls_method("CATransaction", "setValue:forKey:", h_noop); cls_method("CATransaction", "setDisableActions:", h_noop);
    cls_method("CAAnimation", "animation", h_CAAnim_new); cls_method("CAAnimation", "animationWithKeyPath:", h_CAAnim_newKeyPath);
    inst_method("CALayer", "addAnimation:forKey:", h_CALayer_addAnimation); inst_method("CALayer", "removeAnimationForKey:", h_CALayer_removeAnimation);
    inst_method("CALayer", "removeAllAnimations", h_CALayer_removeAll); inst_method("CALayer", "presentationLayer", h_CALayer_presentation);
    cls_method("UIView", "areAnimationsEnabled", h_one);
    reg("_CATransform3DMakeRotation", h_CATransform3DMakeRotation);
    reg("_CATransform3DRotate", h_CATransform3DRotate); reg("_CATransform3DScale", h_CATransform3DScale);
    reg("_CGAffineTransformMakeRotation", h_CGAffineMakeRotation); reg("_CGAffineTransformMakeScale", h_CGAffineMakeScale);
    reg("_CGAffineTransformRotate", h_CGAffineRotate); reg("_CGAffineTransformTranslate", h_CGAffineTranslate);
    reg("_CGColorSpaceCreateDeviceGray", h_CGColorSpaceCreate); reg("_CGColorSpaceRelease", h_noop);
    add_super("CGColorSpace", "NSObject"); add_super("CGContext", "NSObject");
    reg("_UIGraphicsGetCurrentContext", h_UIGraphicsGetCurrentContext);
    init_float_const("_CATransform3DIdentity", {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1});      // data symbols the game reads directly
    init_float_const("_CGAffineTransformIdentity", {1, 0, 0, 1, 0, 0});

    // View hierarchy
    inst_method("UIView", "addSubview:", h_UIView_addSubview); inst_method("UIView", "insertSubview:atIndex:", h_UIView_insertSubviewAt);
    inst_method("UIView", "removeFromSuperview", h_UIView_removeFromSuperview); inst_method("UIView", "superview", h_UIView_superview);
    inst_method("UIView", "subviews", h_UIView_subviews); inst_method("UIView", "window", h_UIView_window); inst_method("UIView", "layer", h_UIView_layer);
    for (const char* sel : {"setNeedsDisplay", "layoutSubviews"}) inst_method("UIView", sel, h_noop);
    inst_method("UIView", "bringSubviewToFront:", h_UIView_bringToFront); inst_method("UIView", "sendSubviewToBack:", h_UIView_sendToBack);
    inst_method("UIView", "setNeedsLayout", h_UIView_setNeedsLayout); inst_method("UIView", "layoutIfNeeded", h_UIView_layoutIfNeeded);
    for (const char* sel : {"makeKeyWindow", "becomeKeyWindow"}) inst_method("UIWindow", sel, h_noop);
    inst_method("UIWindow", "makeKeyAndVisible", h_UIWindow_makeKeyAndVisible);

    // UIColor / UIFont / text measurement
    add_super("UIColor", "NSObject"); add_super("UIFont", "NSObject");
    for (auto& e : std::initializer_list<std::pair<const char*, void (*)(Cpu*)>>{{"blackColor", h_color_black}, {"whiteColor", h_color_white}, {"clearColor", h_color_clear},
            {"grayColor", h_color_gray}, {"redColor", h_color_red}, {"greenColor", h_color_green}, {"magentaColor", h_color_magenta}, {"darkTextColor", h_color_darkText}})
        cls_method("UIColor", e.first, e.second);
    cls_method("UIColor", "colorWithRed:green:blue:alpha:", h_color_rgba); cls_method("UIColor", "colorWithWhite:alpha:", h_color_white_alpha);
    cls_method("UIFont", "fontWithName:size:", h_font_named); cls_method("UIFont", "systemFontOfSize:", h_font_system); cls_method("UIFont", "boldSystemFontOfSize:", h_font_bold);
    cls_method("UIFont", "labelFontSize", h_font_labelSize); inst_method("UIFont", "fontWithSize:", h_font_withSize);
    inst_method("UIFont", "pointSize", h_font_pointSize); inst_method("UIFont", "fontName", h_font_name);
    inst_method("NSString", "sizeWithFont:", h_str_sizeWithFont); inst_method("NSString", "sizeWithFont:constrainedToSize:lineBreakMode:", h_str_sizeWithFontConstrained);

    // UIView animation blocks (instant), NSNumber
    add_super("NSNumber", "NSObject");
    cls_method("UIView", "beginAnimations:context:", h_UIView_beginAnimations); cls_method("UIView", "commitAnimations", h_UIView_commitAnimations);
    cls_method("UIView", "setAnimationDelegate:", h_UIView_setAnimationDelegate); cls_method("UIView", "setAnimationDidStopSelector:", h_UIView_setAnimationDidStopSelector);
    for (const char* sel : {"setAnimationDuration:", "setAnimationDelay:", "setAnimationCurve:", "setAnimationWillStartSelector:", "setAnimationBeginsFromCurrentState:",
                            "setAnimationRepeatCount:", "setAnimationRepeatAutoreverses:", "setAnimationsEnabled:", "setAnimationTransition:forView:cache:"})
        cls_method("UIView", sel, h_noop);
    inst_method("NSNumber", "boolValue", h_NSNumber_boolValue); inst_method("NSNumber", "intValue", h_NSNumber_intValue); inst_method("NSNumber", "integerValue", h_NSNumber_intValue);
    inst_method("NSNumber", "floatValue", h_NSNumber_floatValue); inst_method("NSNumber", "doubleValue", h_NSNumber_doubleValue);
    cls_method("NSNumber", "numberWithInt:", h_NSNumber_withInt); cls_method("NSNumber", "numberWithBool:", h_NSNumber_withBool); cls_method("NSNumber", "numberWithFloat:", h_NSNumber_withFloat);

    // UIAccelerometer: configured but never delivers samples (a device lying still); a windowed build can feed it later.
    add_super("UIAccelerometer", "NSObject");
    cls_method("UIAccelerometer", "sharedAccelerometer", [](Cpu* c) { static uint32_t a = 0; if (!a) a = new_obj("UIAccelerometer"); ret(c, a); });
    inst_method("UIAccelerometer", "setUpdateInterval:", h_noop); inst_method("UIAccelerometer", "setDelegate:", [](Cpu* c) { props(c->r[0])["delegate"] = {c->r[2]}; });
    register_input();
    reg("_NSLog", h_NSLog); reg("_NSTemporaryDirectory", h_NSTemporaryDirectory);
    add_super("NSTimer", "NSObject");
    cls_method("NSTimer", "scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:", h_NSTimer_scheduled);
    inst_method("NSTimer", "invalidate", h_NSTimer_invalidate); inst_method("NSTimer", "isValid", h_NSTimer_isValid); inst_method("NSTimer", "userInfo", h_NSTimer_userInfo);
    add_super("UIAlertView", "UIView");
    // UIAlertView: ui_controls.cpp (native dialog when interactive)

    // Notifications, media player stub, framework string constants
    add_super("NSNotificationCenter", "NSObject"); add_super("NSNotification", "NSObject"); add_super("MPMoviePlayerController", "NSObject");
    add_super("NSDate", "NSObject"); add_super("NSRunLoop", "NSObject");
    cls_method("NSDate", "date", h_NSDate_date); cls_method("NSDate", "dateWithTimeIntervalSinceNow:", h_NSDate_sinceNow);
    cls_method("NSDate", "timeIntervalSinceReferenceDate", h_NSDate_refNow); inst_method("NSDate", "timeIntervalSinceReferenceDate", h_NSDate_ref);
    inst_method("NSDate", "timeIntervalSinceNow", h_NSDate_intervalNow); inst_method("NSDate", "timeIntervalSinceDate:", h_NSDate_intervalSince);
    cls_method("NSRunLoop", "currentRunLoop", h_NSRunLoop_current); cls_method("NSRunLoop", "mainRunLoop", h_NSRunLoop_current);
    inst_method("NSRunLoop", "runMode:beforeDate:", h_NSRunLoop_runMode);
    cls_method("NSNotificationCenter", "defaultCenter", h_NSNC_default);
    inst_method("NSNotificationCenter", "addObserver:selector:name:object:", h_NSNC_add);
    inst_method("NSNotificationCenter", "removeObserver:", h_NSNC_remove);
    inst_method("NSNotificationCenter", "removeObserver:name:object:", h_NSNC_removeNamed);
    inst_method("NSNotificationCenter", "postNotificationName:object:", h_NSNC_post);
    inst_method("NSNotification", "name", h_NSNote_name); inst_method("NSNotification", "object", h_NSNote_object);
    inst_method("MPMoviePlayerController", "initWithContentURL:", h_MP_init); inst_method("MPMoviePlayerController", "play", h_MP_play);
    inst_method("MPMoviePlayerController", "setMovieControlMode:", h_MP_setControlMode); inst_method("MPMoviePlayerController", "movieControlMode", h_MP_controlMode);
    inst_method("MPMoviePlayerController", "stop", h_MP_stop);
    for (const char* sel : {"setScalingMode:", "setBackgroundColor:", "pause"}) inst_method("MPMoviePlayerController", sel, h_noop);
    init_string_const("_MPMoviePlayerPlaybackDidFinishNotification", "MPMoviePlayerPlaybackDidFinishNotification");
    init_string_const("_NSDefaultRunLoopMode", "kCFRunLoopDefaultMode");

    // C-level audio/runloop/misc
    for (const char* n : {"_AudioSessionSetProperty", "_AudioSessionGetProperty", "_AudioSessionSetActive", "_AudioSessionAddPropertyListener"})
        reg(n, h_ret0);
    reg("_CFRunLoopRunInMode", h_CFRunLoopRunInMode); reg("_gcvt", h_gcvt);
}
}
