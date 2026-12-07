// zlib imports (inflate*/deflate*/compress2/uncompress/crc32) -> host zlib.
//
// The guest z_stream is the 32-bit, 56-byte layout and contains pointers, so it cannot be handed to the host directly. Each guest
// stream address owns a host z_stream; every call copies guest -> host (translating guest pointers to host pointers), runs real zlib,
// then copies the progress fields back (translating pointers to guest offsets).
//
//   guest z_stream:  next_in@0 avail_in@4 total_in@8 next_out@12 avail_out@16 total_out@20 msg@24 state@28
//                    zalloc@32 zfree@36 opaque@40 data_type@44 adler@48 reserved@52
#include "hle.h"
#include <zlib.h>
#include <cstdio>
#include <cstring>
#include <map>
#include <unordered_map>

using namespace megrt;

namespace hle {
static std::unordered_map<uint32_t, z_stream*> g_streams;
static std::map<const char*, uint32_t> g_msgs;

static z_stream* host_stream(uint32_t g) { auto it = g_streams.find(g); return it == g_streams.end() ? nullptr : it->second; }
static void to_host(uint32_t g, z_stream* z) {
    uint32_t in = rd32(g), out = rd32(g + 12);
    z->next_in = in ? (Bytef*)P(in) : nullptr; z->avail_in = rd32(g + 4); z->total_in = rd32(g + 8);
    z->next_out = out ? (Bytef*)P(out) : nullptr; z->avail_out = rd32(g + 16); z->total_out = rd32(g + 20);
    z->adler = rd32(g + 48);
}
static void to_guest(uint32_t g, z_stream* z) {
    wr32(g, z->next_in ? (uint32_t)((uint8_t*)z->next_in - g_mem) : 0); wr32(g + 4, z->avail_in); wr32(g + 8, (uint32_t)z->total_in);
    wr32(g + 12, z->next_out ? (uint32_t)((uint8_t*)z->next_out - g_mem) : 0); wr32(g + 16, z->avail_out); wr32(g + 20, (uint32_t)z->total_out);
    wr32(g + 44, (uint32_t)z->data_type); wr32(g + 48, (uint32_t)z->adler);
    if (z->msg) {                                                        // zlib's messages are static strings: copy each once into guest memory
        auto it = g_msgs.find(z->msg);
        if (it == g_msgs.end()) { size_t n = std::strlen(z->msg) + 1; uint32_t p = gdata((uint32_t)n); std::memcpy(P(p), z->msg, n); it = g_msgs.emplace(z->msg, p).first; }
        wr32(g + 24, it->second);
    } else wr32(g + 24, 0);
}
static z_stream* make_stream(uint32_t g) {
    z_stream* z = new z_stream; std::memset(z, 0, sizeof *z); g_streams[g] = z;
    wr32(g + 28, 0x5A000000u + (uint32_t)g_streams.size());              // non-null "internal state" token for guest code that checks it
    return z;
}
#define FN(n) static void n(Cpu* c)
FN(z_inflateInit)  { uint32_t g = arg(c, 0); z_stream* z = make_stream(g); int r = inflateInit_(z, ZLIB_VERSION, (int)sizeof(z_stream)); to_guest(g, z); ret(c, (uint32_t)r); }
FN(z_inflateInit2) { uint32_t g = arg(c, 0); z_stream* z = make_stream(g); int r = inflateInit2_(z, (int)arg(c, 1), ZLIB_VERSION, (int)sizeof(z_stream)); to_guest(g, z); ret(c, (uint32_t)r); }
FN(z_inflate)      { uint32_t g = arg(c, 0); z_stream* z = host_stream(g); if (!z) { ret(c, (uint32_t)Z_STREAM_ERROR); return; }
                     to_host(g, z); int r = inflate(z, (int)arg(c, 1)); to_guest(g, z); ret(c, (uint32_t)r); }
FN(z_inflateEnd)   { uint32_t g = arg(c, 0); z_stream* z = host_stream(g); if (!z) { ret(c, (uint32_t)Z_STREAM_ERROR); return; }
                     int r = inflateEnd(z); delete z; g_streams.erase(g); ret(c, (uint32_t)r); }
FN(z_inflateReset) { uint32_t g = arg(c, 0); z_stream* z = host_stream(g); if (!z) { ret(c, (uint32_t)Z_STREAM_ERROR); return; }
                     int r = inflateReset(z); to_guest(g, z); ret(c, (uint32_t)r); }
FN(z_deflateInit2) { uint32_t g = arg(c, 0); z_stream* z = make_stream(g);          // (strm, level, method, windowBits, memLevel, strategy, version, size)
                     int r = deflateInit2_(z, (int)arg(c, 1), (int)arg(c, 2), (int)arg(c, 3), (int)arg(c, 4), (int)arg(c, 5), ZLIB_VERSION, (int)sizeof(z_stream));
                     to_guest(g, z); ret(c, (uint32_t)r); }
FN(z_deflate)      { uint32_t g = arg(c, 0); z_stream* z = host_stream(g); if (!z) { ret(c, (uint32_t)Z_STREAM_ERROR); return; }
                     to_host(g, z); int r = deflate(z, (int)arg(c, 1)); to_guest(g, z); ret(c, (uint32_t)r); }
FN(z_deflateEnd)   { uint32_t g = arg(c, 0); z_stream* z = host_stream(g); if (!z) { ret(c, (uint32_t)Z_STREAM_ERROR); return; }
                     int r = deflateEnd(z); delete z; g_streams.erase(g); ret(c, (uint32_t)r); }
FN(z_deflateReset) { uint32_t g = arg(c, 0); z_stream* z = host_stream(g); if (!z) { ret(c, (uint32_t)Z_STREAM_ERROR); return; }
                     int r = deflateReset(z); to_guest(g, z); ret(c, (uint32_t)r); }
FN(z_compress2)    { uint32_t lenp = arg(c, 1); uLongf len = rd32(lenp);            // guest uLongf is 4 bytes, host's is 8
                     int r = compress2((Bytef*)P(arg(c, 0)), &len, (const Bytef*)P(arg(c, 2)), arg(c, 3), (int)arg(c, 4)); wr32(lenp, (uint32_t)len); ret(c, (uint32_t)r); }
FN(z_uncompress)   { uint32_t lenp = arg(c, 1); uLongf len = rd32(lenp);
                     int r = uncompress((Bytef*)P(arg(c, 0)), &len, (const Bytef*)P(arg(c, 2)), arg(c, 3)); wr32(lenp, (uint32_t)len); ret(c, (uint32_t)r); }
FN(z_crc32)        { uint32_t buf = arg(c, 1); ret(c, (uint32_t)crc32(arg(c, 0), buf ? (const Bytef*)P(buf) : nullptr, arg(c, 2))); }

void register_zlib() {
    reg("_inflateInit_", z_inflateInit); reg("_inflateInit2_", z_inflateInit2); reg("_inflate", z_inflate); reg("_inflateEnd", z_inflateEnd);
    reg("_inflateReset", z_inflateReset); reg("_deflateInit2_", z_deflateInit2); reg("_deflate", z_deflate); reg("_deflateEnd", z_deflateEnd);
    reg("_deflateReset", z_deflateReset); reg("_compress2", z_compress2); reg("_uncompress", z_uncompress); reg("_crc32", z_crc32);
}
}
