// Apple Core Audio Format (CAF) reader + IMA4 (Apple "QuickTime IMA ADPCM") decoder. Header-only so it can be unit-tested on its own.
//
// CAF is big-endian: 'caff' header, then chunks {4cc type, i64 size, payload}. We use 'desc' (format), 'data' (audio) and 'pakt' (length).
// IMA4: every packet is 34 bytes per channel = 2-byte big-endian header (9-bit predictor in the top bits, 7-bit step index in the low
// bits) + 32 bytes = 64 four-bit samples, LOW nibble first. This matches FFmpeg's adpcm_ima_qt, which tests/caf_test.py compares against.
#pragma once
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace caf {
struct Format { double sampleRate = 0; char id[5] = {0}; uint32_t flags = 0, bytesPerPacket = 0, framesPerPacket = 0, channels = 0, bits = 0; };

inline std::vector<uint8_t> asc_from_cookie(const std::vector<uint8_t>& cookie) {
    const uint8_t* p = cookie.data(); const uint8_t* end = p + cookie.size();
    auto len = [&](const uint8_t*& q) { uint32_t n = 0; for (int i = 0; i < 4 && q < end; i++) { uint8_t b = *q++; n = n << 7 | (b & 0x7F); if (!(b & 0x80)) break; } return n; };
    while (p < end) {
        uint8_t tag = *p++; uint32_t n = len(p);
        if (tag == 0x03) {                                                                  // ES_ID(2), flags(1) [+dependsOn(2)] [+URL] [+OCR_ES_ID(2)]
            if (p + 3 > end) break; uint8_t fl = p[2]; p += 3;
            if (fl & 0x80) p += 2;
            if ((fl & 0x40) && p < end) p += 1 + *p;
            if (fl & 0x20) p += 2;
            continue;
        }
        if (tag == 0x04) { p += 13; continue; }                                             // objectType, streamType, bufferSize, max/avg bitrate
        if (tag == 0x05) { if (p + n <= end) return std::vector<uint8_t>(p, p + n); break; }
        p += n;
    }
    return cookie;
}

struct File {
    Format fmt; std::vector<uint8_t> audio;     // contents of the 'data' chunk without its 4-byte edit count
    int64_t validFrames = -1;                   // from 'pakt' when present (excludes priming/remainder frames)
    // Variable-size codecs (AAC): 'pakt' lists every packet's byte size (and frame count when framesPerPacket is 0) as BER varints,
    // 'kuki' is the codec's magic cookie (for AAC an MPEG-4 ES_Descriptor carrying the AudioSpecificConfig).
    int64_t numPackets = -1; int32_t primingFrames = 0, remainderFrames = 0;
    std::vector<uint32_t> pktOffset, pktSize, pktFrames;   // offsets are into `audio`; pktFrames only for variable-frame codecs
    std::vector<uint8_t> cookie;
    bool is(const char* four) const { return std::memcmp(fmt.id, four, 4) == 0; }

    static uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
    static int64_t be64(const uint8_t* p) { return (int64_t)((uint64_t)be32(p) << 32 | be32(p + 4)); }

    bool parse(const std::vector<uint8_t>& d) {
        if (d.size() < 8 || std::memcmp(d.data(), "caff", 4) != 0) return false;
        size_t off = 8; bool haveDesc = false, haveData = false;
        while (off + 12 <= d.size()) {
            const uint8_t* h = &d[off]; int64_t sz = be64(h + 4); const uint8_t* p = h + 12;
            if (sz < 0) sz = (int64_t)(d.size() - off - 12);                                   // size -1 on the last chunk means "to end of file"
            if (off + 12 + (size_t)sz > d.size()) sz = (int64_t)(d.size() - off - 12);
            if (!std::memcmp(h, "desc", 4) && sz >= 32) {
                uint64_t b = (uint64_t)be32(p) << 32 | be32(p + 4); std::memcpy(&fmt.sampleRate, &b, 8);
                std::memcpy(fmt.id, p + 8, 4); fmt.flags = be32(p + 12); fmt.bytesPerPacket = be32(p + 16);
                fmt.framesPerPacket = be32(p + 20); fmt.channels = be32(p + 24); fmt.bits = be32(p + 28); haveDesc = true;
            } else if (!std::memcmp(h, "data", 4) && sz >= 4) {
                audio.assign(p + 4, p + sz); haveData = true;
            } else if (!std::memcmp(h, "pakt", 4) && sz >= 24) {
                numPackets = be64(p); validFrames = be64(p + 8);                                // mNumberPackets, mNumberValidFrames
                primingFrames = (int32_t)be32(p + 16); remainderFrames = (int32_t)be32(p + 20);
                paktPayload.assign(p + 24, p + sz);
            } else if (!std::memcmp(h, "kuki", 4)) {
                cookie.assign(p, p + sz);
            }
            off += 12 + (size_t)sz;
        }
        if (!(haveDesc && haveData)) return false;
        return build_packet_table();
    }

    // AudioSpecificConfig out of the cookie (esds: ES_Descriptor 0x03 -> DecoderConfigDescriptor 0x04 -> DecoderSpecificInfo 0x05).
    // Returns the cookie unchanged if it does not look like an esds (some writers store the bare AudioSpecificConfig).
    std::vector<uint8_t> audio_specific_config() const { return asc_from_cookie(cookie); }
    size_t packet_count() const { return pktSize.size(); }

    // Decode to interleaved signed 16-bit PCM. Supports IMA4 and linear PCM (16-bit either endianness, 8-bit). Returns false for other codecs (e.g. AAC).
    bool decode_pcm16(std::vector<int16_t>& out) const {
        out.clear();
        if (is("ima4")) return decode_ima4(out);
        if (is("lpcm") && (fmt.bits == 16 || fmt.bits == 8)) {
            bool little = fmt.flags & 2;                                                        // kCAFLinearPCMFormatFlagIsLittleEndian
            if (fmt.bits == 8) { for (uint8_t b : audio) out.push_back((int16_t)(((int)b - 128) << 8)); return true; }
            for (size_t i = 0; i + 1 < audio.size(); i += 2) out.push_back(little ? (int16_t)(audio[i] | audio[i + 1] << 8) : (int16_t)(audio[i] << 8 | audio[i + 1]));
            return true;
        }
        return false;
    }

    int64_t length_frames() const {
        if (validFrames >= 0) return validFrames;
        if (is("ima4") && fmt.bytesPerPacket) return (int64_t)(audio.size() / fmt.bytesPerPacket) * fmt.framesPerPacket;
        if (is("lpcm") && fmt.bits) return (int64_t)audio.size() / (fmt.channels * (fmt.bits / 8));
        return 0;
    }

private:
    std::vector<uint8_t> paktPayload;
    // Fill pktOffset/pktSize(/pktFrames). Constant-size codecs (IMA4, PCM) get the table computed from bytesPerPacket.
    bool build_packet_table() {
        pktOffset.clear(); pktSize.clear(); pktFrames.clear();
        if (fmt.bytesPerPacket) {
            size_t n = audio.size() / fmt.bytesPerPacket;
            for (size_t i = 0; i < n; i++) { pktOffset.push_back((uint32_t)(i * fmt.bytesPerPacket)); pktSize.push_back(fmt.bytesPerPacket); }
            return true;
        }
        if (numPackets < 0) return false;                                                       // variable size but no packet table
        const uint8_t* q = paktPayload.data(); const uint8_t* end = q + paktPayload.size();
        auto ber = [&](uint32_t& v) { v = 0; for (int i = 0; i < 5; i++) { if (q >= end) return false; uint8_t b = *q++; v = v << 7 | (b & 0x7F); if (!(b & 0x80)) return true; } return false; };
        uint64_t off = 0;
        for (int64_t i = 0; i < numPackets; i++) {
            uint32_t sz, fr = fmt.framesPerPacket;
            if (!ber(sz)) return false;
            if (!fmt.framesPerPacket && !ber(fr)) return false;
            if (off + sz > audio.size()) return false;
            pktOffset.push_back((uint32_t)off); pktSize.push_back(sz); if (!fmt.framesPerPacket) pktFrames.push_back(fr);
            off += sz;
        }
        return true;
    }
    static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
    bool decode_ima4(std::vector<int16_t>& out) const {
        static const int16_t kStep[89] = {7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,73,80,88,97,107,118,130,143,157,173,190,209,230,253,279,307,337,371,408,449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,1878,2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,22385,24623,27086,29794,32767};
        static const int8_t kIdx[8] = {-1, -1, -1, -1, 2, 4, 6, 8};
        const uint32_t ch = fmt.channels ? fmt.channels : 1, ppc = 34, frames = 64;
        size_t packets = audio.size() / (ppc * ch);
        out.assign(packets * frames * ch, 0);
        // The 9-bit header predictor holds only the TOP bits of the true running predictor. The decoder therefore keeps its own running
        // state across packets and resynchronises from the header only when the header disagrees (different step index, or predictors
        // differing by 128 or more). Resetting at every packet would throw away up to 127 units of precision each time.
        std::vector<int> predState(ch, 0), idxState(ch, 0);
        for (size_t p = 0; p < packets; p++)
            for (uint32_t c = 0; c < ch; c++) {
                const uint8_t* s = &audio[(p * ch + c) * ppc];
                int hdr = s[0] << 8 | s[1];
                int hpred = (int16_t)(hdr & 0xFF80), hidx = hdr & 0x7F; if (hidx > 88) hidx = 88;
                int pred = predState[c], idx = idxState[c];
                if (!(hidx == idx && std::abs(hpred - pred) <= 0x7F)) { pred = hpred; idx = hidx; }
                for (int i = 0; i < 32; i++)
                    for (int nib = 0; nib < 2; nib++) {                                         // low nibble first
                        int n = nib ? (s[2 + i] >> 4) : (s[2 + i] & 15), step = kStep[idx], diff = step >> 3;
                        if (n & 1) diff += step >> 2; if (n & 2) diff += step >> 1; if (n & 4) diff += step;
                        pred = clampi(pred + ((n & 8) ? -diff : diff), -32768, 32767);
                        idx = clampi(idx + kIdx[n & 7], 0, 88);
                        out[(p * frames + (size_t)i * 2 + nib) * ch + c] = (int16_t)pred;
                    }
                predState[c] = pred; idxState[c] = idx;
            }
        return true;
    }
};
}
