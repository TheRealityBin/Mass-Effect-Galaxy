// CoreAudio ExtAudioFile* -> host decoding (caf.h). Sound effects and voice are CAF/IMA4; they are decoded to 16-bit PCM on first read.
//
// Music (14 MUS_* tracks, CAF/AAC) goes through AudioFile* + AudioQueue*, decoded by an AudioDecoder (audio_decoder.h; FFmpeg today).
// ExtAudioFile* still handles only IMA4/PCM (the game never opens AAC through it).
#include "objc_internal.h"
#include "caf.h"
#include "audio_decoder.h"
#include <algorithm>
#include <cmath>
#include <deque>
#include <memory>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>

using namespace megrt;

namespace hle {
namespace {
constexpr uint32_t kNoErr = 0, kFnfErr = (uint32_t)-43, kUnsupportedFormat = 0x666D743F /* 'fmt?' */, kUnsupportedProperty = 0x7074793F /* 'pty?' */;
constexpr uint32_t kFmtFile = 0x66666D74 /* 'ffmt' */, kFmtClient = 0x63666D74 /* 'cfmt' */, kLenFrames = 0x2366726D /* '#frm' */;
constexpr uint32_t kIma4 = 0x696D6134 /* 'ima4' */, kLpcm = 0x6C70636D /* 'lpcm' */;

struct ExtFile {
    caf::File f; std::vector<int16_t> pcm; bool decoded = false; size_t pos = 0;   // pos is in frames
    uint32_t clientBits = 16, clientChannels = 0; double clientRate = 0;
};
std::map<uint32_t, ExtFile*> g_ext;
uint32_t g_nextToken = 0xA2000001u;

uint32_t fourcc(const char* s) { return (uint32_t)(uint8_t)s[0] << 24 | (uint32_t)(uint8_t)s[1] << 16 | (uint32_t)(uint8_t)s[2] << 8 | (uint8_t)s[3]; }
void write_asbd(uint32_t out, double rate, uint32_t id, uint32_t flags, uint32_t bytesPerPacket, uint32_t framesPerPacket, uint32_t bytesPerFrame, uint32_t ch, uint32_t bits) {
    uint64_t b; std::memcpy(&b, &rate, 8); wr32(out, (uint32_t)b); wr32(out + 4, (uint32_t)(b >> 32));
    wr32(out + 8, id); wr32(out + 12, flags); wr32(out + 16, bytesPerPacket); wr32(out + 20, framesPerPacket);
    wr32(out + 24, bytesPerFrame); wr32(out + 28, ch); wr32(out + 32, bits); wr32(out + 36, 0);
}
ExtFile* get(uint32_t tok) { auto it = g_ext.find(tok); return it == g_ext.end() ? nullptr : it->second; }
bool ensure_decoded(ExtFile* e) {
    if (e->decoded) return true;
    if (!e->f.decode_pcm16(e->pcm)) return false;
    e->decoded = true; return true;
}

#define FN(n) void n(Cpu* c)
FN(ea_open) {                                                    // ExtAudioFileOpenURL(CFURLRef url, ExtAudioFileRef* out)
    HostObj* u = obj_of(arg(c, 0)); std::string path = u ? host_path(u->str) : std::string();
    std::ifstream in(path, std::ios::binary); if (!in) { std::fprintf(stderr, "[audio] cannot open '%s'\n", path.c_str()); ret(c, kFnfErr); return; }
    std::vector<uint8_t> d((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    auto* e = new ExtFile;
    if (!e->f.parse(d)) { delete e; std::fprintf(stderr, "[audio] '%s' is not a readable CAF file\n", path.c_str()); ret(c, kUnsupportedFormat); return; }
    if (!e->f.is("ima4") && !e->f.is("lpcm")) {
        static int warned = 0; if (warned++ < 3) std::fprintf(stderr, "[audio] '%s': codec '%s' is not supported yet (only IMA4 and PCM) -> silent\n", path.c_str(), e->f.fmt.id);
        delete e; ret(c, kUnsupportedFormat); return;
    }
    e->clientChannels = e->f.fmt.channels; e->clientRate = e->f.fmt.sampleRate;
    uint32_t tok = g_nextToken++; g_ext[tok] = e; wr32(arg(c, 1), tok); ret(c, kNoErr);
}
FN(ea_getProperty) {                                             // (ref, propertyID, UInt32* ioSize, void* out)
    ExtFile* e = get(arg(c, 0)); if (!e) { ret(c, kUnsupportedProperty); return; }
    uint32_t id = arg(c, 1), sizep = arg(c, 2), out = arg(c, 3);
    if (id == kFmtFile) {
        uint32_t fid = fourcc(e->f.fmt.id), flags = e->f.fmt.flags;
        write_asbd(out, e->f.fmt.sampleRate, fid, flags, e->f.fmt.bytesPerPacket, e->f.fmt.framesPerPacket, fid == kLpcm ? e->f.fmt.bytesPerPacket : 0, e->f.fmt.channels, e->f.fmt.bits);
        wr32(sizep, 40); ret(c, kNoErr);
    } else if (id == kFmtClient) {
        write_asbd(out, e->clientRate, kLpcm, 0xC /* signed int | packed */, 2 * e->clientChannels, 1, 2 * e->clientChannels, e->clientChannels, e->clientBits);
        wr32(sizep, 40); ret(c, kNoErr);
    } else if (id == kLenFrames) {
        int64_t n = e->f.length_frames(); wr32(out, (uint32_t)n); wr32(out + 4, (uint32_t)((uint64_t)n >> 32)); wr32(sizep, 8); ret(c, kNoErr);
    } else {
        static int warned = 0; if (warned++ < 5) std::fprintf(stderr, "[audio] ExtAudioFileGetProperty: unhandled property 0x%08x\n", id);
        ret(c, kUnsupportedProperty);
    }
}
FN(ea_setProperty) {                                             // (ref, propertyID, UInt32 size, const void* data)
    ExtFile* e = get(arg(c, 0)); if (!e) { ret(c, kUnsupportedProperty); return; }
    if (arg(c, 1) == kFmtClient && arg(c, 2) >= 36) {
        uint32_t p = arg(c, 3); uint64_t b = (uint64_t)rd32(p + 4) << 32 | rd32(p); double rate; std::memcpy(&rate, &b, 8);
        uint32_t id = rd32(p + 8), ch = rd32(p + 28), bits = rd32(p + 32);
        if (id != kLpcm || bits != 16 || ch != e->f.fmt.channels || (rate != 0 && rate != e->f.fmt.sampleRate))
            std::fprintf(stderr, "[audio] WARNING: client format (rate %g, %u ch, %u bit, id 0x%x) differs from what is supported (16-bit PCM at the file's rate/channels); output will not be converted\n", rate, ch, bits, id);
        e->clientChannels = ch ? ch : e->f.fmt.channels; e->clientBits = bits; if (rate > 0) e->clientRate = rate;
        ret(c, kNoErr);
    } else {
        static int warned = 0; if (warned++ < 5) std::fprintf(stderr, "[audio] ExtAudioFileSetProperty: unhandled property 0x%08x\n", arg(c, 1));
        ret(c, kNoErr);
    }
}
FN(ea_read) {                                                    // (ref, UInt32* ioNumberFrames, AudioBufferList* ioData)
    ExtFile* e = get(arg(c, 0)); if (!e || !ensure_decoded(e)) { ret(c, kUnsupportedFormat); return; }
    uint32_t nfp = arg(c, 1), list = arg(c, 2), want = rd32(nfp); uint32_t ch = e->f.fmt.channels ? e->f.fmt.channels : 1;
    if (rd32(list) != 1) { static bool w = false; if (!w) { w = true; std::fprintf(stderr, "[audio] WARNING: non-interleaved AudioBufferList (%u buffers) is not supported\n", rd32(list)); } }
    uint32_t cap = rd32(list + 8), dst = rd32(list + 12);
    size_t total = e->pcm.size() / ch, avail = total > e->pos ? total - e->pos : 0;
    size_t n = std::min<size_t>({(size_t)want, avail, (size_t)cap / (2 * ch)});
    if (n && dst) std::memcpy(P(dst), &e->pcm[e->pos * ch], n * ch * 2);
    e->pos += n; wr32(nfp, (uint32_t)n); wr32(list + 8, (uint32_t)(n * ch * 2)); ret(c, kNoErr);
}
FN(ea_dispose) { auto it = g_ext.find(arg(c, 0)); if (it != g_ext.end()) { delete it->second; g_ext.erase(it); } ret(c, kNoErr); }
// ---- AudioFile*: the streaming path's file side (music). Read-only; packets are returned exactly as stored. ----------------------
// The game (Platform audio stream module, 0x2d8200-0x2d8900) asks for 'dfmt', 'pkub', 'mgic' (info + data), 'pnfo' and 'pcnt', then calls
// AudioFileReadPackets from its queue callback. There is no AudioFileClose import: the game never closes, so file data is cached per path.
constexpr uint32_t kDfmt = 0x64666D74, kPkub = 0x706B7562, kPsze = 0x7073697A, kMgic = 0x6D676963, kPnfo = 0x706E666F, kPcnt = 0x70636E74,
                   kBcnt = 0x62636E74, kEdur = 0x65647572, kAqmc = 0x61716D63, kBadFile = 0x7768743F /* 'wht?' */, kEof = (uint32_t)-39;
struct AFile { std::shared_ptr<caf::File> f; std::string path; uint32_t maxPacket = 0; };
std::map<uint32_t, AFile> g_af;
std::map<std::string, std::shared_ptr<caf::File>> g_afCache;
uint32_t g_nextAf = 0xA4000001u;

FN(af_open) {                                                    // AudioFileOpenURL(CFURLRef, SInt8 permissions, AudioFileTypeID hint, AudioFileID* out)
    HostObj* u = obj_of(arg(c, 0)); std::string path = u ? u->str : std::string("?");
    auto& cached = g_afCache[path];
    if (!cached) {
        std::ifstream in(host_path(path), std::ios::binary);
        if (!in) { std::fprintf(stderr, "[audio] AudioFileOpenURL('%s'): not found\n", path.c_str()); g_afCache.erase(path); ret(c, kFnfErr); return; }
        std::vector<uint8_t> d((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        auto f = std::make_shared<caf::File>();
        if (!f->parse(d)) { std::fprintf(stderr, "[audio] AudioFileOpenURL('%s'): not a readable CAF file\n", path.c_str()); g_afCache.erase(path); ret(c, kBadFile); return; }
        cached = f;
    }
    AFile af; af.f = cached; af.path = path;
    for (uint32_t s : af.f->pktSize) af.maxPacket = std::max(af.maxPacket, s);
    uint32_t id = g_nextAf++; g_af[id] = af; wr32(arg(c, 3), id);
    static int n = 0; if (n++ < 40) std::fprintf(stderr, "[audio] AudioFileOpenURL('%s') codec '%s', %zu packets -> file 0x%08x\n", path.c_str(), af.f->fmt.id, af.f->packet_count(), id);
    ret(c, kNoErr);
}
static bool af_prop_size(AFile& a, uint32_t id, uint32_t& size) {
    switch (id) {
    case kDfmt: size = 40; return true;
    case kPkub: case kPsze: size = 4; return true;
    case kMgic: size = (uint32_t)a.f->cookie.size(); return !a.f->cookie.empty();
    case kPnfo: size = 16; return true;
    case kPcnt: case kBcnt: case kEdur: size = 8; return true;
    }
    return false;
}
FN(af_getPropertyInfo) {                                         // (AudioFileID, propertyID, UInt32* outDataSize, UInt32* isWritable)
    auto it = g_af.find(arg(c, 0)); if (it == g_af.end()) { ret(c, kBadFile); return; }
    uint32_t size = 0, id = arg(c, 1);
    if (!af_prop_size(it->second, id, size)) { ret(c, kUnsupportedProperty); return; }
    if (arg(c, 2)) wr32(arg(c, 2), size); if (arg(c, 3)) wr32(arg(c, 3), 0); ret(c, kNoErr);
}
FN(af_getProperty) {                                             // (AudioFileID, propertyID, UInt32* ioDataSize, void* outData)
    auto it = g_af.find(arg(c, 0)); if (it == g_af.end()) { ret(c, kBadFile); return; }
    AFile& a = it->second; const caf::File& f = *a.f; uint32_t id = arg(c, 1), sizep = arg(c, 2), out = arg(c, 3), size = 0;
    if (!af_prop_size(a, id, size)) {
        static int w = 0; if (w++ < 10) std::fprintf(stderr, "[audio] AudioFileGetProperty: unhandled property '%c%c%c%c'\n", id >> 24, id >> 16 & 255, id >> 8 & 255, id & 255);
        ret(c, kUnsupportedProperty); return;
    }
    if (rd32(sizep) < size) { ret(c, 0x2173697A /* '!siz' */); return; }
    auto w64 = [&](uint32_t at, int64_t v) { wr32(at, (uint32_t)v); wr32(at + 4, (uint32_t)((uint64_t)v >> 32)); };
    switch (id) {
    case kDfmt: { uint32_t fid = fourcc(f.fmt.id); write_asbd(out, f.fmt.sampleRate, fid, f.fmt.flags, f.fmt.bytesPerPacket, f.fmt.framesPerPacket, fid == kLpcm ? f.fmt.bytesPerPacket : 0, f.fmt.channels, f.fmt.bits); break; }
    case kPkub: case kPsze: wr32(out, a.maxPacket); break;
    case kMgic: std::memcpy(P(out), f.cookie.data(), size); break;
    case kPnfo: w64(out, f.validFrames >= 0 ? f.validFrames : f.length_frames()); wr32(out + 8, (uint32_t)f.primingFrames); wr32(out + 12, (uint32_t)f.remainderFrames); break;
    case kPcnt: w64(out, (int64_t)f.packet_count()); break;
    case kBcnt: w64(out, (int64_t)f.audio.size()); break;
    case kEdur: { double dur = f.fmt.sampleRate > 0 ? (double)f.length_frames() / f.fmt.sampleRate : 0; uint64_t b; std::memcpy(&b, &dur, 8); w64(out, (int64_t)b); break; }
    }
    wr32(sizep, size); ret(c, kNoErr);
}
// AudioFileReadPackets(AudioFileID, Boolean useCache, UInt32* outNumBytes, AudioStreamPacketDescription* outDescs, SInt64 startPacket,
//                      UInt32* ioNumPackets, void* outBuffer).  The SInt64 is in stack words 0-1 (args 4-5); descriptions are 16 bytes
//                      {SInt64 mStartOffset (relative to outBuffer); UInt32 mVariableFramesInPacket; UInt32 mDataByteSize}.
FN(af_readPackets) {
    auto it = g_af.find(arg(c, 0)); if (it == g_af.end()) { ret(c, kBadFile); return; }
    const caf::File& f = *it->second.f;
    uint32_t outBytes = arg(c, 2), descs = arg(c, 3), nump = arg(c, 6), buf = arg(c, 7);
    int64_t start = (int64_t)arg64(c, 4); uint32_t want = rd32(nump), total = (uint32_t)f.packet_count();
    uint32_t n = start < 0 || start >= total ? 0 : std::min<uint32_t>(want, total - (uint32_t)start), off = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t k = (uint32_t)start + i, sz = f.pktSize[k];
        if (buf) std::memcpy(P(buf + off), &f.audio[f.pktOffset[k]], sz);
        if (descs) { uint32_t d = descs + 16 * i; wr32(d, off); wr32(d + 4, 0); wr32(d + 8, f.pktFrames.empty() ? 0 : f.pktFrames[k]); wr32(d + 12, sz); }
        off += sz;
    }
    if (outBytes) wr32(outBytes, off); wr32(nump, n);
    ret(c, kNoErr);                                              // end of file: 0 packets, noErr (the game tests the packet count)
}

// ---- AudioQueue*: output queues (music). ------------------------------------------------------------------------------------
// The queue decodes each buffer when it is enqueued (packets are copied then, as Core Audio does), trims the frames the game asks it to
// trim (AAC priming on the first buffer, remainder on the last), and hands the PCM to an OpenAL streaming source. A buffer is "consumed"
// when its audio has played: by OpenAL's processed count with --realtime, otherwise by the run loop's virtual clock. The game's callback
// AudioQueueOutputCallback(userData, queue, buffer) is then invoked from the run loop (aq_tick), never from inside another HLE call.
// AudioQueueBuffer (28 bytes, as the game uses it): +0 capacity, +4 mAudioData, +8 mAudioDataByteSize, +0xc mUserData,
//                                                  +0x10 mPacketDescriptionCapacity, +0x14 mPacketDescriptions, +0x18 mPacketDescriptionCount.
struct Pending { uint32_t buf; size_t frames; };
struct Queue {
    uint32_t id = 0, callback = 0, userData = 0; double rate = 0; uint32_t codec = 0; unsigned ch = 2;
    std::vector<uint8_t> cookie; std::unique_ptr<AudioDecoder> dec; bool decTried = false;
    std::vector<uint32_t> buffers; std::deque<Pending> pending;
    bool running = false, disposed = false, stopWhenDrained = false; float volume = 1.0f; double cursor = 0;   // cursor: virtual time the front buffer started
    uint32_t alSrc = 0; size_t alChunks = 0;                    // chunks pushed to OpenAL and not yet reaped (one per enqueued buffer)
    uint64_t framesOut = 0, callbacks = 0;
};
std::map<uint32_t, Queue*> g_aq;
bool g_aqInterrupted = false;                                   // an audio-session interruption (a movie) is in progress
uint32_t g_nextAq = 0xA5000001u; double g_aqNow = 0; bool g_aqInTick = false;
Queue* aq(uint32_t id) { auto i = g_aq.find(id); return i == g_aq.end() || i->second->disposed ? nullptr : i->second; }

static void aq_free(Queue* q) {
    al_stream_free(q->alSrc);
    for (uint32_t b : q->buffers) { if (uint32_t d = rd32(b + 4)) gfree(d); gfree(b); }
    std::fprintf(stderr, "[audio] queue 0x%08x disposed (%llu frames played, %llu callbacks)\n", q->id, (unsigned long long)q->framesOut, (unsigned long long)q->callbacks);
    delete q;
}
FN(aq_newOutput) {                                               // (const ASBD* format, callback, userData, CFRunLoopRef, CFStringRef mode, UInt32 flags, AudioQueueRef* out)
    uint32_t fmt = arg(c, 0); uint64_t b = (uint64_t)rd32(fmt + 4) << 32 | rd32(fmt); double rate; std::memcpy(&rate, &b, 8);
    auto* q = new Queue; q->id = g_nextAq++; q->rate = rate; q->codec = rd32(fmt + 8); q->ch = rd32(fmt + 28) ? rd32(fmt + 28) : 2;
    q->callback = arg(c, 1); q->userData = arg(c, 2); q->cursor = g_aqNow;
    g_aq[q->id] = q; wr32(arg(c, 6), q->id);
    std::fprintf(stderr, "[audio] AudioQueueNewOutput: %.0f Hz, %u ch, codec 0x%08x -> queue 0x%08x (decoder: %s)\n", rate, q->ch, q->codec, q->id, audio_decoder_backend());
    ret(c, kNoErr);
}
FN(aq_allocateBuffer) {                                          // (AudioQueueRef, UInt32 capacity, AudioQueueBufferRef* out)
    Queue* q = aq(arg(c, 0)); if (!q) { ret(c, (uint32_t)-66687 /* kAudioQueueErr_InvalidQueue */); return; }
    uint32_t cap = arg(c, 1), b = gmalloc(28), d = gmalloc(cap ? cap : 1);
    if (!b || !d) { ret(c, (uint32_t)-108); return; }
    std::memset(P(b), 0, 28); wr32(b, cap); wr32(b + 4, d);
    q->buffers.push_back(b); wr32(arg(c, 2), b); ret(c, kNoErr);
}
FN(aq_setProperty) {                                             // (AudioQueueRef, propertyID, const void* data, UInt32 size)
    Queue* q = aq(arg(c, 0)); if (!q) { ret(c, (uint32_t)-66687); return; }
    if (arg(c, 1) == kAqmc) { q->cookie.assign(P(arg(c, 2)), P(arg(c, 2)) + arg(c, 3)); q->decTried = false; q->dec.reset(); }
    ret(c, kNoErr);
}
FN(aq_setParameter) {                                            // (AudioQueueRef, paramID, Float32 value): 1 = kAudioQueueParam_Volume
    Queue* q = aq(arg(c, 0)); if (!q) { ret(c, (uint32_t)-66687); return; }
    if (arg(c, 1) == 1) { q->volume = argf(c, 2); al_stream_gain(q->alSrc, q->volume); }
    ret(c, kNoErr);
}
// (queue, buffer, numPacketDescs, descs, UInt32 trimStart, UInt32 trimEnd, numParamValues, paramValues, startTime, outActualStartTime)
FN(aq_enqueue) {
    Queue* q = aq(arg(c, 0)); if (!q) { ret(c, (uint32_t)-66687); return; }
    uint32_t b = arg(c, 1), nd = arg(c, 2), descs = arg(c, 3), trimA = arg(c, 4), trimB = arg(c, 5);
    uint32_t data = rd32(b + 4), bytes = rd32(b + 8);
    if (!q->decTried) {
        q->decTried = true;
        q->dec = make_audio_decoder(q->codec, q->rate, q->ch, caf::asc_from_cookie(q->cookie));
        if (!q->dec) std::fprintf(stderr, "[audio] queue 0x%08x: no decoder for codec 0x%08x -> this stream keeps time but is silent\n", q->id, q->codec);
        if (!q->alSrc) { q->alSrc = al_stream_new(); al_stream_gain(q->alSrc, q->volume); }
        std::fprintf(stderr, "[audio] queue 0x%08x output: %s\n", q->id, q->alSrc ? "OpenAL streaming source" : "none (no OpenAL context) -> keeps time silently");
    }
    std::vector<float> pcm; size_t frames = 0;
    if (q->dec) {
        for (uint32_t i = 0; i < nd; i++) {
            uint32_t d = descs + 16 * i, off = rd32(d), sz = rd32(d + 12);
            if (off + sz > bytes || !q->dec->decode((const uint8_t*)P(data + off), sz, pcm)) { std::fprintf(stderr, "[audio] queue 0x%08x: decode error in packet %u\n", q->id, i); break; }
        }
        frames = pcm.size() / q->ch;
    } else frames = (size_t)nd * 1024;                           // silent fallback: still consume time (AAC = 1024 frames per packet)
    size_t a = std::min<size_t>(trimA, frames), e = frames - std::min<size_t>(trimB, frames - a);
    frames = e - a;
    if (q->alSrc && frames) {
        std::vector<int16_t> s16(frames * q->ch);
        for (size_t i = 0; i < s16.size(); i++) { float v = pcm[a * q->ch + i] * 32768.0f; s16[i] = (int16_t)(v >= 32767.0f ? 32767 : v <= -32768.0f ? -32768 : std::lrint(v)); }
        if (al_stream_push(q->alSrc, s16.data(), frames, q->ch, (unsigned)q->rate)) q->alChunks++;
    }
    if (const char* dir = std::getenv("MEG_AQ_DUMP")) {          // debug: append the exact PCM this queue outputs (float32, interleaved) for tests/aq_dump_check.py
        if (frames) { std::string fn = std::string(dir) + "/queue_" + std::to_string(q->id - 0xA5000000u) + ".f32";
            if (FILE* o = std::fopen(fn.c_str(), "ab")) { if (q->dec) std::fwrite(&pcm[a * q->ch], 4, frames * q->ch, o); std::fclose(o); } }
    }
    if (q->pending.empty() && q->running) q->cursor = std::max(q->cursor, g_aqNow);
    q->pending.push_back({b, frames});
    ret(c, kNoErr);
}
FN(aq_start) {                                                   // (AudioQueueRef, const AudioTimeStamp* startTime)
    Queue* q = aq(arg(c, 0)); if (!q) { ret(c, (uint32_t)-66687); return; }
    q->running = true; q->stopWhenDrained = false; q->cursor = g_aqNow;
    std::fprintf(stderr, "[audio] queue 0x%08x started with %zu buffers queued\n", q->id, q->pending.size());
    ret(c, kNoErr);
}
FN(aq_stop) {                                                    // (AudioQueueRef, Boolean immediate)
    Queue* q = aq(arg(c, 0)); if (!q) { ret(c, (uint32_t)-66687); return; }
    if (arg(c, 1) & 0xFF) { q->running = false; q->pending.clear(); al_stream_free(q->alSrc); q->alSrc = 0; q->alChunks = 0; q->decTried = false; if (q->dec) q->dec->reset(); }
    else q->stopWhenDrained = true;                              // asynchronous: play what is queued, then stop
    ret(c, kNoErr);
}
FN(aq_dispose) {                                                 // (AudioQueueRef, Boolean immediate). Legal from inside the queue's own callback.
    auto it = g_aq.find(arg(c, 0)); if (it == g_aq.end() || it->second->disposed) { ret(c, (uint32_t)-66687); return; }
    Queue* q = it->second; q->disposed = true; q->running = false; q->pending.clear();
    if (!g_aqInTick) { g_aq.erase(it); aq_free(q); }             // otherwise aq_tick frees it after the callback returns
    ret(c, kNoErr);
}
}  // namespace

// Called by the run loop after each timer firing: retire played buffers and call the game back so it refills them.
void aq_tick(Cpu* c, double vnow) {
    if (g_aqInterrupted) { for (auto& kv : g_aq) kv.second->cursor = vnow; g_aqNow = vnow; return; }   // paused: no time passes for the queues
    g_aqNow = vnow;
    std::vector<uint32_t> ids; for (auto& kv : g_aq) ids.push_back(kv.first);
    for (uint32_t id : ids) {
        auto it = g_aq.find(id); if (it == g_aq.end()) continue; Queue* q = it->second;
        if (!q->disposed && q->running) {
            bool useAl = g_realtime && q->alSrc;
            int finished = useAl ? al_stream_reap(q->alSrc) : 0;
            if (!useAl && q->alSrc) al_stream_reap(q->alSrc);  // keep OpenAL's queue from growing in virtual time
            for (int guard = 0; guard < 64 && !q->disposed && q->running && !q->pending.empty(); guard++) {
                Pending p = q->pending.front();
                if (useAl) { if (finished <= 0) break; finished--; }
                else { double end = q->cursor + (double)p.frames / q->rate; if (vnow < end) break; q->cursor = end; }
                q->pending.pop_front(); q->framesOut += p.frames; q->callbacks++;
                if (q->stopWhenDrained && q->pending.empty()) q->running = false;
                if (q->callback) { g_aqInTick = true; call_guest(c, q->callback, q->userData, q->id, p.buf); g_aqInTick = false; }
            }
        }
        if (q->disposed) { g_aq.erase(id); aq_free(q); }
    }
}

// ---- AudioSession: the interruption listener -----------------------------------------------------------------------------------------
// AudioSessionInitialize(runLoop, mode, AudioSessionInterruptionListener, userData). On iPhone OS 2 a playing movie interrupted the app's
// session; the game's listener (BWAudioSession::AudioSessionILCallback) then deactivates the session and suspends its OpenAL context
// (state 1 = kAudioSessionBeginInterruption), and restores both afterwards (0 = kAudioSessionEndInterruption). The game relies on this to
// silence the menu music under the Extras trailer. Queues pause meanwhile and resume where they were.
uint32_t g_sessListener = 0, g_sessUser = 0;
FN(as_initialize) { g_sessListener = arg(c, 2); g_sessUser = arg(c, 3); ret(c, kNoErr); }
void audio_interruption(Cpu* c, bool begin) {
    if (begin == g_aqInterrupted) return;
    std::fprintf(stderr, "[audio] session interruption %s (a movie %s)\n", begin ? "begins" : "ends", begin ? "starts" : "ended");
    if (begin) { g_aqInterrupted = true; for (auto& kv : g_aq) al_stream_pause(kv.second->alSrc, true); }
    if (g_sessListener) call_guest(c, g_sessListener, g_sessUser, begin ? 1u : 0u);
    if (!begin) { g_aqInterrupted = false; for (auto& kv : g_aq) { kv.second->cursor = g_aqNow; al_stream_pause(kv.second->alSrc, false); } }
}

void register_coreaudio() {
    reg("_AudioSessionInitialize", as_initialize);
    reg("_ExtAudioFileOpenURL", ea_open); reg("_ExtAudioFileGetProperty", ea_getProperty); reg("_ExtAudioFileSetProperty", ea_setProperty);
    reg("_AudioFileOpenURL", af_open); reg("_AudioFileGetProperty", af_getProperty); reg("_AudioFileGetPropertyInfo", af_getPropertyInfo); reg("_AudioFileReadPackets", af_readPackets);
    reg("_AudioQueueNewOutput", aq_newOutput); reg("_AudioQueueAllocateBuffer", aq_allocateBuffer); reg("_AudioQueueSetProperty", aq_setProperty);
    reg("_AudioQueueSetParameter", aq_setParameter); reg("_AudioQueueEnqueueBufferWithParameters", aq_enqueue); reg("_AudioQueueStart", aq_start);
    reg("_AudioQueueStop", aq_stop); reg("_AudioQueueDispose", aq_dispose);
    reg("_ExtAudioFileRead", ea_read); reg("_ExtAudioFileDispose", ea_dispose);
}
}
