// Minimal Objective-C runtime + CoreFoundation shim (host side).
//
// Host-implemented objects are 16-byte guest blocks {isa, id}; `id` indexes a host table. External class
// objects are the fake blocks the loader created for _OBJC_CLASS_$_X. objc_msgSend dispatches on
// (class name, selector) through a table of host methods, walking a small superclass map.
#include "objc_internal.h"
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <functional>
#include <set>
#include <unordered_map>

using namespace megrt;

namespace hle {
bool g_continueOnMissing = false;
void (*g_summaryHook)() = nullptr;
static void summary_hook() { if (g_summaryHook) g_summaryHook(); }

static std::vector<HostObj> g_objs;
static std::map<uint32_t, uint32_t> g_objByAddr;                // guest block -> index
static std::map<uint32_t, std::string> g_classByAddr;           // fake class object -> name
static std::map<std::string, std::string> g_super = {
    {"NSMutableString", "NSString"}, {"NSString", "NSObject"}, {"NSAutoreleasePool", "NSObject"}, {"UIDevice", "NSObject"},
    {"NSURL", "NSObject"}, {"NSBundle", "NSObject"}, {"CFBundle", "NSObject"}, {"CFURL", "NSObject"}, {"CFString", "NSString"},
    // UIKit / CoreAnimation hierarchy (host side). Game classes derive from these.
    {"UIResponder", "NSObject"}, {"UIView", "UIResponder"}, {"UIViewController", "UIResponder"}, {"UIApplication", "UIResponder"},
    {"UIWindow", "UIView"}, {"UIControl", "UIView"}, {"UISlider", "UIControl"}, {"UIButton", "UIControl"}, {"UILabel", "UIView"},
    {"UITableViewCell", "UIView"}, {"UITableView", "UIView"}, {"UITextField", "UIControl"}, {"UINavigationController", "UIViewController"},
    {"CALayer", "NSObject"}, {"CAEAGLLayer", "CALayer"}};

uint32_t class_addr(const std::string& name) {
    uint32_t a = import_address(*g_img, "_OBJC_CLASS_$_" + name);
    g_classByAddr[a] = name; return a;
}
// Host objects live on the guest heap (1.25 GB), not in the 2 MB import-data area: they are created for every string a conversation
// shows and are not freed (the runner keeps unretained references to some of them), so a long session used to exhaust that area
// ("import data area exhausted", user crash report 2026-11-13). MEG_OBJ_STATS=1 prints counts per class at exit.
std::map<std::string, uint64_t> g_objStats;
uint32_t new_obj(const std::string& cls, const std::string& str) {
    uint32_t b = gmalloc(16);
    if (!b) { std::fprintf(stderr, "FATAL: guest heap exhausted creating a %s (%zu host objects exist)\n", cls.c_str(), g_objs.size()); std::abort(); }
    std::memset(P(b), 0, 16); g_objStats[cls]++;
    wr32(b, class_addr(cls)); wr32(b + 4, (uint32_t)g_objs.size());
    g_objByAddr[b] = (uint32_t)g_objs.size(); HostObj o; o.cls = cls; o.str = str; g_objs.push_back(o); return b;
}
void print_obj_stats() {
    std::vector<std::pair<uint64_t, std::string>> v; uint64_t total = 0; for (auto& kv : g_objStats) { v.push_back({kv.second, kv.first}); total += kv.second; }
    std::sort(v.rbegin(), v.rend()); uint32_t gdata_used(); std::fprintf(stderr, "host objects created: %llu, still alive: %zu; import data used: %u bytes\n", (unsigned long long)total, g_objByAddr.size(), gdata_used());
    for (size_t i = 0; i < v.size() && i < 12; i++) std::fprintf(stderr, "  %10llu  %s\n", (unsigned long long)v[i].first, v[i].second.c_str());
}
HostObj* obj_of(uint32_t p) { auto i = g_objByAddr.find(p); return i == g_objByAddr.end() ? nullptr : &g_objs[i->second]; }

// A CFString argument may be a host string object or a compile-time constant CFString {isa, flags, cstr, len}.
std::string str_of(uint32_t p) {
    if (!p) return "";
    if (HostObj* o = obj_of(p)) return o->str;
    auto it = g_img->importAddr.find("___CFConstantStringClassReference");
    if (it != g_img->importAddr.end() && rd32(p) == it->second) return cstr(rd32(p + 8));
    return "";
}


void add_super(const std::string& cls, const std::string& sup) { g_super[cls] = sup; }
static std::unordered_map<uint32_t, Props> g_props;
Props& props(uint32_t obj) { return g_props[obj]; }
// Free a host object the runner itself owns the last reference to (fired NSTimers). Its slot in g_objs stays (indices are stable) but
// is emptied; the 16-byte guest header goes back to the heap.
void free_host_obj(uint32_t addr) {
    auto i = g_objByAddr.find(addr); if (i == g_objByAddr.end()) return;
    HostObj& o = g_objs[i->second]; o.cls = "<freed>"; std::string().swap(o.str); std::vector<uint32_t>().swap(o.items); std::vector<uint8_t>().swap(o.bytes);
    g_objByAddr.erase(i); g_props.erase(addr); gfree(addr);
}
bool is_uikit_class(const std::string& cls) {
    for (std::string k = cls; !k.empty();) {
        if (k == "UIResponder" || k == "CALayer" || k == "CAAnimation" || k == "UIImage") return true;
        auto s = g_super.find(k); if (s == g_super.end()) return false; k = s->second;
    }
    return false;
}
std::string objc_description(uint32_t o) {
    if (!o) return "(null)";
    std::string t = str_of(o); if (!t.empty()) return t;
    if (HostObj* h = obj_of(o)) return "<" + h->cls + ": 0x" + [&] { char b[16]; std::snprintf(b, sizeof b, "%x", o); return std::string(b); }() + ">";
    return "<object 0x" + [&] { char b[16]; std::snprintf(b, sizeof b, "%x", o); return std::string(b); }() + ">";
}

// ---- game-defined (local) classes --------------------------------------------------------------
// ObjC 2.0 32-bit layouts: class_t{isa,super,cache,vtable,data}, class_ro_t{flags,instStart,instSize,ivarLayout,name,
// baseMethods,protocols,ivars,...}, method_list_t{entsize,count,{name,types,imp}...}, ivar_list_t{entsize,count,{offsetPtr,name,...}}.
struct LClass {
    uint32_t addr = 0, super = 0, meta = 0, ro = 0, instStart = 0, instSize = 0; bool isMeta = false; std::string name;
    std::unordered_map<std::string, uint32_t> methods;     // selector -> guest IMP
    std::map<std::string, uint32_t> ivars;                 // ivar name -> byte offset
};
static std::unordered_map<uint32_t, LClass> g_local;       // class AND metaclass address -> info
static std::map<std::string, uint32_t> g_localByName;
static std::map<uint32_t, std::string> g_hostMeta;         // fake external metaclass block -> class name
static std::unordered_map<std::string, std::unordered_map<std::string, uint32_t>> g_catInst, g_catCls;   // categories on host classes
bool g_traceObjc = false;

static void build_local(uint32_t addr, bool meta) {
    LClass lc; lc.addr = addr; lc.isMeta = meta; lc.super = rd32(addr + 4); lc.meta = rd32(addr);
    lc.ro = rd32(addr + 16) & ~3u; lc.instStart = rd32(lc.ro + 4); lc.instSize = rd32(lc.ro + 8); lc.name = cstr(rd32(lc.ro + 16));
    if (uint32_t ml = rd32(lc.ro + 20)) {
        uint32_t n = rd32(ml + 4), es = rd32(ml) & ~3u; if (!es) es = 12;
        for (uint32_t i = 0; i < n; i++) { uint32_t e = ml + 8 + es * i; lc.methods[cstr(rd32(e))] = rd32(e + 8); }
    }
    if (!meta) if (uint32_t iv = rd32(lc.ro + 28)) {
        uint32_t n = rd32(iv + 4), es = rd32(iv) & ~3u; if (!es) es = 20;
        for (uint32_t i = 0; i < n; i++) { uint32_t e = iv + 8 + es * i; if (uint32_t op = rd32(e)) lc.ivars[cstr(rd32(e + 4))] = rd32(op); }
    }
    if (!meta) g_localByName[lc.name] = addr;
    g_local[addr] = std::move(lc);
}
static void load_local_classes() {
    Macho& m = g_img->m;
    for (auto& kv : g_img->importAddr) if (kv.first.rfind("_OBJC_METACLASS_$_", 0) == 0) g_hostMeta[kv.second] = kv.first.substr(18);
    if (auto* cl = m.sectNamed("__objc_classlist"))
        for (uint32_t i = 0; i < cl->size / 4; i++) { uint32_t ca = rd32(cl->addr + 4 * i); build_local(ca, false); build_local(rd32(ca), true); }
    if (auto* cat = m.sectNamed("__objc_catlist"))
        for (uint32_t i = 0; i < cat->size / 4; i++) {
            uint32_t ct = rd32(cat->addr + 4 * i), cls = rd32(ct + 4);
            auto load = [&](uint32_t ml, std::unordered_map<std::string, uint32_t>& out) {
                if (!ml) return; uint32_t n = rd32(ml + 4), es = rd32(ml) & ~3u; if (!es) es = 12;
                for (uint32_t k = 0; k < n; k++) { uint32_t e = ml + 8 + es * k; out[cstr(rd32(e))] = rd32(e + 8); }
            };
            auto lit = g_local.find(cls);
            if (lit != g_local.end()) { load(rd32(ct + 8), lit->second.methods); load(rd32(ct + 12), g_local[lit->second.meta].methods); }
            else if (auto h = g_classByAddr.find(cls); h != g_classByAddr.end()) { load(rd32(ct + 8), g_catInst[h->second]); load(rd32(ct + 12), g_catCls[h->second]); }
        }
    std::fprintf(stderr, "objc: %zu game-defined classes, %zu host class objects bound\n", g_localByName.size(), g_classByAddr.size());
}

// ---- refcounting / autorelease for guest-allocated instances ---------------------------------------
static std::unordered_map<uint32_t, int> g_rc;
static std::vector<uint32_t> g_poolStack;                       // NSAutoreleasePool objects, innermost last
static std::map<uint32_t, std::vector<uint32_t>> g_poolItems;

// ---- method table ----------------------------------------------------------------------------
static std::map<std::string, Method>& M() { static std::map<std::string, Method> m; return m; }
void dump_host_methods(const char* path) { if (FILE* f = std::fopen(path, "w")) { for (auto& kv : M()) std::fprintf(f, "%s\n", kv.first.c_str()); std::fclose(f); } }
void cls_method(const char* cls, const char* sel, Method f) { M()[std::string("+") + cls + " " + sel] = std::move(f); }
void inst_method(const char* cls, const char* sel, Method f) { M()[std::string("-") + cls + " " + sel] = std::move(f); }

const std::string& sel_name(uint32_t p) {
    static std::unordered_map<uint32_t, std::string> cache; auto it = cache.find(p);
    if (it == cache.end()) it = cache.emplace(p, cstr(p)).first; return it->second;
}
uint32_t sel_addr(const std::string& s) {
    static std::map<std::string, uint32_t> m; auto it = m.find(s);
    if (it == m.end()) { uint32_t p = gdata((uint32_t)s.size() + 1); std::memcpy(P(p), s.c_str(), s.size() + 1); it = m.emplace(s, p).first; }
    return it->second;
}
[[noreturn]] static void objc_fatal(const char* what) { std::fprintf(stderr, "%s\n", what); summary_hook(); std::fflush(nullptr); std::_Exit(2); }

struct Target { uint32_t imp = 0; std::string hostCls; };
// Walk a class (or metaclass) chain through game-defined classes until a method is found or a host class is reached.
static Target lookup(uint32_t start, bool meta, const std::string& sel) {
    for (uint32_t k = start; k;) {
        auto it = g_local.find(k);
        if (it == g_local.end()) {
            std::string n;
            if (meta) { if (auto m = g_hostMeta.find(k); m != g_hostMeta.end()) n = m->second; }
            else if (auto c = g_classByAddr.find(k); c != g_classByAddr.end()) n = c->second;
            return {0, n};
        }
        auto mi = it->second.methods.find(sel); if (mi != it->second.methods.end()) return {mi->second, ""};
        k = it->second.super;
    }
    return {};
}
static bool host_dispatch(Cpu* c, const std::string& cls, bool isClass, const std::string& sel) {
    for (std::string k = cls; !k.empty();) {
        auto& cats = isClass ? g_catCls : g_catInst;
        if (auto ci = cats.find(k); ci != cats.end()) if (auto mi = ci->second.find(sel); mi != ci->second.end()) { call_indirect(c, mi->second); return true; }
        auto it = M().find(std::string(isClass ? "+" : "-") + k + " " + sel);
        if (it != M().end()) { it->second(c); return true; }
        auto s = g_super.find(k); k = s == g_super.end() ? (k == "NSObject" ? "" : "NSObject") : s->second;
    }
    return false;
}

// Core dispatch. `start`/`meta` describe where lookup begins when the receiver is a game-defined object.
static void do_send(Cpu* c, uint32_t self, const std::string& sel, uint32_t superStart, bool superMeta) {
    if (!self) { c->r[0] = 0; c->r[1] = 0; return; }                 // messaging nil
    uint32_t start = 0; bool meta = false; std::string host; bool hostIsClass = false;
    if (superStart) { start = superStart; meta = superMeta; }
    else if (auto it = g_local.find(self); it != g_local.end()) { start = it->second.meta; meta = true; }                     // class method
    else if (auto h = g_classByAddr.find(self); h != g_classByAddr.end()) { host = h->second; hostIsClass = true; }
    else if (HostObj* o = obj_of(self)) host = o->cls;
    else { uint32_t isa = rd32(self);
        auto cf = g_img->importAddr.find("___CFConstantStringClassReference");
        if (g_local.count(isa)) start = isa;
        else if (cf != g_img->importAddr.end() && isa == cf->second) host = "NSString";      // an @"literal" in the binary is an NSString instance
        else {
        std::fprintf(stderr, "[objc] message %s sent to unrecognised object 0x%08x (isa 0x%08x)\n", sel.c_str(), self, isa);
        if (g_continueOnMissing) { c->r[0] = 0; return; } objc_fatal("unrecognised receiver"); } }
    if (start) {
        Target t = lookup(start, meta, sel);
        if (g_traceObjc) std::fprintf(stderr, "[objc] %c[%s %s] self=0x%x -> %s\n", meta ? '+' : '-', g_local.count(start) ? g_local[start].name.c_str() : "?", sel.c_str(), self, t.imp ? "guest imp" : "host");
        if (t.imp) { call_indirect(c, t.imp); return; }
        host = t.hostCls; hostIsClass = meta;
    } else if (g_traceObjc) std::fprintf(stderr, "[objc] %c[%s %s] self=0x%x -> host\n", hostIsClass ? '+' : '-', host.c_str(), sel.c_str(), self);
    if (host_dispatch(c, host, hostIsClass, sel)) return;
    if (!hostIsClass && is_uikit_class(host)) {                         // generic property bag for unmodelled UIKit/CoreAnimation properties
        size_t colons = std::count(sel.begin(), sel.end(), ':');
        if (sel.size() > 4 && sel.compare(0, 3, "set") == 0 && sel.back() == ':' && colons >= 1) {
            std::string key = sel.substr(3, sel.find(':') - 3); key[0] = (char)std::tolower((unsigned char)key[0]);
            std::vector<uint32_t> w = {c->r[2], c->r[3]}; for (int i = 0; i < 14; i++) w.push_back(rd32(c->r[13] + 4 * i));   // by-value structs spill to the stack
            props(self)[key] = w; return;                               // setters return void; r0 (self) is left untouched
        }
        if (colons == 0) { auto& p = props(self); auto it = p.find(sel);
            bool boolGetter = sel.size() > 2 && ((sel.compare(0, 2, "is") == 0 && std::isupper((unsigned char)sel[2])) || (sel.compare(0, 3, "has") == 0 && sel.size() > 3 && std::isupper((unsigned char)sel[3])));
            if (it == p.end() && sel.compare(0, 2, "is") == 0 && boolGetter) {          // -isHidden reads the value stored by -setHidden:
                std::string key = sel.substr(2); key[0] = (char)std::tolower((unsigned char)key[0]); it = p.find(key); }
            if (it != p.end()) { ret(c, it->second[0]); return; }
            if (boolGetter) { ret(c, 0); return; }                                     // an unset BOOL property is NO
            static std::set<std::string> warned; if (warned.insert(host + " " + sel).second)
                std::fprintf(stderr, "[uikit] getter -[%s %s] has no stored value -> nil\n", host.c_str(), sel.c_str());
            ret(c, 0); return; }
    }
    std::fprintf(stderr, "[objc] UNIMPLEMENTED %c[%s %s]  (self=0x%x r2=0x%x r3=0x%x)\n", hostIsClass ? '+' : '-', host.empty() ? "?" : host.c_str(), sel.c_str(), self, c->r[2], c->r[3]);
    if (g_continueOnMissing) { c->r[0] = 0; return; }
    objc_fatal("stopped: unimplemented host selector");
}
static void h_msgSend(Cpu* c) { do_send(c, c->r[0], sel_name(c->r[1]), 0, false); }
static void h_msgSend_stret(Cpu* c) { do_send(c, c->r[1], sel_name(c->r[2]), 0, false); }
static void super_send(Cpu* c, int sp_reg) {                              // objc_super{receiver, current class}; lookup starts at its superclass
    uint32_t sp = c->r[sp_reg], recv = rd32(sp), cur = rd32(sp + 4); c->r[sp_reg] = recv;
    auto it = g_local.find(cur); if (it == g_local.end()) objc_fatal("objc_msgSendSuper2 with a non-game class");
    do_send(c, recv, sel_name(c->r[sp_reg + 1]), it->second.super, it->second.isMeta);
}
static void h_msgSendSuper2(Cpu* c) { super_send(c, 0); }
static void h_msgSendSuper2_stret(Cpu* c) { super_send(c, 1); }

// helper for host code: send a message from inside an HLE function
uint32_t send(Cpu* c, uint32_t recv, const char* sel, uint32_t a2, uint32_t a3) {
    Cpu sub = *c; sub.r[0] = recv; sub.r[1] = sel_addr(sel); sub.r[2] = a2; sub.r[3] = a3; do_send(&sub, recv, sel, 0, false); return sub.r[0];
}
// Like send(), plus a 5th word (the 3rd argument after self/_cmd) passed on the stack, as the ARM ABI does: hitTest:withEvent: takes a CGPoint (r2,r3) and an event.
uint32_t send3(Cpu* c, uint32_t recv, const char* sel, uint32_t a2, uint32_t a3, uint32_t a4) {
    Cpu sub = *c; sub.r[0] = recv; sub.r[1] = sel_addr(sel); sub.r[2] = a2; sub.r[3] = a3; sub.r[13] -= 32; wr32(sub.r[13], a4);
    do_send(&sub, recv, sel, 0, false); return sub.r[0];
}
// Any number of arguments: the first two in r2/r3, the rest on the stack (ARM: e.g. -initWithFrame: takes a CGRect = 4 words).
uint32_t sendv(Cpu* c, uint32_t recv, const char* sel, const std::vector<uint32_t>& args) {
    Cpu sub = *c; sub.r[0] = recv; sub.r[1] = sel_addr(sel);
    sub.r[2] = args.size() > 0 ? args[0] : 0; sub.r[3] = args.size() > 1 ? args[1] : 0;
    sub.r[13] -= 64; for (size_t i = 2; i < args.size() && i < 18; i++) wr32(sub.r[13] + 4 * (uint32_t)(i - 2), args[i]);
    do_send(&sub, recv, sel, 0, false); return sub.r[0];
}
// The host (UIKit/Foundation) class an object behaves as: a host object's own class, or for an instance of a game class
// (e.g. BioSlider) the first host class up its superclass chain (UISlider).
std::string host_class_of(uint32_t obj) {
    if (HostObj* o = obj_of(obj)) return o->cls;
    if (!obj) return "";
    for (uint32_t k = rd32(obj), guard = 0; k && guard < 64; guard++) {
        auto it = g_local.find(k);
        if (it == g_local.end()) { auto cn = g_classByAddr.find(k); return cn != g_classByAddr.end() ? cn->second : std::string(); }
        k = it->second.super;
    }
    return "";
}
std::string host_superclass(const std::string& cls) { auto s = g_super.find(cls); return s == g_super.end() ? (cls == "NSObject" ? "" : "NSObject") : s->second; }
uint32_t game_class_named(const std::string& name) { auto it = g_localByName.find(name); return it == g_localByName.end() ? 0 : it->second; }
bool responds(uint32_t self, const std::string& sel) {
    uint32_t isa = g_local.count(self) ? 0 : rd32(self); if (!g_local.count(isa)) return false;
    return lookup(isa, false, sel).imp != 0;
}
// objc_setProperty(self, _cmd, offset, newValue, atomic, shouldCopy)
static void h_setProperty(Cpu* c) {
    uint32_t self = c->r[0], off = c->r[2], nv = c->r[3], copy = arg(c, 5), old = rd32(self + off);
    if (nv != old) {
        if (nv) nv = copy ? send(c, nv, "copy") : send(c, nv, "retain");
        wr32(self + off, nv); if (old) send(c, old, "release");
    }
}
static void h_enumMutation(Cpu*) { objc_fatal("objc_enumerationMutation: collection mutated while enumerating"); }

// ---- CoreFoundation (paths as plain strings) ---------------------------------------------------
static uint32_t g_mainBundle = 0;
static std::string join_path(std::string a, const std::string& b) {
    if (a.empty() || a.back() != '/') a += '/';
    return a + (b.size() && b[0] == '/' ? b.substr(1) : b);
}
static std::string parent_path(const std::string& p) {
    std::string s = p; while (s.size() > 1 && s.back() == '/') s.pop_back();
    size_t i = s.rfind('/'); if (i == std::string::npos) return "."; return i == 0 ? "/" : s.substr(0, i);
}
#define FN(n) static void n(Cpu* c)
FN(h_CFBundleGetMainBundle)  { if (!g_mainBundle) g_mainBundle = new_obj("CFBundle", "/app"); ret(c, g_mainBundle); }
FN(h_CFBundleCopyBundleURL)  { HostObj* b = obj_of(arg(c, 0)); ret(c, new_obj("CFURL", b ? b->str : "/app")); }
FN(h_CFURLAppend)            { HostObj* u = obj_of(arg(c, 1)); ret(c, new_obj("CFURL", join_path(u ? u->str : "", str_of(arg(c, 2))))); }
FN(h_CFURLDelete)            { HostObj* u = obj_of(arg(c, 1)); ret(c, new_obj("CFURL", parent_path(u ? u->str : "/"))); }
FN(h_CFURLCopyPath)          { HostObj* u = obj_of(arg(c, 0)); ret(c, new_obj("CFString", u ? u->str : "")); }
FN(h_CFStringMutableCopy)    { ret(c, new_obj("NSMutableString", str_of(arg(c, 2)))); }
FN(h_CFStringNormalize)      { }                                      // ASCII paths: nothing to normalise
FN(h_CFStringGetCString)     { std::string s = str_of(arg(c, 0)); uint32_t buf = arg(c, 1), n = arg(c, 2);
                               if (!buf || s.size() + 1 > n) { ret(c, 0); return; }
                               std::memcpy(P(buf), s.c_str(), s.size() + 1); ret(c, 1); }
FN(h_CFRetain)               { if (HostObj* o = obj_of(arg(c, 0))) o->rc++; ret(c, arg(c, 0)); }
FN(h_CFRelease)              { if (HostObj* o = obj_of(arg(c, 0))) o->rc--; }


// ---- UIApplication / nib bootstrap -------------------------------------------------------------------
// MainWindow.nib (NSMainNibFile) creates a TGBAppDelegate and a 320x480 UIWindow and wires:
//   UIApplication.delegate -> delegate, delegate.window -> window.   We reproduce exactly that.
static uint32_t g_app = 0, g_delegate = 0;
static uint32_t shared_app() { if (!g_app) g_app = new_obj("UIApplication"); return g_app; }
void set_outlet(Cpu* c, uint32_t obj, const std::string& name, uint32_t value) {
    std::string setter = "set" + std::string(1, (char)std::toupper((unsigned char)name[0])) + name.substr(1) + ":";
    if (responds(obj, setter)) { send(c, obj, setter.c_str(), value); return; }          // KVC tries the setter first...
    for (uint32_t k = rd32(obj); g_local.count(k); k = g_local[k].super)                   // ...then the ivar
        for (const std::string& n : {name, "_" + name}) { auto& iv = g_local[k].ivars; auto it = iv.find(n); if (it != iv.end()) { wr32(obj + it->second, value); return; } }
    objc_fatal(("nib outlet '" + name + "' not found on its object").c_str());
}
static void h_UIApplicationMain(Cpu* c) {
    std::fprintf(stderr, "UIApplicationMain: instantiating MainWindow.nib (TGBAppDelegate + UIWindow)\n");
    uint32_t app = shared_app(), win = new_obj("UIWindow");
    auto it = g_localByName.find("TGBAppDelegate"); if (it == g_localByName.end()) objc_fatal("TGBAppDelegate not found");
    g_delegate = send(c, send(c, it->second, "alloc"), "init");
    set_outlet(c, g_delegate, "window", win);
    std::fprintf(stderr, "UIApplicationMain: delegate=0x%08x window=0x%08x -> applicationDidFinishLaunching:\n", g_delegate, win);
    send(c, g_delegate, "applicationDidFinishLaunching:", app);
    run_loop_pending(c);                                       // deliver anything the launch code queued (e.g. "movie finished")
    run_timers(c, g_maxTimerFirings);                          // then run the frame timer(s)
    if (g_dumpLayers) dump_layer_trees();
    std::fprintf(stderr, "UIApplicationMain: applicationDidFinishLaunching: returned (run loop not implemented yet)\n");
    summary_hook(); std::fflush(nullptr); std::_Exit(0);
}

void register_objc() {
    for (auto& kv : g_img->classObj) g_classByAddr[kv.second] = kv.first;      // classes bound by the loader
    load_local_classes();
    g_objDesc = objc_description;                                             // %@ in printf-style formats
    reg("_objc_msgSend", h_msgSend); reg("_objc_msgSend_stret", h_msgSend_stret);
    reg("_objc_msgSendSuper2", h_msgSendSuper2); reg("_objc_msgSendSuper2_stret", h_msgSendSuper2_stret);
    reg("_objc_setProperty", h_setProperty); reg("_objc_enumerationMutation", h_enumMutation);
    reg("_UIApplicationMain", h_UIApplicationMain);
    reg("_CFBundleGetMainBundle", h_CFBundleGetMainBundle); reg("_CFBundleCopyBundleURL", h_CFBundleCopyBundleURL);
    reg("_CFURLCreateCopyAppendingPathComponent", h_CFURLAppend); reg("_CFURLCreateCopyDeletingLastPathComponent", h_CFURLDelete);
    reg("_CFURLCopyFileSystemPath", h_CFURLCopyPath); reg("_CFStringCreateMutableCopy", h_CFStringMutableCopy);
    reg("_CFStringNormalize", h_CFStringNormalize); reg("_CFStringGetCString", h_CFStringGetCString);
    reg("_CFRetain", h_CFRetain); reg("_CFRelease", h_CFRelease);

    // ---- NSObject: works for host objects and for instances of game-defined classes ----
    cls_method("NSObject", "alloc", [](Cpu* c) {
        if (auto it = g_local.find(c->r[0]); it != g_local.end()) {                       // game-defined class: allocate per its compiled layout
            uint32_t sz = std::max<uint32_t>(it->second.instSize, 8), p = gmalloc(sz); std::memset(P(p), 0, sz);
            wr32(p, it->second.addr); g_rc[p] = 1; ret(c, p); return;
        }
        auto it = g_classByAddr.find(c->r[0]); ret(c, new_obj(it == g_classByAddr.end() ? "NSObject" : it->second)); });
    cls_method("NSObject", "allocWithZone:", [](Cpu* c) { ret(c, send(c, c->r[0], "alloc")); });
    cls_method("NSObject", "new", [](Cpu* c) { ret(c, send(c, send(c, c->r[0], "alloc"), "init")); });
    cls_method("NSObject", "class", [](Cpu*) {});
    inst_method("NSObject", "init", [](Cpu*) { /* returns self */ });
    inst_method("NSObject", "self", [](Cpu*) {});
    inst_method("NSObject", "retain", [](Cpu* c) { if (g_rc.count(c->r[0])) g_rc[c->r[0]]++; else if (HostObj* o = obj_of(c->r[0])) o->rc++; });
    inst_method("NSObject", "release", [](Cpu* c) {
        uint32_t self = c->r[0]; auto it = g_rc.find(self);
        if (it != g_rc.end()) { if (--it->second <= 0) send(c, self, "dealloc"); }
        else if (HostObj* o = obj_of(self)) o->rc--; });
    inst_method("NSObject", "retainCount", [](Cpu* c) { auto it = g_rc.find(c->r[0]); ret(c, it != g_rc.end() ? (uint32_t)it->second : 1u); });
    inst_method("NSObject", "autorelease", [](Cpu* c) { if (!g_poolStack.empty()) g_poolItems[g_poolStack.back()].push_back(c->r[0]); });
    inst_method("NSObject", "dealloc", [](Cpu* c) { uint32_t self = c->r[0]; if (g_rc.erase(self)) gfree(self); });
    inst_method("NSObject", "class", [](Cpu* c) {
        uint32_t self = c->r[0]; if (HostObj* o = obj_of(self)) ret(c, class_addr(o->cls)); else ret(c, rd32(self)); });
    inst_method("NSObject", "hash", [](Cpu* c) { ret(c, c->r[0]); });
    inst_method("NSObject", "isEqual:", [](Cpu* c) { ret(c, c->r[0] == c->r[2] ? 1u : 0u); });
    inst_method("NSObject", "respondsToSelector:", [](Cpu* c) { ret(c, responds(c->r[0], sel_name(c->r[2])) ? 1u : 0u); });
    inst_method("NSObject", "isKindOfClass:", [](Cpu* c) {
        uint32_t self = c->r[0], target = c->r[2], k = 0;
        if (HostObj* o = obj_of(self)) { for (std::string n = o->cls; !n.empty();) { if (class_addr(n) == target) { ret(c, 1); return; } auto s = g_super.find(n); n = s == g_super.end() ? (n == "NSObject" ? "" : "NSObject") : s->second; } ret(c, 0); return; }
        for (k = rd32(self); k;) { if (k == target) { ret(c, 1); return; } auto it = g_local.find(k); if (it == g_local.end()) break; k = it->second.super; }
        if (k) for (std::string n = g_classByAddr.count(k) ? g_classByAddr[k] : ""; !n.empty();) { if (class_addr(n) == target) { ret(c, 1); return; } auto s = g_super.find(n); n = s == g_super.end() ? (n == "NSObject" ? "" : "NSObject") : s->second; }
        ret(c, 0); });
    // ---- NSAutoreleasePool: a real stack, so autoreleased guest objects are freed on drain ----
    inst_method("NSAutoreleasePool", "init", [](Cpu* c) { g_poolStack.push_back(c->r[0]); g_poolItems[c->r[0]]; });
    auto drain = [](Cpu* c) {
        uint32_t pool = c->r[0];
        while (!g_poolStack.empty()) {
            uint32_t top = g_poolStack.back(); g_poolStack.pop_back();
            auto items = std::move(g_poolItems[top]); g_poolItems.erase(top);
            for (uint32_t o : items) send(c, o, "release");
            if (top == pool) break;
        } };
    inst_method("NSAutoreleasePool", "drain", drain); inst_method("NSAutoreleasePool", "release", drain);
    // NSString (host strings; constant CFStrings are also accepted as receivers via str_of)
    static std::map<uint32_t, uint32_t> utf8cache;                         // object -> guest C string
    auto self_str = [](Cpu* c) { return str_of(c->r[0]); };
    inst_method("NSString", "UTF8String", [self_str](Cpu* c) {
        auto it = utf8cache.find(c->r[0]);
        if (it == utf8cache.end()) { std::string t = self_str(c); uint32_t p = gmalloc((uint32_t)t.size() + 1); if (!p) { std::fprintf(stderr, "FATAL: guest heap exhausted (UTF8String)\n"); std::abort(); } std::memcpy(P(p), t.c_str(), t.size() + 1); it = utf8cache.emplace(c->r[0], p).first; }
        ret(c, it->second); });
    inst_method("NSString", "length", [self_str](Cpu* c) { ret(c, (uint32_t)self_str(c).size()); });
    inst_method("NSString", "intValue", [self_str](Cpu* c) { ret(c, (uint32_t)std::atoi(self_str(c).c_str())); });
    inst_method("NSString", "floatValue", [self_str](Cpu* c) { retf(c, (float)std::atof(self_str(c).c_str())); });
    inst_method("NSString", "doubleValue", [self_str](Cpu* c) { retd(c, std::atof(self_str(c).c_str())); });
    inst_method("NSString", "isEqualToString:", [self_str](Cpu* c) { ret(c, self_str(c) == str_of(c->r[2]) ? 1u : 0u); });
    inst_method("NSString", "description", [](Cpu*) {});
    cls_method("NSString", "stringWithUTF8String:", [](Cpu* c) { ret(c, new_obj("NSString", cstr(c->r[2]))); });

    inst_method("UIApplication", "delegate", [](Cpu* c) { ret(c, g_delegate); });
    cls_method("UIApplication", "sharedApplication", [](Cpu* c) { ret(c, shared_app()); });

    // NSAutoreleasePool / UIDevice
    // Pretend to be the device the game shipped for: iPhone running iPhone OS 2.2.1.
    inst_method("UIDevice", "systemVersion", [](Cpu* c) { static uint32_t v = 0; if (!v) v = new_obj("NSString", "2.2.1"); ret(c, v); });
    inst_method("UIDevice", "systemName", [](Cpu* c) { static uint32_t v = 0; if (!v) v = new_obj("NSString", "iPhone OS"); ret(c, v); });
    inst_method("UIDevice", "model", [](Cpu* c) { static uint32_t v = 0; if (!v) v = new_obj("NSString", "iPhone"); ret(c, v); });
    inst_method("UIDevice", "name", [](Cpu* c) { static uint32_t v = 0; if (!v) v = new_obj("NSString", "iPhone"); ret(c, v); });
    inst_method("UIDevice", "uniqueIdentifier", [](Cpu* c) { static uint32_t v = 0; if (!v) v = new_obj("NSString", "0123456789abcdef0123456789abcdef01234567"); ret(c, v); });
    cls_method("UIDevice", "currentDevice", [](Cpu* c) { static uint32_t d = 0; if (!d) d = new_obj("UIDevice"); ret(c, d); });
    register_uikit();
}

// ---- --dump-layers: print every UIKit layer tree the game has built (class, geometry, visibility, image) ----
bool g_dumpLayers = false;
static float word_f(uint32_t w) { float f; std::memcpy(&f, &w, 4); return f; }
static std::string floats_of(Props& p, const char* key, size_t n) {
    auto it = p.find(key); if (it == p.end()) return ""; std::string o = std::string(key) + "=(";
    for (size_t i = 0; i < n && i < it->second.size(); i++) { char b[32]; std::snprintf(b, sizeof b, "%s%.4g", i ? "," : "", word_f(it->second[i])); o += b; }
    return o + ") ";
}
static void dump_layer(uint32_t l, int depth, int& budget) {
    if (budget-- <= 0 || depth > 10) return;
    Props& p = props(l); std::string ind((size_t)depth * 2, ' ');
    std::string line = ind + objc_description(l) + "  " + floats_of(p, "position", 2) + floats_of(p, "bounds", 4) + floats_of(p, "frame", 4) + floats_of(p, "anchorPoint", 2) + floats_of(p, "opacity", 1);
    if (p.count("hidden") && !p["hidden"].empty() && p["hidden"][0]) line += "HIDDEN ";
    if (p.count("contents") && !p["contents"].empty() && p["contents"][0]) { HostObj* im = obj_of(p["contents"][0]); char b[48]; std::snprintf(b, sizeof b, "image=%dx%d ", im ? im->w : 0, im ? im->h : 0); line += b; }
    if (p.count("transform") && !p["transform"].empty()) line += floats_of(p, "transform", 6);
    std::fprintf(stderr, "%s\n", line.c_str());
    auto it = p.find("sublayers"); if (it != p.end()) { auto kids = it->second; for (uint32_t k : kids) dump_layer(k, depth + 1, budget); }
}

// Objects that own subviews but are nobody's subview (the UIWindow is one). Used by the compositor to find the window.
std::vector<uint32_t> ui_view_roots() {
    std::vector<uint32_t> roots;
    for (auto& kv : g_props) { Props& p = kv.second; auto sub = p.find("subviews"); if (sub == p.end() || sub->second.empty()) continue;
        auto sup = p.find("superview"); if (sup != p.end() && !sup->second.empty() && sup->second[0]) continue; roots.push_back(kv.first); }
    std::sort(roots.begin(), roots.end()); return roots;
}
static void dump_view(uint32_t v, int depth, int& budget) {
    if (budget-- <= 0 || depth > 12) return;
    Props& p = props(v); std::string line((size_t)depth * 2, ' ');
    line += "VIEW " + objc_description(v) + "  " + floats_of(p, "frame", 4) + floats_of(p, "bounds", 4) + floats_of(p, "center", 2) + floats_of(p, "alpha", 1);
    if (p.count("hidden") && !p["hidden"].empty() && p["hidden"][0]) line += "HIDDEN ";
    if (p.count("transform") && !p["transform"].empty()) line += floats_of(p, "transform", 6);
    if (p.count("layer") && !p["layer"].empty()) { char b[32]; std::snprintf(b, sizeof b, "layer=0x%x", p["layer"][0]); line += b; }
    std::fprintf(stderr, "%s\n", line.c_str());
    auto it = p.find("subviews"); if (it != p.end()) { auto kids = it->second; for (uint32_t k : kids) dump_view(k, depth + 1, budget); }
}
void dump_view_trees() {
    std::vector<uint32_t> roots;
    for (auto& kv : g_props) { Props& p = kv.second; if (!(p.count("subviews") || p.count("superview") || p.count("layer"))) continue;
        auto sup = p.find("superview"); bool hasSup = sup != p.end() && !sup->second.empty() && sup->second[0];
        if (!hasSup && p.count("subviews") && !p["subviews"].empty()) roots.push_back(kv.first); }
    std::sort(roots.begin(), roots.end());
    std::fprintf(stderr, "\n==== view trees: %zu root(s) with subviews ====\n", roots.size());
    int budget = 200; for (uint32_t r : roots) dump_view(r, 0, budget);
}
void dump_layer_trees() {
    dump_view_trees();
    std::vector<uint32_t> roots; size_t total = 0, withImage = 0;
    for (auto& kv : g_props) {
        Props& p = kv.second; bool isLayer = p.count("sublayers") || p.count("superlayer") || p.count("contents"); if (!isLayer) continue;
        total++; if (p.count("contents") && !p["contents"].empty() && p["contents"][0]) withImage++;
        auto sup = p.find("superlayer"); bool hasSup = sup != p.end() && !sup->second.empty() && sup->second[0];
        if (!hasSup && (p.count("sublayers") || (p.count("contents") && !p["contents"].empty() && p["contents"][0]))) roots.push_back(kv.first);
    }
    std::sort(roots.begin(), roots.end());
    std::fprintf(stderr, "\n==== layer trees: %zu layer objects, %zu with images, %zu root(s) ====\n", total, withImage, roots.size());
    int budget = 400; for (uint32_t r : roots) dump_layer(r, 0, budget);
    if (budget <= 0) std::fprintf(stderr, "... (output truncated)\n");
}
}
