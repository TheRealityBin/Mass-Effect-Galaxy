// OpenAL -> host OpenAL (OpenAL Soft), loaded at run time so there is no link-time dependency.
//
// * The game imports 34 AL/ALC functions; they map 1:1. Device and context handles are opaque 32-bit tokens handed to the guest.
// * Object names (sources, buffers) are host names passed straight through.
// * alcGetProcAddress returns NULL on purpose: the game probes Apple's alBufferDataStatic extension and falls back to alBufferData.
// * If no audio device can be opened (headless machine) we retry with OpenAL Soft's "null" driver so audio state still works.
#include "hle.h"
#include <SDL.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <map>
#include <vector>

using namespace megrt;
#ifdef _WIN32
static int setenv(const char* k, const char* v, int) { return _putenv_s(k, v); }   // MSVC has no setenv
#endif

namespace hle {
typedef int ALenum, ALint, ALsizei; typedef unsigned int ALuint; typedef float ALfloat; typedef char ALboolean, ALCboolean; typedef int ALCenum, ALCint;
typedef void ALCdevice; typedef void ALCcontext;

#define AL_FUNCS(X) \
    X(void, alBufferData, (ALuint, ALenum, const void*, ALsizei, ALsizei)) X(void, alDeleteBuffers, (ALsizei, const ALuint*)) \
    X(void, alDeleteSources, (ALsizei, const ALuint*)) X(void, alDistanceModel, (ALenum)) X(void, alEnable, (ALenum)) \
    X(void, alGenBuffers, (ALsizei, ALuint*)) X(void, alGenSources, (ALsizei, ALuint*)) X(void, alGetBufferi, (ALuint, ALenum, ALint*)) \
    X(ALenum, alGetError, ()) X(void, alGetListener3f, (ALenum, ALfloat*, ALfloat*, ALfloat*)) X(void, alGetListenerf, (ALenum, ALfloat*)) \
    X(void, alGetListeneri, (ALenum, ALint*)) X(void, alGetSourcef, (ALuint, ALenum, ALfloat*)) X(void, alGetSourcefv, (ALuint, ALenum, ALfloat*)) \
    X(void, alGetSourcei, (ALuint, ALenum, ALint*)) X(const char*, alGetString, (ALenum)) X(ALboolean, alIsBuffer, (ALuint)) \
    X(void, alListener3f, (ALenum, ALfloat, ALfloat, ALfloat)) X(void, alListenerf, (ALenum, ALfloat)) \
    X(void, alSource3f, (ALuint, ALenum, ALfloat, ALfloat, ALfloat)) X(void, alSourcePlay, (ALuint)) X(void, alSourceStop, (ALuint)) \
    X(void, alSourcef, (ALuint, ALenum, ALfloat)) X(void, alSourcefv, (ALuint, ALenum, const ALfloat*)) X(void, alSourcei, (ALuint, ALenum, ALint)) \
    X(ALCdevice*, alcOpenDevice, (const char*)) X(ALCboolean, alcCloseDevice, (ALCdevice*)) \
    X(ALCcontext*, alcCreateContext, (ALCdevice*, const ALCint*)) X(void, alcDestroyContext, (ALCcontext*)) \
    X(ALCboolean, alcMakeContextCurrent, (ALCcontext*)) X(ALCcontext*, alcGetCurrentContext, ()) \
    X(void, alcProcessContext, (ALCcontext*)) X(void, alcSuspendContext, (ALCcontext*))
#define X(ret, name, args) static ret (*p_##name) args = nullptr;
AL_FUNCS(X)
#undef X

static void (*p_alSourceQueueBuffers)(ALuint, ALsizei, const ALuint*) = nullptr;
static void (*p_alSourcePause)(ALuint) = nullptr;
static void (*p_alSourceUnqueueBuffers)(ALuint, ALsizei, ALuint*) = nullptr;
static bool g_alTried = false, g_alOk = false;
bool g_alRequested = true;                         // runner --no-audio
static std::vector<void*> g_alHandles;             // guest token -> host device/context pointer
static uint32_t tok(void* p) { if (!p) return 0; g_alHandles.push_back(p); return 0xA1000000u + (uint32_t)g_alHandles.size(); }
static void* host_of(uint32_t t) { return (t > 0xA1000000u && t - 0xA1000000u <= g_alHandles.size()) ? g_alHandles[t - 0xA1000001u] : nullptr; }

static bool al_load() {
    if (g_alTried) return g_alOk; g_alTried = true;
    if (!g_alRequested) { std::fprintf(stderr, "[al] disabled (--no-audio)\n"); return false; }
    // Headless machines (CI, containers) have no audio output, and OpenAL Soft only honours ALSOFT_DRIVERS if it is set BEFORE the library
    // initialises. So decide first: if SDL sees no output device, ask OpenAL Soft for its null backend. A normal PC finds a device and is untouched.
    if (!std::getenv("ALSOFT_DRIVERS")) {
        int n = -1; if (SDL_InitSubSystem(SDL_INIT_AUDIO) == 0) { n = SDL_GetNumAudioDevices(0); SDL_QuitSubSystem(SDL_INIT_AUDIO); }
        if (n <= 0) { setenv("ALSOFT_DRIVERS", "null", 1); std::fprintf(stderr, "[al] no audio output device found: using OpenAL Soft's null backend\n"); }
    }
    void* lib = nullptr;
#ifdef _WIN32
    // The OpenAL Soft we ship next to the exe first; OpenAL32.dll may be an old system-wide router DLL.
    for (const char* n : {"soft_oal.dll", "OpenAL32.dll"})
#else
    for (const char* n : {"libopenal.so.1", "libopenal.so", "libopenal.1.dylib", "/System/Library/Frameworks/OpenAL.framework/OpenAL"})
#endif
        if ((lib = SDL_LoadObject(n))) break;
    if (!lib) { std::fprintf(stderr, "[al] OpenAL library not found; audio calls will be ignored\n"); return false; }
    int missing = 0;
#define X(ret, name, args) if (!(p_##name = (decltype(p_##name))SDL_LoadFunction(lib, #name))) { std::fprintf(stderr, "[al] missing %s\n", #name); missing++; }
    AL_FUNCS(X)
#undef X
    if (missing) return false;
    // Streaming (used by the AudioQueue HLE for music; the game itself never calls these). Optional: without them music has no output.
    p_alSourceQueueBuffers = (decltype(p_alSourceQueueBuffers))SDL_LoadFunction(lib, "alSourceQueueBuffers");
    p_alSourceUnqueueBuffers = (decltype(p_alSourceUnqueueBuffers))SDL_LoadFunction(lib, "alSourceUnqueueBuffers");
    p_alSourcePause = (decltype(p_alSourcePause))SDL_LoadFunction(lib, "alSourcePause");
    g_alOk = true; return true;
}
#define FN(n) static void n(Cpu* c)
#define ALOK if (!al_load()) return

FN(a_alcOpenDevice) {
    if (!al_load()) { ret(c, 0); return; }
    ALCdevice* d = p_alcOpenDevice(arg(c, 0) ? P(arg(c, 0)) : nullptr);
    if (!d) {                                           // no sound hardware (headless/CI): OpenAL Soft's null backend exposes a device named "No Output".
        d = p_alcOpenDevice("No Output");               // (Setting ALSOFT_DRIVERS after the library has initialised is too late, so ask for it by name.)
        if (d) std::fprintf(stderr, "[al] no audio device available: using OpenAL Soft's \"No Output\" device\n");
        else std::fprintf(stderr, "[al] alcOpenDevice failed (no audio device and no null backend)\n");
    }
    ret(c, tok(d));
}
FN(a_alcCloseDevice) { ALOK; ret(c, p_alcCloseDevice(host_of(arg(c, 0)))); }
FN(a_alcCreateContext) { ALOK; ret(c, tok(p_alcCreateContext(host_of(arg(c, 0)), nullptr))); }          // attribute list ignored
FN(a_alcDestroyContext) { ALOK; p_alcDestroyContext(host_of(arg(c, 0))); }
FN(a_alcMakeContextCurrent) { ALOK; ret(c, p_alcMakeContextCurrent(host_of(arg(c, 0)))); }
FN(a_alcGetCurrentContext) { ALOK; void* h = p_alcGetCurrentContext(); uint32_t t = 0; for (size_t i = 0; i < g_alHandles.size(); i++) if (g_alHandles[i] == h) t = 0xA1000001u + (uint32_t)i; ret(c, t); }
// The game suspends/processes its context only in its audio-interruption listener (BWAudioSession::AudioSessionILCallback), i.e. while a
// movie plays. On the device the interrupted session went silent; OpenAL Soft keeps mixing a suspended context, so suspend also mutes it
// (listener gain 0) and process restores the gain.
static std::map<ALCcontext*, float> g_mutedGain;
static void ctx_mute(ALCcontext* ctx, bool mute);
FN(a_alcProcessContext) { ALOK; ALCcontext* x = host_of(arg(c, 0)); p_alcProcessContext(x); ctx_mute(x, false); }
FN(a_alcSuspendContext) { ALOK; ALCcontext* x = host_of(arg(c, 0)); ctx_mute(x, true); p_alcSuspendContext(x); }
FN(a_alcGetProcAddress) { ret(c, 0); }                                  // no extensions (see file comment)

FN(a_alBufferData) { ALOK; p_alBufferData(arg(c, 0), (ALenum)arg(c, 1), P(arg(c, 2)), (ALsizei)arg(c, 3), (ALsizei)arg(c, 4)); }
FN(a_alDeleteBuffers) { ALOK; p_alDeleteBuffers((ALsizei)arg(c, 0), (const ALuint*)P(arg(c, 1))); }
FN(a_alDeleteSources) { ALOK; if (arg(c, 0) && arg(c, 1)) p_alDeleteSources((ALsizei)arg(c, 0), (const ALuint*)P(arg(c, 1))); }
FN(a_alDistanceModel) { ALOK; p_alDistanceModel((ALenum)arg(c, 0)); }
FN(a_alEnable) { ALOK; p_alEnable((ALenum)arg(c, 0)); }
FN(a_alGenBuffers) { ALOK; p_alGenBuffers((ALsizei)arg(c, 0), (ALuint*)P(arg(c, 1))); }
FN(a_alGenSources) { ALOK; p_alGenSources((ALsizei)arg(c, 0), (ALuint*)P(arg(c, 1))); }
FN(a_alGetBufferi) { ALOK; p_alGetBufferi(arg(c, 0), (ALenum)arg(c, 1), (ALint*)P(arg(c, 2))); }
FN(a_alGetError) { ret(c, al_load() ? (uint32_t)p_alGetError() : 0); }
FN(a_alGetListener3f) { ALOK; p_alGetListener3f((ALenum)arg(c, 0), (ALfloat*)P(arg(c, 1)), (ALfloat*)P(arg(c, 2)), (ALfloat*)P(arg(c, 3))); }
FN(a_alGetListenerf) { ALOK; p_alGetListenerf((ALenum)arg(c, 0), (ALfloat*)P(arg(c, 1))); }
FN(a_alGetListeneri) { ALOK; p_alGetListeneri((ALenum)arg(c, 0), (ALint*)P(arg(c, 1))); }
FN(a_alGetSourcef) { ALOK; p_alGetSourcef(arg(c, 0), (ALenum)arg(c, 1), (ALfloat*)P(arg(c, 2))); }
FN(a_alGetSourcefv) { ALOK; p_alGetSourcefv(arg(c, 0), (ALenum)arg(c, 1), (ALfloat*)P(arg(c, 2))); }
FN(a_alGetSourcei) { ALOK; p_alGetSourcei(arg(c, 0), (ALenum)arg(c, 1), (ALint*)P(arg(c, 2))); }
FN(a_alGetString) {
    static uint32_t cache[8] = {0}; ALOK; ALenum n = (ALenum)arg(c, 0); int idx = n & 7;
    const char* s = p_alGetString(n); if (!s) { ret(c, 0); return; }
    size_t len = std::strlen(s) + 1; cache[idx] = gdata((uint32_t)len); std::memcpy(P(cache[idx]), s, len); ret(c, cache[idx]);
}
FN(a_alIsBuffer) { ALOK; ret(c, (uint32_t)(p_alIsBuffer(arg(c, 0)) & 0xff)); }
FN(a_alListener3f) { ALOK; p_alListener3f((ALenum)arg(c, 0), argf(c, 1), argf(c, 2), argf(c, 3)); }
FN(a_alListenerf) { ALOK; p_alListenerf((ALenum)arg(c, 0), argf(c, 1)); }
FN(a_alSource3f) { ALOK; p_alSource3f(arg(c, 0), (ALenum)arg(c, 1), argf(c, 2), argf(c, 3), argf(c, 4)); }
FN(a_alSourcePlay) { ALOK; p_alSourcePlay(arg(c, 0)); }
FN(a_alSourceStop) { ALOK; p_alSourceStop(arg(c, 0)); }
FN(a_alSourcef) { ALOK; p_alSourcef(arg(c, 0), (ALenum)arg(c, 1), argf(c, 2)); }
FN(a_alSourcefv) { ALOK; p_alSourcefv(arg(c, 0), (ALenum)arg(c, 1), (const ALfloat*)P(arg(c, 2))); }
FN(a_alSourcei) { ALOK; p_alSourcei(arg(c, 0), (ALenum)arg(c, 1), (ALint)arg(c, 2)); }


// ---- streaming sources for the AudioQueue HLE (coreaudio_backend.cpp) --------------------------------------------------------
// Each queue gets one source, positioned at the listener (music is not spatialised). Runs in the game's current context; if the
// game has not made one current yet, or OpenAL is unavailable, these return 0/false and the queue keeps time without output.
enum { kAL_SOURCE_RELATIVE = 0x202, kAL_POSITION = 0x1004, kAL_GAIN = 0x100A, kAL_SOURCE_STATE = 0x1010, kAL_PLAYING = 0x1012,
       kAL_BUFFERS_QUEUED = 0x1015, kAL_BUFFERS_PROCESSED = 0x1016, kAL_FORMAT_MONO16 = 0x1101, kAL_FORMAT_STEREO16 = 0x1103 };
// Handles are opaque: each stream remembers its OpenAL context and source, and every call switches to that context and back, so
// a stream works whether or not it was made in the game's context. If the game has no context yet (the logo cutscene plays before
// the game initialises its sound), streams get a private device + context of their own.
struct Stream { ALCcontext* ctx; ALuint src; };
static std::vector<Stream> g_streams;                       // handle = index + 1
static ALCdevice* g_ownDev = nullptr; static ALCcontext* g_ownCtx = nullptr;
struct CtxSwitch {                                          // make `ctx` current for the scope, restore the previous one after
    ALCcontext* prev; bool switched;
    explicit CtxSwitch(ALCcontext* ctx) : prev(p_alcGetCurrentContext()), switched(ctx && ctx != prev) { if (switched) p_alcMakeContextCurrent(ctx); }
    ~CtxSwitch() { if (switched) p_alcMakeContextCurrent(prev); }
};
static Stream* stream_of(uint32_t h) { return h && h <= g_streams.size() && g_streams[h - 1].src ? &g_streams[h - 1] : nullptr; }
uint32_t al_stream_new(bool privateCtx) {
    if (!g_alRequested || !al_load() || !p_alSourceQueueBuffers || !p_alSourceUnqueueBuffers) return 0;
    ALCcontext* ctx = privateCtx ? nullptr : p_alcGetCurrentContext();
    if (!ctx) {
        if (!g_ownCtx) {
            g_ownDev = p_alcOpenDevice(nullptr); if (!g_ownDev) g_ownDev = p_alcOpenDevice("No Output");
            if (g_ownDev) g_ownCtx = p_alcCreateContext(g_ownDev, nullptr);
            std::fprintf(stderr, "[al] stream: private OpenAL context %s\n", g_ownCtx ? "created" : "FAILED");
        }
        ctx = g_ownCtx; if (!ctx) return 0;
    }
    CtxSwitch sw(ctx);
    ALuint s = 0; p_alGetError(); p_alGenSources(1, &s); if (p_alGetError() || !s) return 0;
    p_alSourcei(s, kAL_SOURCE_RELATIVE, 1); p_alSource3f(s, kAL_POSITION, 0, 0, 0);
    g_streams.push_back({ctx, s}); return (uint32_t)g_streams.size();
}
bool al_stream_push(uint32_t h, const int16_t* pcm, size_t frames, unsigned ch, unsigned rate) {
    Stream* st = stream_of(h); if (!st || !frames) return false;
    CtxSwitch sw(st->ctx);
    ALuint b = 0; p_alGenBuffers(1, &b);
    p_alBufferData(b, ch == 1 ? kAL_FORMAT_MONO16 : kAL_FORMAT_STEREO16, pcm, (ALsizei)(frames * ch * 2), (ALsizei)rate);
    p_alSourceQueueBuffers(st->src, 1, &b);
    ALint state = 0; p_alGetSourcei(st->src, kAL_SOURCE_STATE, &state); if (state != kAL_PLAYING) p_alSourcePlay(st->src);   // (re)start after an underrun
    return true;
}
static int reap_current(ALuint src) {
    ALint n = 0; p_alGetSourcei(src, kAL_BUFFERS_PROCESSED, &n);
    for (int i = 0; i < n; i++) { ALuint b = 0; p_alSourceUnqueueBuffers(src, 1, &b); p_alDeleteBuffers(1, &b); }
    return n;
}
int al_stream_reap(uint32_t h) { Stream* st = stream_of(h); if (!st) return 0; CtxSwitch sw(st->ctx); return reap_current(st->src); }
static void ctx_mute(ALCcontext* ctx, bool mute) {
    if (!ctx || !p_alListenerf || !p_alGetListenerf) return;
    CtxSwitch sw(ctx);
    if (mute && !g_mutedGain.count(ctx)) { float g = 1; p_alGetListenerf(kAL_GAIN, &g); g_mutedGain[ctx] = g; p_alListenerf(kAL_GAIN, 0.f); }
    else if (!mute) { auto it = g_mutedGain.find(ctx); if (it != g_mutedGain.end()) { p_alListenerf(kAL_GAIN, it->second); g_mutedGain.erase(it); } }
}
void al_stream_pause(uint32_t h, bool pause) {
    Stream* st = stream_of(h); if (!st) return; CtxSwitch sw(st->ctx);
    ALint state = 0; p_alGetSourcei(st->src, kAL_SOURCE_STATE, &state);
    if (pause && state == kAL_PLAYING && p_alSourcePause) p_alSourcePause(st->src);
    else if (!pause && state == 0x1013 /* AL_PAUSED */) p_alSourcePlay(st->src);
}
void al_stream_gain(uint32_t h, float g) { Stream* st = stream_of(h); if (!st) return; CtxSwitch sw(st->ctx); p_alSourcef(st->src, kAL_GAIN, g); }
void al_stream_free(uint32_t h) {
    Stream* st = stream_of(h); if (!st) return;
    CtxSwitch sw(st->ctx);
    p_alSourceStop(st->src); reap_current(st->src); p_alSourcei(st->src, 0x1009 /* AL_BUFFER */, 0); ALuint s = st->src; p_alDeleteSources(1, &s);
    st->src = 0;
}

void register_al() {
    struct { const char* n; void (*f)(Cpu*); } t[] = {
        {"_alcOpenDevice", a_alcOpenDevice}, {"_alcCloseDevice", a_alcCloseDevice}, {"_alcCreateContext", a_alcCreateContext},
        {"_alcDestroyContext", a_alcDestroyContext}, {"_alcMakeContextCurrent", a_alcMakeContextCurrent}, {"_alcGetCurrentContext", a_alcGetCurrentContext},
        {"_alcProcessContext", a_alcProcessContext}, {"_alcSuspendContext", a_alcSuspendContext}, {"_alcGetProcAddress", a_alcGetProcAddress},
        {"_alBufferData", a_alBufferData}, {"_alDeleteBuffers", a_alDeleteBuffers}, {"_alDeleteSources", a_alDeleteSources}, {"_alDistanceModel", a_alDistanceModel},
        {"_alEnable", a_alEnable}, {"_alGenBuffers", a_alGenBuffers}, {"_alGenSources", a_alGenSources}, {"_alGetBufferi", a_alGetBufferi},
        {"_alGetError", a_alGetError}, {"_alGetListener3f", a_alGetListener3f}, {"_alGetListenerf", a_alGetListenerf}, {"_alGetListeneri", a_alGetListeneri},
        {"_alGetSourcef", a_alGetSourcef}, {"_alGetSourcefv", a_alGetSourcefv}, {"_alGetSourcei", a_alGetSourcei}, {"_alGetString", a_alGetString},
        {"_alIsBuffer", a_alIsBuffer}, {"_alListener3f", a_alListener3f}, {"_alListenerf", a_alListenerf}, {"_alSource3f", a_alSource3f},
        {"_alSourcePlay", a_alSourcePlay}, {"_alSourceStop", a_alSourceStop}, {"_alSourcef", a_alSourcef}, {"_alSourcefv", a_alSourcefv}, {"_alSourcei", a_alSourcei},
    };
    for (auto& e : t) reg(e.n, e.f);
}
}
