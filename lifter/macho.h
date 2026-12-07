// Minimal 32-bit ARM Mach-O reader (segments + sections), shared by lifter and test harness.
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

struct MachoSeg  { std::string name; uint32_t vmaddr = 0, vmsize = 0, fileoff = 0, filesize = 0, initprot = 0; };
struct MachoSect { std::string seg, name; uint32_t addr = 0, size = 0, off = 0, flags = 0, reserved1 = 0, reserved2 = 0; };

struct Macho {
    std::vector<uint8_t>   data;      // the selected slice
    std::vector<MachoSeg>  segs;
    std::vector<MachoSect> sects;
    struct Sym { std::string name; uint8_t type = 0, sect = 0; uint16_t desc = 0; uint32_t value = 0; };
    struct ExtRel { uint32_t addr, symnum; };
    std::vector<Sym> syms;              // LC_SYMTAB
    std::vector<uint32_t> indirect;     // LC_DYSYMTAB indirect symbol table
    std::vector<ExtRel> extrel;         // external relocations (class refs, CFString isa, ...)
    uint32_t nlocrel = 0;               // number of local relocations (expected 0 for this non-PIE image)

    static uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
    static uint32_t le32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }

    bool load(const std::string& path, std::string& err) {
        FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) { err = "cannot open " + path; return false; }
        std::fseek(f, 0, SEEK_END); long n = std::ftell(f); std::fseek(f, 0, SEEK_SET);
        data.resize((size_t)n);
        if (n <= 0 || std::fread(data.data(), 1, (size_t)n, f) != (size_t)n) { std::fclose(f); err = "short read"; return false; }
        std::fclose(f);
        if (data.size() < 28) { err = "file too small"; return false; }
        if (be32(data.data()) == 0xcafebabe) {                       // fat: pick the ARM slice
            uint32_t na = be32(data.data() + 4); bool found = false;
            for (uint32_t i = 0; i < na; i++) {
                const uint8_t* a = data.data() + 8 + i * 20;
                if (be32(a) == 12) {                                   // CPU_TYPE_ARM
                    uint32_t off = be32(a + 8), sz = be32(a + 12);
                    data = std::vector<uint8_t>(data.begin() + off, data.begin() + off + sz); found = true; break;
                }
            }
            if (!found) { err = "no ARM slice in fat binary"; return false; }
        }
        if (le32(data.data()) != 0xfeedface) { err = "not a 32-bit little-endian Mach-O"; return false; }
        uint32_t ncmds = le32(data.data() + 16), off = 28;
        for (uint32_t i = 0; i < ncmds; i++) {
            uint32_t cmd = le32(&data[off]), size = le32(&data[off + 4]);
            if (cmd == 0x1) {                                          // LC_SEGMENT
                MachoSeg s; char nm[17] = {0}; std::memcpy(nm, &data[off + 8], 16); s.name = nm;
                s.vmaddr = le32(&data[off + 24]); s.vmsize = le32(&data[off + 28]);
                s.fileoff = le32(&data[off + 32]); s.filesize = le32(&data[off + 36]);
                s.initprot = le32(&data[off + 44]);
                uint32_t nsects = le32(&data[off + 48]), so = off + 56;
                for (uint32_t k = 0; k < nsects; k++, so += 68) {
                    MachoSect t; char a[17] = {0}, b[17] = {0};
                    std::memcpy(a, &data[so], 16); std::memcpy(b, &data[so + 16], 16);
                    t.name = a; t.seg = b; t.addr = le32(&data[so + 32]); t.size = le32(&data[so + 36]);
                    t.off = le32(&data[so + 40]); t.flags = le32(&data[so + 56]);
                    t.reserved1 = le32(&data[so + 60]); t.reserved2 = le32(&data[so + 64]);
                    sects.push_back(t);
                }
                segs.push_back(s);
            }
            else if (cmd == 0x2) {                                     // LC_SYMTAB
                uint32_t symoff = le32(&data[off + 8]), n = le32(&data[off + 12]), stroff = le32(&data[off + 16]);
                for (uint32_t k = 0; k < n; k++) {
                    const uint8_t* e = &data[symoff + k * 12]; Sym y;
                    y.name = (const char*)&data[stroff + le32(e)]; y.type = e[4]; y.sect = e[5];
                    y.desc = (uint16_t)(e[6] | e[7] << 8); y.value = le32(e + 8);
                    syms.push_back(std::move(y));
                }
            } else if (cmd == 0xb) {                                   // LC_DYSYMTAB
                uint32_t indoff = le32(&data[off + 56]), nind = le32(&data[off + 60]);
                uint32_t eoff = le32(&data[off + 64]), ne = le32(&data[off + 68]);
                nlocrel = le32(&data[off + 76]);
                for (uint32_t k = 0; k < nind; k++) indirect.push_back(le32(&data[indoff + 4 * k]));
                for (uint32_t k = 0; k < ne; k++) {
                    uint32_t addr = le32(&data[eoff + 8 * k]), info = le32(&data[eoff + 8 * k + 4]);
                    if ((info >> 27) & 1) extrel.push_back({addr, info & 0xffffff});
                }
            }
            off += size;
        }
        return !segs.empty();
    }

    const MachoSeg* segFor(uint32_t a) const {
        for (auto& s : segs) if (s.vmsize && a >= s.vmaddr && a - s.vmaddr < s.vmsize) return &s;
        return nullptr;
    }
    const MachoSect* sectNamed(const char* n) const {
        for (auto& s : sects) if (s.name == n) return &s;
        return nullptr;
    }
    // Bytes backed by the file (bss reads as zero).
    bool read32(uint32_t a, uint32_t& v) const {
        const MachoSeg* s = segFor(a);
        if (!s || a + 4 > s->vmaddr + s->vmsize) return false;
        uint32_t rel = a - s->vmaddr;
        if (rel + 4 > s->filesize) { v = 0; return true; }
        v = le32(&data[s->fileoff + rel]); return true;
    }
    bool isReadOnly(uint32_t a) const { const MachoSeg* s = segFor(a); return s && !(s->initprot & 2); }
};
