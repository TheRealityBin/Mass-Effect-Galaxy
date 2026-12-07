// -[NSBundle loadNibNamed:owner:options:] for compiled iPhone OS 2 nibs (binary-plist NSKeyedArchiver archives, e.g. OptionsWindow.nib).
// Objects are built through ordinary messages (alloc + initWithFrame:, setText:, setValue:, setOn:, addSubview:, ...) so the game's own
// subclasses (UIClassSwapper: OptionsWindow, BioSlider) and their overrides take part, then outlets are connected by KVC (set_outlet:
// setter first, else the ivar) and control actions with addTarget:action:forControlEvents:. Returns the top-level objects (not the proxies).
// (MainWindow.nib is still reproduced by hand in hle_objc.cpp, as it always has been.)
#include "hle.h"
#include "objc_internal.h"
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

namespace hle {
namespace {
// ---- binary plist ---------------------------------------------------------------------------------------------------------------------
struct PV {                                 // one parsed plist value
    enum T { Null, Bool, Int, Real, Str, Data, Arr, Dict, Uid } t = Null;
    int64_t i = 0; double r = 0; std::string s; std::vector<size_t> refs; std::vector<std::pair<size_t, size_t>> kv;   // refs: array items / dict values by object index
};
struct BPlist {
    std::vector<uint8_t> d; std::vector<PV> objs; size_t top = 0; bool ok = false;
    uint64_t be(size_t at, size_t n) const { uint64_t v = 0; for (size_t k = 0; k < n && at + k < d.size(); k++) v = v << 8 | d[at + k]; return v; }
    bool parse() {
        if (d.size() < 40 || std::memcmp(d.data(), "bplist00", 8)) return false;
        size_t tr = d.size() - 32; unsigned offSz = d[tr + 6], refSz = d[tr + 7];
        uint64_t n = be(tr + 8, 8); top = (size_t)be(tr + 16, 8); uint64_t offTab = be(tr + 24, 8);
        if (!offSz || !refSz || n > 1000000 || offTab + n * offSz > d.size()) return false;
        objs.resize((size_t)n);
        for (size_t k = 0; k < n; k++) {
            size_t o = (size_t)be((size_t)offTab + k * offSz, offSz); if (o >= d.size()) return false;
            uint8_t m = d[o]; unsigned hi = m >> 4, lo = m & 15; PV& v = objs[k]; size_t p = o + 1;
            auto count = [&](unsigned l) -> size_t { if (l != 15) return l; uint8_t im = d[p]; size_t w = (size_t)1 << (im & 15); size_t c = (size_t)be(p + 1, w); p += 1 + w; return c; };
            switch (hi) {
            case 0: v.t = (m == 8 || m == 9) ? PV::Bool : PV::Null; v.i = m == 9; break;
            case 1: v.t = PV::Int; v.i = (int64_t)be(p, (size_t)1 << lo); break;
            case 2: { v.t = PV::Real; size_t w = (size_t)1 << lo; uint64_t b = be(p, w);
                      if (w == 4) { uint32_t u = (uint32_t)b; float f; std::memcpy(&f, &u, 4); v.r = f; } else { double dd; std::memcpy(&dd, &b, 8); v.r = dd; } break; }
            case 4: { v.t = PV::Data; size_t c = count(lo); v.s.assign((const char*)&d[p], c); break; }
            case 5: { v.t = PV::Str; size_t c = count(lo); v.s.assign((const char*)&d[p], c); break; }
            case 6: { v.t = PV::Str; size_t c = count(lo);                           // UTF-16BE -> UTF-8
                      for (size_t q = 0; q < c; q++) { unsigned u = (unsigned)be(p + 2 * q, 2);
                          if (u < 0x80) v.s += (char)u; else if (u < 0x800) { v.s += (char)(0xC0 | u >> 6); v.s += (char)(0x80 | (u & 63)); }
                          else { v.s += (char)(0xE0 | u >> 12); v.s += (char)(0x80 | (u >> 6 & 63)); v.s += (char)(0x80 | (u & 63)); } } break; }
            case 8: v.t = PV::Uid; v.i = (int64_t)be(p, lo + 1); break;
            case 10: { v.t = PV::Arr; size_t c = count(lo); for (size_t q = 0; q < c; q++) v.refs.push_back((size_t)be(p + q * refSz, refSz)); break; }
            case 13: { v.t = PV::Dict; size_t c = count(lo);
                       for (size_t q = 0; q < c; q++) v.kv.push_back({(size_t)be(p + q * refSz, refSz), (size_t)be(p + (c + q) * refSz, refSz)}); break; }
            default: v.t = PV::Null; break;                                           // dates, sets: not used by nibs here
            }
        }
        ok = true; return true;
    }
    const PV* get(size_t k) const { return k < objs.size() ? &objs[k] : nullptr; }
    const PV* field(const PV& dict, const char* key) const {                           // dict value by key (keys are strings)
        for (auto& e : dict.kv) { const PV* kk = get(e.first); if (kk && kk->t == PV::Str && kk->s == key) return get(e.second); } return nullptr;
    }
};

// ---- NSKeyedArchiver archive ------------------------------------------------------------------------------------------------------------
struct Archive {
    BPlist pl; const PV* objects = nullptr;                                            // "$objects"
    const PV* obj(int64_t uid) const { return objects && uid >= 0 && (size_t)uid < objects->refs.size() ? pl.get(objects->refs[(size_t)uid]) : nullptr; }
    const PV* deref(const PV* v) const { return v && v->t == PV::Uid ? obj(v->i) : v; }  // follow a UID to the archived object
    const PV* f(const PV& o, const char* k) const { return deref(pl.field(o, k)); }
    std::string classname(const PV& o) const { const PV* c = f(o, "$classname") ? nullptr : f(o, "$class"); const PV* n = c ? f(*c, "$classname") : nullptr; return n ? n->s : std::string(); }
    std::string str(const PV& o, const char* k) const { const PV* v = f(o, k); return v && v->t == PV::Str ? v->s : std::string(); }
    double num(const PV& o, const char* k, double def) const { const PV* v = f(o, k); if (!v) return def; return v->t == PV::Real ? v->r : (v->t == PV::Int || v->t == PV::Bool) ? (double)v->i : def; }
    bool has(const PV& o, const char* k) const { return pl.field(o, k) != nullptr; }
    int64_t uid_of(const PV& o, const char* k) const { const PV* v = pl.field(o, k); return v && v->t == PV::Uid ? v->i : -1; }
    std::vector<int64_t> list(const PV& o, const char* k) const {                    // NSArray -> UIDs of its items
        std::vector<int64_t> out; const PV* a = f(o, k); const PV* items = a ? f(*a, "NS.objects") : nullptr;
        if (items && items->t == PV::Arr) for (size_t r : items->refs) { const PV* it = pl.get(r); if (it && it->t == PV::Uid) out.push_back(it->i); }
        return out;
    }
};
bool parse_pair(const std::string& s, float* v, int n) {                              // "{{0, 0}, {401, 198}}" / "{200.5, 99}"
    int got = 0; const char* p = s.c_str();
    while (*p && got < n) { if ((*p >= '0' && *p <= '9') || *p == '-' || *p == '.') { char* e; v[got++] = std::strtof(p, &e); p = e; } else p++; }
    return got == n;
}

struct Loader {
    Cpu* c; Archive A; uint32_t owner; std::map<int64_t, uint32_t> made; std::vector<uint32_t> created;
    static uint32_t fw(float f) { uint32_t b; std::memcpy(&b, &f, 4); return b; }
    // UIColor / UIFont host objects, in the same representation as hle_uikit.cpp's make_color / make_font
    uint32_t color(const PV& o) {
        float a = (float)A.num(o, "UIAlpha", 1), r, g, bl;
        if (A.has(o, "UIWhite")) r = g = bl = (float)A.num(o, "UIWhite", 0);
        else { r = (float)A.num(o, "UIRed", 0); g = (float)A.num(o, "UIGreen", 0); bl = (float)A.num(o, "UIBlue", 0); }
        uint32_t col = new_obj("UIColor"); props(col)["rgba"] = {fw(r), fw(g), fw(bl), fw(a)}; return col;
    }
    uint32_t font(const PV& o) { uint32_t f = new_obj("UIFont", A.str(o, "UIFontName")); props(f)["size"] = {fw((float)A.num(o, "UIFontPointSize", 17))}; return f; }
    uint32_t make(int64_t uid) {
        auto m = made.find(uid); if (m != made.end()) return m->second;
        const PV* o = A.obj(uid); if (!o || o->t != PV::Dict) return 0;
        std::string cls = A.classname(*o);
        if (cls == "UIProxyObject") { uint32_t r = A.str(*o, "UIProxiedObjectIdentifier") == "IBFilesOwner" ? owner : 0; made[uid] = r; return r; }
        if (cls == "UIColor") { uint32_t r = color(*o); made[uid] = r; return r; }
        if (cls == "UIFont") { uint32_t r = font(*o); made[uid] = r; return r; }
        std::string name = cls, orig = cls;
        if (cls == "UIClassSwapper") { name = A.str(*o, "UIClassName"); orig = A.str(*o, "UIOriginalClassName"); }
        static const char* kViews[] = {"UIView", "UILabel", "UISlider", "UISwitch", "UIImageView", "UIButton", "UIControl"};
        bool known = false; for (const char* k : kViews) if (orig == k) known = true;
        if (!known) { std::fprintf(stderr, "[nib] object of class %s (%s) not supported -> nil\n", name.c_str(), orig.c_str()); made[uid] = 0; return 0; }
        // geometry: frame from bounds + center
        float b[4] = {0, 0, 0, 0}, ctr[2] = {0, 0};
        parse_pair(A.str(*o, "UIBounds"), b, 4); parse_pair(A.str(*o, "UICenter"), ctr, 2);
        float fx = ctr[0] - b[2] / 2, fy = ctr[1] - b[3] / 2;
        uint32_t gcls = game_class_named(name), self;
        if (gcls) self = send(c, gcls, "alloc"); else self = new_obj(orig);
        if (name != orig && !gcls) std::fprintf(stderr, "[nib] custom class %s not found in the game -> using %s\n", name.c_str(), orig.c_str());
        self = sendv(c, self, "initWithFrame:", {fw(fx), fw(fy), fw(b[2]), fw(b[3])});
        made[uid] = self; created.push_back(self);
        if (A.has(*o, "UIAlpha")) sendv(c, self, "setAlpha:", {fw((float)A.num(*o, "UIAlpha", 1))});
        if (A.num(*o, "UIHidden", 0) != 0) send(c, self, "setHidden:", 1);
        if (A.num(*o, "UIUserInteractionDisabled", 0) != 0) send(c, self, "setUserInteractionEnabled:", 0);
        if (A.num(*o, "UIClipsToBounds", 0) != 0) send(c, self, "setClipsToBounds:", 1);
        if (A.num(*o, "UIOpaque", 0) != 0) send(c, self, "setOpaque:", 1);
        if (A.has(*o, "UITag")) send(c, self, "setTag:", (uint32_t)(int32_t)A.num(*o, "UITag", 0));
        if (int64_t bg = A.uid_of(*o, "UIBackgroundColor"); bg >= 0) send(c, self, "setBackgroundColor:", make(bg));
        if (orig == "UILabel") {
            send(c, self, "setText:", new_obj("NSString", A.str(*o, "UIText")));
            if (int64_t fu = A.uid_of(*o, "UIFont"); fu >= 0) send(c, self, "setFont:", make(fu));
            if (int64_t tc = A.uid_of(*o, "UITextColor"); tc >= 0) send(c, self, "setTextColor:", make(tc));
            send(c, self, "setTextAlignment:", (uint32_t)A.num(*o, "UITextAlignment", 0));
            send(c, self, "setAdjustsFontSizeToFitWidth:", A.num(*o, "UIAdjustsFontSizeToFit", 0) != 0);
            sendv(c, self, "setMinimumFontSize:", {fw((float)A.num(*o, "UIMinimumFontSize", 0))});
        } else if (orig == "UISlider") {
            sendv(c, self, "setMinimumValue:", {fw((float)A.num(*o, "UIMinValue", 0))});
            sendv(c, self, "setMaximumValue:", {fw((float)A.num(*o, "UIMaxValue", 1))});
            sendv(c, self, "setValue:", {fw((float)A.num(*o, "UIValue", 0))});
        } else if (orig == "UISwitch") {
            send(c, self, "setOn:", A.num(*o, "UISwitchOn", 0) != 0);
        }
        for (int64_t k : A.list(*o, "UISubviews")) if (uint32_t sub = make(k)) send(c, self, "addSubview:", sub);
        return self;
    }
};
}  // namespace

// NSBundle -loadNibNamed:(NSString*)name owner:(id)owner options:(NSDictionary*)options -> NSArray of top-level objects
uint32_t nib_load(Cpu* c, const std::string& nibName, uint32_t owner) {
    std::string path = host_path("/app/" + nibName + ".nib");
    std::ifstream in(path, std::ios::binary);
    if (!in) { std::fprintf(stderr, "[nib] %s.nib not found (%s)\n", nibName.c_str(), path.c_str()); return 0; }
    Loader L; L.c = c; L.owner = owner;
    L.A.pl.d.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    if (!L.A.pl.parse()) { std::fprintf(stderr, "[nib] %s.nib: not a binary plist\n", nibName.c_str()); return 0; }
    const PV* root = L.A.pl.get(L.A.pl.top);
    L.A.objects = root ? L.A.pl.field(*root, "$objects") : nullptr;                    // the archive's object table (a plain array)
    const PV* topd = root ? L.A.pl.field(*root, "$top") : nullptr;
    if (!L.A.objects || !topd) { std::fprintf(stderr, "[nib] %s.nib: not a keyed archive\n", nibName.c_str()); return 0; }
    const PV* topObj = topd;                                                           // $top is a plain dict whose values are UIDs
    auto top_uid = [&](const char* k) { return L.A.uid_of(*topObj, k); };
    std::vector<uint32_t> tops;
    if (const PV* tl = L.A.obj(top_uid("UINibTopLevelObjectsKey")); tl) {
        const PV* items = L.A.f(*tl, "NS.objects");
        if (items) for (size_t r : items->refs) { const PV* it = L.A.pl.get(r); if (!it || it->t != PV::Uid) continue;
            const PV* o = L.A.obj(it->i); uint32_t made = L.make(it->i);
            if (o && L.A.classname(*o) != "UIProxyObject" && made) tops.push_back(made); }
    }
    int outlets = 0, actions = 0;
    if (const PV* cn = L.A.obj(top_uid("UINibConnectionsKey")); cn) {
        const PV* items = L.A.f(*cn, "NS.objects");
        if (items) for (size_t r : items->refs) {
            const PV* it = L.A.pl.get(r); if (!it || it->t != PV::Uid) continue; const PV* o = L.A.obj(it->i); if (!o) continue;
            std::string kind = L.A.classname(*o), label = L.A.str(*o, "UILabel");
            uint32_t src = L.make(L.A.uid_of(*o, "UISource")), dst = L.make(L.A.uid_of(*o, "UIDestination"));
            if (kind == "UIRuntimeOutletConnection" && src) { set_outlet(c, src, label, dst); outlets++; }
            else if (kind == "UIRuntimeEventConnection" && src) {
                sendv(c, src, "addTarget:action:forControlEvents:", {dst, sel_addr(label), (uint32_t)L.A.num(*o, "UIEventMask", 0)}); actions++; }
        }
    }
    for (uint32_t o : L.created) if (responds(o, "awakeFromNib")) send(c, o, "awakeFromNib");
    std::fprintf(stderr, "[nib] %s.nib: %zu objects, %zu top-level, %d outlets, %d actions\n", nibName.c_str(), L.created.size(), tops.size(), outlets, actions);
    uint32_t arr = new_obj("NSMutableArray"); obj_of(arr)->items = tops; return arr;
}
}
