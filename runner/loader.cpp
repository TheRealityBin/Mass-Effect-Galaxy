#include "hle.h"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace hle {
Image* g_img = nullptr;
static uint32_t g_dataBrk = kImportData;

uint32_t gdata_used() { return g_dataBrk - kImportData; }
uint32_t gdata(uint32_t n, uint32_t align) {
    g_dataBrk = (g_dataBrk + align - 1) & ~(align - 1);
    uint32_t p = g_dataBrk; g_dataBrk += (n + 3) & ~3u;
    if (g_dataBrk > kImportData + kImportDataSize) { std::fprintf(stderr, "import data area exhausted\n"); std::abort(); }
    return p;                                         // freshly committed pages are zero
}

bool is_data_symbol(const std::string& s) {
    static const char* exact[] = {"___stdinp", "___stdoutp", "___stderrp", "__DefaultRuneLocale", "_DefaultRuneLocale",
        "___CFConstantStringClassReference", "__CFConstantStringClassReference", "_objc_empty_cache", "_objc_empty_vtable",
        "___mb_cur_max", "__mb_cur_max", "_NSDefaultRunLoopMode", "_environ", "_CGPointZero", "_CGRectZero", "_CGSizeZero",
        "_CGAffineTransformIdentity", "_CATransform3DIdentity", "_MPMoviePlayerPlaybackDidFinishNotification"};
    for (auto e : exact) if (s == e) return true;
    if (s.rfind("_OBJC_CLASS_$_", 0) == 0 || s.rfind("_OBJC_METACLASS_$_", 0) == 0) return true;
    if (s.size() > 2 && s[0] == '_' && s[1] == 'k' && s[2] >= 'A' && s[2] <= 'Z') return true;   // kCF*, kCA*, kEAGL*
    return false;
}

uint32_t import_address(Image& img, const std::string& raw) {
    auto it = img.importAddr.find(raw);
    if (it != img.importAddr.end()) return it->second;
    uint32_t a;
    if (is_data_symbol(raw)) {
        uint32_t sz = (raw == "__DefaultRuneLocale" || raw == "_DefaultRuneLocale") ? 0x4000 : 64;
        a = gdata(sz);
        if (raw.rfind("_OBJC_CLASS_$_", 0) == 0) img.classObj[raw.substr(14)] = a;
    } else {
        a = kThunkBase + 4 * (uint32_t)img.thunkName.size();
        img.thunkName[a] = raw;
    }
    img.importAddr[raw] = a; return a;
}

bool load_image(const std::string& path, Image& img, std::string& err) {
    Macho& m = img.m;
    if (!m.load(path, err)) return false;
    if (!megrt::mem_init()) { err = "cannot reserve 4 GiB of address space"; return false; }
    for (auto& s : m.segs) {
        if (!s.vmsize || !s.initprot || s.name == "__LINKEDIT") continue;
        if (!megrt::mem_map(s.vmaddr, s.vmsize)) { err = "cannot map segment " + s.name; return false; }
        if (s.filesize) std::memcpy(megrt::g_mem + s.vmaddr, &m.data[s.fileoff], s.filesize);
    }
    if (!megrt::mem_map(kImportData, kImportDataSize)) { err = "cannot map import data area"; return false; }
    // Local relocations only matter if the image is slid away from its preferred base. We load at the
    // preferred base (slide 0), so they are no-ops. (Here they are the lazy-pointer slots: one per import stub.)

    auto nameOf = [&](uint32_t idx) -> const std::string& { return m.syms.at(idx).name; };
    if (auto* s = m.sectNamed("__symbol_stub4")) {
        uint32_t stubSz = s->reserved2 ? s->reserved2 : 12;
        for (uint32_t k = 0; k < s->size / stubSz; k++)
            img.stubName[s->addr + k * stubSz] = nameOf(m.indirect.at(s->reserved1 + k));
    }
    for (const char* sn : {"__la_symbol_ptr", "__nl_symbol_ptr"}) {
        auto* s = m.sectNamed(sn); if (!s) continue;
        for (uint32_t k = 0; k < s->size / 4; k++) {
            uint32_t idx = m.indirect.at(s->reserved1 + k);
            if (idx == 0x80000000u || idx == 0x40000000u || idx == (0x80000000u | 0x40000000u)) continue;   // local / absolute
            megrt::wr32(s->addr + 4 * k, import_address(img, nameOf(idx))); img.slotsBound++;
        }
    }
    for (auto& r : m.extrel) {                          // class refs, CFString isa, objc_empty_cache...
        megrt::wr32(r.addr, megrt::rd32(r.addr) + import_address(img, nameOf(r.symnum))); img.relocsApplied++;
    }
    if (auto* s = m.sectNamed("__mod_init_func"))
        for (uint32_t k = 0; k < s->size / 4; k++) img.modInit.push_back(megrt::rd32(s->addr + 4 * k));
    for (auto& y : m.syms) if (y.name == "_main" && (y.type & 0x0e) == 0x0e) img.mainAddr = y.value;
    if (!img.mainAddr) { err = "no _main symbol"; return false; }
    g_img = &img; return true;
}

std::string g_bundleRoot = ".", g_docsRoot = "./docs", g_overlayRoot;
static std::string overlay_for(const std::string& rel) {        // rel is relative to the bundle root
    if (g_overlayRoot.empty() || rel.empty()) return "";
    std::error_code ec; std::filesystem::path p = std::filesystem::path(g_overlayRoot) / rel;
    return std::filesystem::is_regular_file(p, ec) ? p.string() : std::string();
}
std::string host_path(const std::string& g) {
    auto under = [&](const char* pre, const std::string& root) -> std::string {
        size_t n = std::strlen(pre);
        if (g.compare(0, n, pre) == 0 && (g.size() == n || g[n] == '/')) return root + g.substr(n);
        return "";
    };
    std::string r;
    if (g.compare(0, 5, "/app/") == 0) { std::string o = overlay_for(g.substr(5)); if (!o.empty()) return o; }
    if (!(r = under("/app", g_bundleRoot)).empty()) return r;
    if (!(r = under("/docs", g_docsRoot)).empty()) return r;
    if (!g.empty() && g[0] != '/') { std::string o = overlay_for(g); if (!o.empty()) return o; return g_bundleRoot + "/" + g; }   // relative: the guest's cwd is /app (see getcwd)
    return g;
}

// ---- language selection ------------------------------------------------------------------------------------------------------------------
// game/data/erf/talktables.hERF = header {u32 magic, u32 count} + count records {u32 nameHash, u32 size, u32 offset} + data. Each large entry is a
// translation table (a GFF "TLK" file) stored under the HASH of its file name. Each build asks for one name (German build: strings_de-de.tlk,
// English-region build: the English table), so the overlay copy of the index points every language table at the wanted payload. No game code is modified.
bool make_language_overlay(const std::string& lang, std::string& err) {
    struct L { const char* code; const char* marker; };
    static const L langs[] = {{"en", "NEW GAME"}, {"fr", "NOUVELLE PARTIE"}, {"de", "NEUES SPIEL"}, {"it", "NUOVA PARTITA"}};
    const char* want = nullptr; for (auto& l : langs) if (lang == l.code) want = l.marker;
    if (!want) { err = "unsupported language '" + lang + "' (supported: en fr de it)"; return false; }
    std::string rel = "game/data/erf/talktables.hERF", src = g_bundleRoot + "/" + rel;
    std::ifstream in(src, std::ios::binary); if (!in) { err = "cannot read " + src; return false; }
    std::vector<uint8_t> d((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (d.size() < 8) { err = "talktables.hERF is too small"; return false; }
    auto rd = [&](size_t o) { uint32_t v; std::memcpy(&v, &d[o], 4); return v; };
    uint32_t count = rd(4); if (8 + (size_t)count * 12 > d.size()) { err = "talktables.hERF has an unexpected layout"; return false; }
    auto contains = [&](uint32_t size, uint32_t off, const char* m) {
        if ((size_t)off + size > d.size()) return false; size_t n = std::strlen(m);
        for (size_t i = off; i + n <= (size_t)off + size; i++) if (d[i] == (uint8_t)m[0] && std::memcmp(&d[i], m, n) == 0) return true;
        return false;
    };
    // Point EVERY language table at the wanted payload, so the choice works whichever table this build requests by default (the German
    // build asks for the German table, the English-region build for the English one). Hashes stay in place: the game binary-searches the
    // index by hash, so the records must stay sorted.
    int wantIdx = -1; std::vector<int> tables;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t size = rd(8 + i * 12 + 4), off = rd(8 + i * 12 + 8); if (size < 1000) continue;
        bool isLang = false; for (auto& l : langs) if (contains(size, off, l.marker)) isLang = true;
        if (contains(size, off, want)) wantIdx = (int)i;
        if (isLang) tables.push_back((int)i);
    }
    if (wantIdx < 0) { err = "no '" + lang + "' translation table found in talktables.hERF"; return false; }
    for (int t : tables) if (t != wantIdx) std::memcpy(&d[8 + t * 12 + 4], &d[8 + wantIdx * 12 + 4], 8);
    g_overlayRoot = g_docsRoot + "/overlay";
    std::error_code ec; std::filesystem::path dst = std::filesystem::path(g_overlayRoot) / rel;
    std::filesystem::create_directories(dst.parent_path(), ec);
    std::ofstream out(dst, std::ios::binary); if (!out) { err = "cannot write overlay " + dst.string(); return false; }
    out.write((const char*)d.data(), (std::streamsize)d.size());
    std::fprintf(stderr, "[lang] '%s': %zu language tables now resolve to entry %d; overlay written to %s\n", lang.c_str(), tables.size(), wantIdx, dst.string().c_str());
    return true;
}
}
