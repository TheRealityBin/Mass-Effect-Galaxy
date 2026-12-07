// OpenGL ES 1.1 (fixed function) -> desktop OpenGL compatibility profile, plus the EAGL context/layer glue.
//
// * The game imports 68 GLES1 functions and 4 EAGL selectors. Nearly all map 1:1; the OES framebuffer constants are numerically
//   identical to the core ones. Differences handled here: glFrustumf/glOrthof (float -> double), client-side arrays (guest pointers
//   are translated to host pointers at draw time), glGetString (we report an ES 1.1 implementation), and compressed PVRTC textures.
// * The window and GL context are created lazily on the first EAGLContext +setCurrentContext:. If there is no display, GL degrades
//   to a logged no-op so headless runs keep working.
// * presentRenderbuffer: blits the game's colour renderbuffer to the window and swaps; --dump-frames writes PPM images.
#include "objc_internal.h"
#include "uikit_geom.h"
#include <SDL.h>
#include <algorithm>
#include <set>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <string>
#include <unordered_map>

using namespace megrt;

namespace hle {
struct UIPart { uint32_t img; float x, y, w, h; };
std::vector<UIPart> ui_control_parts(uint32_t v, const std::string& cls, float w, float h, float scale);   // ui_controls.cpp
// ---- minimal GL types / constants (we load every function at run time, so no GL headers are needed) -------------------------
typedef unsigned int GLenum, GLuint, GLbitfield; typedef int GLint, GLsizei; typedef float GLfloat; typedef double GLdouble;
typedef unsigned char GLboolean, GLubyte; typedef signed char GLbyte;
enum : GLenum {
    GL_FRAMEBUFFER = 0x8D40, GL_READ_FRAMEBUFFER = 0x8CA8, GL_DRAW_FRAMEBUFFER = 0x8CA9, GL_RENDERBUFFER = 0x8D41,
    GL_FRAMEBUFFER_BINDING = 0x8CA6, GL_RGBA8 = 0x8058, GL_COLOR_BUFFER_BIT = 0x4000, GL_LINEAR = 0x2601, GL_SCISSOR_TEST = 0x0C11,
    GL_RGBA = 0x1908, GL_UNSIGNED_BYTE = 0x1401, GL_RENDERBUFFER_WIDTH = 0x8D42, GL_RENDERBUFFER_HEIGHT = 0x8D43, GL_VIEWPORT = 0x0BA2,
    GL_FRAMEBUFFER_COMPLETE = 0x8CD5, GL_FIXED = 0x140C, GL_TEXTURE_2D = 0x0DE1, GL_RENDERBUFFER_BINDING = 0x8CA7,
};

// ---- host GL function table --------------------------------------------------------------------------------------------------
#define GL_FUNCS(X) \
    X(void, glActiveTexture, (GLenum)) X(void, glAlphaFunc, (GLenum, GLfloat)) X(void, glBindFramebuffer, (GLenum, GLuint)) \
    X(void, glBindRenderbuffer, (GLenum, GLuint)) X(void, glBindTexture, (GLenum, GLuint)) X(void, glBlendFunc, (GLenum, GLenum)) \
    X(GLenum, glCheckFramebufferStatus, (GLenum)) X(void, glClear, (GLbitfield)) X(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat)) \
    X(void, glClientActiveTexture, (GLenum)) X(void, glColor4f, (GLfloat, GLfloat, GLfloat, GLfloat)) X(void, glColor4ub, (GLubyte, GLubyte, GLubyte, GLubyte)) \
    X(void, glColorMask, (GLboolean, GLboolean, GLboolean, GLboolean)) X(void, glColorPointer, (GLint, GLenum, GLsizei, const void*)) \
    X(void, glDeleteFramebuffers, (GLsizei, const GLuint*)) X(void, glDeleteRenderbuffers, (GLsizei, const GLuint*)) \
    X(void, glDeleteTextures, (GLsizei, const GLuint*)) X(void, glDepthFunc, (GLenum)) X(void, glDepthMask, (GLboolean)) \
    X(void, glDisable, (GLenum)) X(void, glDisableClientState, (GLenum)) X(void, glDrawArrays, (GLenum, GLint, GLsizei)) \
    X(void, glDrawElements, (GLenum, GLsizei, GLenum, const void*)) X(void, glEnable, (GLenum)) X(void, glEnableClientState, (GLenum)) \
    X(void, glFramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint)) X(void, glFrontFace, (GLenum)) \
    X(void, glFrustum, (GLdouble, GLdouble, GLdouble, GLdouble, GLdouble, GLdouble)) X(void, glGenFramebuffers, (GLsizei, GLuint*)) \
    X(void, glGenRenderbuffers, (GLsizei, GLuint*)) X(void, glGenTextures, (GLsizei, GLuint*)) X(GLenum, glGetError, ()) \
    X(void, glGetFloatv, (GLenum, GLfloat*)) X(void, glGetIntegerv, (GLenum, GLint*)) X(void, glGetRenderbufferParameteriv, (GLenum, GLenum, GLint*)) \
    X(GLboolean, glIsEnabled, (GLenum)) X(void, glLineWidth, (GLfloat)) X(void, glLoadIdentity, ()) X(void, glLoadMatrixf, (const GLfloat*)) \
    X(void, glMaterialfv, (GLenum, GLenum, const GLfloat*)) X(void, glMatrixMode, (GLenum)) X(void, glMultMatrixf, (const GLfloat*)) \
    X(void, glNormalPointer, (GLenum, GLsizei, const void*)) X(void, glOrtho, (GLdouble, GLdouble, GLdouble, GLdouble, GLdouble, GLdouble)) \
    X(void, glPixelStorei, (GLenum, GLint)) X(void, glPointSize, (GLfloat)) X(void, glPolygonOffset, (GLfloat, GLfloat)) X(void, glPopMatrix, ()) \
    X(void, glPushMatrix, ()) X(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*)) \
    X(void, glRenderbufferStorage, (GLenum, GLenum, GLsizei, GLsizei)) X(void, glRotatef, (GLfloat, GLfloat, GLfloat, GLfloat)) \
    X(void, glScalef, (GLfloat, GLfloat, GLfloat)) X(void, glScissor, (GLint, GLint, GLsizei, GLsizei)) X(void, glShadeModel, (GLenum)) \
    X(void, glTexCoordPointer, (GLint, GLenum, GLsizei, const void*)) X(void, glTexEnvf, (GLenum, GLenum, GLfloat)) \
    X(void, glTexEnvfv, (GLenum, GLenum, const GLfloat*)) X(void, glTexEnvi, (GLenum, GLenum, GLint)) \
    X(void, glTexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*)) \
    X(void, glTexParameterf, (GLenum, GLenum, GLfloat)) X(void, glTexParameteri, (GLenum, GLenum, GLint)) \
    X(void, glTexSubImage2D, (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void*)) \
    X(void, glTranslatef, (GLfloat, GLfloat, GLfloat)) X(void, glVertexPointer, (GLint, GLenum, GLsizei, const void*)) \
    X(void, glViewport, (GLint, GLint, GLsizei, GLsizei)) \
    X(void, glBlitFramebuffer, (GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum)) \
    X(void, glCompressedTexImage2D, (GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLsizei, const void*)) \
    X(void, glBegin, (GLenum)) X(void, glEnd, ()) X(void, glVertex2f, (GLfloat, GLfloat)) X(void, glTexCoord2f, (GLfloat, GLfloat)) \
    X(void, glPushAttrib, (GLbitfield)) X(void, glPopAttrib, ()) X(void, glPushClientAttrib, (GLbitfield)) X(void, glPopClientAttrib, ())
#define X(ret, name, args) static ret (*p_##name) args = nullptr;
GL_FUNCS(X)
#undef X

// ---- state ---------------------------------------------------------------------------------------------------------------------
struct GlState {
    bool tried = false, ok = false;
    SDL_Window* win = nullptr; SDL_GLContext ctx = nullptr;
    int winW = 640, winH = 960;                        // window = 2x the iPhone's 320x480 so it is easy to see
    int drawW = 320, drawH = 480;                      // size of the game's colour renderbuffer (set by renderbufferStorage:fromDrawable:)
    uint64_t frames = 0; std::string dumpDir; int dumpEvery = 1; int dumpMax = 20;
    uint64_t calls = 0;
    // The game renders into a 480x480 buffer but only the region addressed by its (largest) glViewport is the visible screen on a device.
    int vpX = 0, vpY = 0, vpW = 0, vpH = 0; long vpArea = 0;
    uint32_t drawView = 0;                              // the view whose layer the framebuffer is backed by: it receives touches
};
static GlState G;
bool g_compositeUI = true;                             // runner --no-ui disables the UIKit layer compositor
bool g_glRequested = true;                             // runner --no-gl disables window creation
bool g_movieHidesGame = false;   // video_player.cpp: a cutscene covers the screen; present() shows nothing of the game
std::string g_movieDumpDir;      // video_player.cpp dumps sampled movie frames here (same directory as --dump-frames)
void gl_set_dump(const std::string& dir, int every, int maxFrames) { G.dumpDir = dir; G.dumpEvery = every > 0 ? every : 1; G.dumpMax = maxFrames; g_movieDumpDir = dir; }
uint64_t gl_frames_presented() { return G.frames; }
GlGeometry gl_geometry() {
    GlGeometry g; g.valid = G.ok && G.drawView != 0; g.winW = G.winW; g.winH = G.winH; g.drawW = G.drawW; g.drawH = G.drawH; g.view = G.drawView;
    if (G.vpArea > 0) { g.vpX = G.vpX; g.vpY = G.vpY; g.vpW = G.vpW; g.vpH = G.vpH; } else { g.vpW = G.drawW; g.vpH = G.drawH; }
    return g;
}

static bool gl_init() {
    if (G.tried) return G.ok; G.tried = true;
    if (!g_glRequested) { std::fprintf(stderr, "[gl] disabled (--no-gl): GL calls are ignored\n"); return false; }
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) != 0) { std::fprintf(stderr, "[gl] SDL_Init failed (%s); GL calls will be ignored\n", SDL_GetError()); return false; }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_COMPATIBILITY);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2); SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    G.win = SDL_CreateWindow("Mass Effect Galaxy (recompiled)", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, G.winW, G.winH, SDL_WINDOW_OPENGL | SDL_WINDOW_SHOWN);
    if (!G.win) { std::fprintf(stderr, "[gl] cannot create window (%s); GL calls will be ignored\n", SDL_GetError()); return false; }
    G.ctx = SDL_GL_CreateContext(G.win);
    if (!G.ctx) { std::fprintf(stderr, "[gl] cannot create GL context (%s); GL calls will be ignored\n", SDL_GetError()); return false; }
    SDL_GL_SetSwapInterval(0);
    int missing = 0;
#define X(ret, name, args) if (!(p_##name = (decltype(p_##name))SDL_GL_GetProcAddress(#name))) { std::fprintf(stderr, "[gl] missing host function %s\n", #name); missing++; }
    GL_FUNCS(X)
#undef X
    if (missing) { std::fprintf(stderr, "[gl] %d host GL functions unavailable; GL calls will be ignored\n", missing); return false; }
    std::fprintf(stderr, "[gl] host: %s | %s\n", (const char*)SDL_GL_GetProcAddress("glGetString") ? "ok" : "?", "context created");
    G.ok = true; return true;
}

#define FN(n) static void n(Cpu* c)
#define GLOK if (!G.ok) return
static uint32_t word_at(Cpu* c, int i) { return arg(c, i); }

// Capabilities that exist only in OpenGL ES 1.1 (point-size array, matrix palette). Desktop GL answers them with GL_INVALID_ENUM, which the game's
// state manager treats as a failure. They behave as "not present": queries return false, enable/disable do nothing, and no error is raised.
static bool es_only_cap(GLenum cap) { return cap == 0x8B9C /* POINT_SIZE_ARRAY_OES */ || cap == 0x8844 /* MATRIX_INDEX_ARRAY_OES */ || cap == 0x86AD /* WEIGHT_ARRAY_OES */ || cap == 0x8840 /* MATRIX_PALETTE_OES */; }

// ---- 1:1 wrappers ------------------------------------------------------------------------------------------------------------------
FN(g_glActiveTexture) { GLOK; p_glActiveTexture(arg(c, 0)); }
FN(g_glAlphaFunc) { GLOK; p_glAlphaFunc(arg(c, 0), argf(c, 1)); }
FN(g_glBindFramebufferOES) { GLOK; p_glBindFramebuffer(arg(c, 0), arg(c, 1)); }
FN(g_glBindRenderbufferOES) { GLOK; p_glBindRenderbuffer(arg(c, 0), arg(c, 1)); }
FN(g_glBindTexture) { GLOK; p_glBindTexture(arg(c, 0), arg(c, 1)); }
FN(g_glBlendFunc) { GLOK; p_glBlendFunc(arg(c, 0), arg(c, 1)); }
FN(g_glCheckFramebufferStatusOES) { ret(c, G.ok ? p_glCheckFramebufferStatus(arg(c, 0)) : GL_FRAMEBUFFER_COMPLETE); }
FN(g_glClear) { GLOK; p_glClear(arg(c, 0)); }
FN(g_glClearColor) { GLOK; p_glClearColor(argf(c, 0), argf(c, 1), argf(c, 2), argf(c, 3)); }
FN(g_glClientActiveTexture) { GLOK; p_glClientActiveTexture(arg(c, 0)); }
FN(g_glColor4f) { GLOK; p_glColor4f(argf(c, 0), argf(c, 1), argf(c, 2), argf(c, 3)); }
FN(g_glColor4ub) { GLOK; p_glColor4ub((GLubyte)arg(c, 0), (GLubyte)arg(c, 1), (GLubyte)arg(c, 2), (GLubyte)arg(c, 3)); }
FN(g_glColorMask) { GLOK; p_glColorMask(arg(c, 0) & 0xff, arg(c, 1) & 0xff, arg(c, 2) & 0xff, arg(c, 3) & 0xff); }
static void warn_fixed(const char* fn, GLenum type) { static bool w = false; if (type == GL_FIXED && !w) { w = true; std::fprintf(stderr, "[gl] WARNING: %s with GL_FIXED data (fixed-point arrays) is not converted yet\n", fn); } }
FN(g_glColorPointer) { GLOK; warn_fixed("glColorPointer", arg(c, 1)); p_glColorPointer(arg(c, 0), arg(c, 1), arg(c, 2), arg(c, 3) ? P(arg(c, 3)) : nullptr); }
FN(g_glDeleteFramebuffersOES) { GLOK; p_glDeleteFramebuffers(arg(c, 0), (const GLuint*)P(arg(c, 1))); }
FN(g_glDeleteRenderbuffersOES) { GLOK; p_glDeleteRenderbuffers(arg(c, 0), (const GLuint*)P(arg(c, 1))); }
FN(g_glDeleteTextures) { GLOK; p_glDeleteTextures(arg(c, 0), (const GLuint*)P(arg(c, 1))); }
FN(g_glDepthFunc) { GLOK; p_glDepthFunc(arg(c, 0)); }
FN(g_glDepthMask) { GLOK; p_glDepthMask(arg(c, 0) & 0xff); }
FN(g_glDisable) { GLOK; if (!es_only_cap(arg(c, 0))) p_glDisable(arg(c, 0)); }
FN(g_glDisableClientState) { GLOK; if (!es_only_cap(arg(c, 0))) p_glDisableClientState(arg(c, 0)); }
FN(g_glDrawArrays) { GLOK; p_glDrawArrays(arg(c, 0), arg(c, 1), arg(c, 2)); }
FN(g_glDrawElements) { GLOK; p_glDrawElements(arg(c, 0), arg(c, 1), arg(c, 2), P(arg(c, 3))); }
FN(g_glEnable) { GLOK; if (!es_only_cap(arg(c, 0))) p_glEnable(arg(c, 0)); }
FN(g_glEnableClientState) { GLOK; if (!es_only_cap(arg(c, 0))) p_glEnableClientState(arg(c, 0)); }
FN(g_glFramebufferRenderbufferOES) { GLOK; p_glFramebufferRenderbuffer(arg(c, 0), arg(c, 1), arg(c, 2), arg(c, 3)); }
FN(g_glFrontFace) { GLOK; p_glFrontFace(arg(c, 0)); }
FN(g_glFrustumf) { GLOK; p_glFrustum(argf(c, 0), argf(c, 1), argf(c, 2), argf(c, 3), argf(c, 4), argf(c, 5)); }
FN(g_glGenFramebuffersOES) { if (G.ok) p_glGenFramebuffers(arg(c, 0), (GLuint*)P(arg(c, 1))); }
FN(g_glGenRenderbuffersOES) { if (G.ok) p_glGenRenderbuffers(arg(c, 0), (GLuint*)P(arg(c, 1))); }
FN(g_glGenTextures) {
    if (G.ok) { p_glGenTextures(arg(c, 0), (GLuint*)P(arg(c, 1))); return; }
    static uint32_t next = 1; for (uint32_t i = 0; i < arg(c, 0); i++) wr32(arg(c, 1) + 4 * i, next++);        // no GL: still hand out distinct names
}
// MEG_GL_CHECK: the error a GL call raised is read here and kept, so the game's own glGetError still sees it.
static uint32_t g_heldError = 0;
uint32_t gl_peek_error() { if (!G.ok) return 0; uint32_t e = p_glGetError(); if (e && !g_heldError) g_heldError = e; return e; }
FN(g_glGetError) { uint32_t e = g_heldError; g_heldError = 0; ret(c, e ? e : (G.ok ? p_glGetError() : 0)); }
// Number of values a glGet* query writes. Writing the wrong count would corrupt guest memory, so this table must be exact.
static int get_count(GLenum p) {
    switch (p) {
        case 0x0BA2: case 0x0C10: case 0x0C22: case 0x0B00: case 0x0B22: return 4;          // viewport, scissor box, clear colour, current colour, ...
        case 0x0BA6: case 0x0BA7: case 0x0BA8: return 16;                                   // modelview, projection, texture matrices
        case 0x846D: case 0x846E: case 0x0B70: case 0x0D3A: return 2;                       // point-size range, line-width range, depth range, max viewport dims
        default: return 1;
    }
}
FN(g_glGetFloatv) {
    GLenum p = arg(c, 0); uint32_t out = arg(c, 1); GLfloat v[16] = {0}; int n = get_count(p);
    if (G.ok) p_glGetFloatv(p, v); else if (p == 0x0D33) v[0] = 1024;
    std::memcpy(P(out), v, 4 * (size_t)n);
}
FN(g_glGetIntegerv) {
    GLenum p = arg(c, 0); uint32_t out = arg(c, 1); GLint v[16] = {0}; int n = get_count(p);
    if (p == 0x86A2) { wr32(out, 0); return; }                       // GL_NUM_COMPRESSED_TEXTURE_FORMATS: report none (no PVRTC)
    if (p == 0x0D33) { wr32(out, 1024); return; }                    // GL_MAX_TEXTURE_SIZE: what the 2G iPhone had
    if (p == 0x84E2) { wr32(out, 2); return; }                       // GL_MAX_TEXTURE_UNITS
    if (G.ok) p_glGetIntegerv(p, v); else if (p == GL_VIEWPORT) { v[2] = G.drawW; v[3] = G.drawH; }
    std::memcpy(P(out), v, 4 * (size_t)n);
}
FN(g_glGetRenderbufferParameterivOES) {
    uint32_t out = arg(c, 2); GLint v = 0;
    if (G.ok) p_glGetRenderbufferParameteriv(arg(c, 0), arg(c, 1), &v); else v = arg(c, 1) == GL_RENDERBUFFER_WIDTH ? G.drawW : arg(c, 1) == GL_RENDERBUFFER_HEIGHT ? G.drawH : 0;
    wr32(out, (uint32_t)v);
}
FN(g_glGetString) {
    static uint32_t s[4] = {0, 0, 0, 0};
    const char* txt[4] = {"megrecomp", "megrecomp OpenGL ES 1.1 over desktop GL", "OpenGL ES-CM 1.1 megrecomp",
                          "GL_OES_framebuffer_object GL_OES_rgb8_rgba8 GL_OES_depth24 GL_OES_blend_subtract GL_OES_blend_func_separate GL_OES_texture_mirrored_repeat"};
    uint32_t n = arg(c, 0); int idx = n == 0x1F00 ? 0 : n == 0x1F01 ? 1 : n == 0x1F02 ? 2 : n == 0x1F03 ? 3 : -1;
    if (idx < 0) { ret(c, 0); return; }
    if (!s[idx]) { size_t len = std::strlen(txt[idx]) + 1; s[idx] = gdata((uint32_t)len); std::memcpy(P(s[idx]), txt[idx], len); }
    ret(c, s[idx]);
}
FN(g_glIsEnabled) { ret(c, G.ok && !es_only_cap(arg(c, 0)) ? (uint32_t)(p_glIsEnabled(arg(c, 0)) & 0xff) : 0u); }
FN(g_glLineWidth) { GLOK; p_glLineWidth(argf(c, 0)); }
FN(g_glLoadIdentity) { GLOK; p_glLoadIdentity(); }
FN(g_glLoadMatrixf) { GLOK; p_glLoadMatrixf((const GLfloat*)P(arg(c, 0))); }
FN(g_glMaterialfv) { GLOK; p_glMaterialfv(arg(c, 0), arg(c, 1), (const GLfloat*)P(arg(c, 2))); }
FN(g_glMatrixMode) { GLOK; p_glMatrixMode(arg(c, 0)); }
FN(g_glMultMatrixf) { GLOK; p_glMultMatrixf((const GLfloat*)P(arg(c, 0))); }
FN(g_glNormalPointer) { GLOK; warn_fixed("glNormalPointer", arg(c, 0)); p_glNormalPointer(arg(c, 0), arg(c, 1), arg(c, 2) ? P(arg(c, 2)) : nullptr); }
FN(g_glOrthof) { GLOK; p_glOrtho(argf(c, 0), argf(c, 1), argf(c, 2), argf(c, 3), argf(c, 4), argf(c, 5)); }
FN(g_glPixelStorei) { GLOK; p_glPixelStorei(arg(c, 0), (GLint)arg(c, 1)); }
FN(g_glPointSize) { GLOK; p_glPointSize(argf(c, 0)); }
FN(g_glPolygonOffset) { GLOK; p_glPolygonOffset(argf(c, 0), argf(c, 1)); }
FN(g_glPopMatrix) { GLOK; p_glPopMatrix(); }
FN(g_glPushMatrix) { GLOK; p_glPushMatrix(); }
FN(g_glReadPixels) { GLOK; p_glReadPixels((GLint)arg(c, 0), (GLint)arg(c, 1), arg(c, 2), arg(c, 3), arg(c, 4), arg(c, 5), P(arg(c, 6))); }
FN(g_glRenderbufferStorageOES) { GLOK; p_glRenderbufferStorage(arg(c, 0), arg(c, 1), (GLsizei)arg(c, 2), (GLsizei)arg(c, 3)); }
FN(g_glRotatef) { GLOK; p_glRotatef(argf(c, 0), argf(c, 1), argf(c, 2), argf(c, 3)); }
FN(g_glScalef) { GLOK; p_glScalef(argf(c, 0), argf(c, 1), argf(c, 2)); }
FN(g_glScissor) { GLOK; p_glScissor((GLint)arg(c, 0), (GLint)arg(c, 1), arg(c, 2), arg(c, 3)); }
FN(g_glShadeModel) { GLOK; p_glShadeModel(arg(c, 0)); }
FN(g_glTexCoordPointer) { GLOK; warn_fixed("glTexCoordPointer", arg(c, 1)); p_glTexCoordPointer(arg(c, 0), arg(c, 1), arg(c, 2), arg(c, 3) ? P(arg(c, 3)) : nullptr); }
FN(g_glTexEnvf) { GLOK; p_glTexEnvf(arg(c, 0), arg(c, 1), argf(c, 2)); }
FN(g_glTexEnvfv) { GLOK; p_glTexEnvfv(arg(c, 0), arg(c, 1), (const GLfloat*)P(arg(c, 2))); }
FN(g_glTexEnvi) { GLOK; p_glTexEnvi(arg(c, 0), arg(c, 1), (GLint)arg(c, 2)); }
FN(g_glTexImage2D) {                                                                  // (target, level, internalformat, w, h, border, format, type, pixels)
    GLOK; uint32_t px = arg(c, 8);
    p_glTexImage2D(arg(c, 0), (GLint)arg(c, 1), (GLint)arg(c, 2), (GLsizei)arg(c, 3), (GLsizei)arg(c, 4), (GLint)arg(c, 5), arg(c, 6), arg(c, 7), px ? P(px) : nullptr);
}
FN(g_glTexParameterf) { GLOK; p_glTexParameterf(arg(c, 0), arg(c, 1), argf(c, 2)); }
FN(g_glTexParameteri) { GLOK; p_glTexParameteri(arg(c, 0), arg(c, 1), (GLint)arg(c, 2)); }
FN(g_glTexSubImage2D) { GLOK; p_glTexSubImage2D(arg(c, 0), (GLint)arg(c, 1), (GLint)arg(c, 2), (GLint)arg(c, 3), (GLsizei)arg(c, 4), (GLsizei)arg(c, 5), arg(c, 6), arg(c, 7), P(arg(c, 8))); }
FN(g_glTranslatef) { GLOK; p_glTranslatef(argf(c, 0), argf(c, 1), argf(c, 2)); }
FN(g_glVertexPointer) { GLOK; warn_fixed("glVertexPointer", arg(c, 1)); p_glVertexPointer(arg(c, 0), arg(c, 1), arg(c, 2), arg(c, 3) ? P(arg(c, 3)) : nullptr); }
FN(g_glViewport) {
    GLOK; int x = (int)arg(c, 0), y = (int)arg(c, 1), w = (int)arg(c, 2), h = (int)arg(c, 3);
    if (w > 0 && h > 0 && (long)w * h >= G.vpArea && x + w <= G.drawW && y + h <= G.drawH) { G.vpX = x; G.vpY = y; G.vpW = w; G.vpH = h; G.vpArea = (long)w * h; }
    p_glViewport(x, y, w, h); }
FN(g_glCompressedTexImage2D) {                                                        // PVRTC is not decoded yet: say so once, upload nothing
    static bool w = false; if (!w) { w = true; std::fprintf(stderr, "[gl] WARNING: glCompressedTexImage2D(format 0x%x, %ux%u) -- PVRTC decoding is not implemented; texture left empty\n", arg(c, 2), arg(c, 3), arg(c, 4)); }
}

// ---- EAGL --------------------------------------------------------------------------------------------------------------------------
static void write_ppm(const std::string& path, int w, int h, const std::vector<uint8_t>& rgba) {
    FILE* f = std::fopen(path.c_str(), "wb"); if (!f) return;
    std::fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int y = h - 1; y >= 0; y--) for (int x = 0; x < w; x++) { const uint8_t* p = &rgba[((size_t)y * w + x) * 4]; std::fputc(p[0], f); std::fputc(p[1], f); std::fputc(p[2], f); }
    std::fclose(f);
}

// =====================================================================================================================================================
// UIKit compositor. The game builds UI out of UIViews and CALayers (the command wheel, dialogue wheel, ...). A real device composites those above the
// OpenGL view; we have no Core Animation, so after the game finishes its GL frame we draw the visible layer tree ourselves, into the same framebuffer.
//
// Geometry follows UIKit: a view maps its local space to its superview by  center + transform * (p - size/2);  a layer by  position + transform * (p - anchor*size);
// a layer's sublayers live in its BOUNDS space (so bounds.origin shifts them). Everything is composed as 2D affines and finally mapped into the OpenGL view's own
// buffer space by inverting that view's transform (the game rotates it for landscape), so overlays line up with the scene however the game arranged things.
// masksToBounds is honoured by clipping the geometry itself (the buffer has no stencil): each quad is clipped against its ancestors' rotated rectangles.
// Not modelled: 3D perspective (m34), sublayerTransform, cornerRadius, shadows, backgroundColor, contentsGravity other than "resize".
// =====================================================================================================================================================
namespace {
using namespace geom;
struct Pt { float x, y, u, v; };
Pt apply(const Aff& m, float x, float y, float u = 0, float v = 0) { return {m.a * x + m.c * y + m.tx, m.b * x + m.d * y + m.ty, u, v}; }

std::unordered_map<uint32_t, GLuint> g_texCache;                // CGImage object -> GL texture
GLuint texture_for(uint32_t img) {
    auto it = g_texCache.find(img); if (it != g_texCache.end()) return it->second;
    HostObj* o = obj_of(img); GLuint t = 0;
    if (o && o->w > 0 && o->h > 0 && o->bytes.size() >= (size_t)o->w * o->h * 4) {
        p_glGenTextures(1, &t); p_glBindTexture(GL_TEXTURE_2D, t);
        p_glTexParameteri(GL_TEXTURE_2D, 0x2801, GL_LINEAR); p_glTexParameteri(GL_TEXTURE_2D, 0x2800, GL_LINEAR);
        p_glTexParameteri(GL_TEXTURE_2D, 0x2802, 0x812F); p_glTexParameteri(GL_TEXTURE_2D, 0x2803, 0x812F);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, o->w, o->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, o->bytes.data());
    }
    g_texCache[img] = t; return t;
}

typedef std::vector<Pt> Poly;
// Sutherland-Hodgman: clip `poly` to the convex quad `clip`, interpolating (u,v). Works for either winding of `clip`.
Poly clip_poly(const Poly& poly, const Poly& clip) {
    Poly out = poly; if (clip.size() < 3) return out;
    float area = 0; for (size_t i = 0; i < clip.size(); i++) { const Pt& p = clip[i]; const Pt& q = clip[(i + 1) % clip.size()]; area += p.x * q.y - q.x * p.y; }
    float sgn = area >= 0 ? 1.f : -1.f;
    for (size_t e = 0; e < clip.size() && !out.empty(); e++) {
        const Pt& A = clip[e]; const Pt& B = clip[(e + 1) % clip.size()]; Poly in; in.swap(out);
        auto side = [&](const Pt& p) { return sgn * ((B.x - A.x) * (p.y - A.y) - (B.y - A.y) * (p.x - A.x)); };
        for (size_t i = 0; i < in.size(); i++) {
            const Pt& P = in[i]; const Pt& Q = in[(i + 1) % in.size()]; float sp = side(P), sq = side(Q);
            if (sp >= 0) out.push_back(P);
            if ((sp >= 0) != (sq >= 0)) { float t = sp / (sp - sq); out.push_back({P.x + (Q.x - P.x) * t, P.y + (Q.y - P.y) * t, P.u + (Q.u - P.u) * t, P.v + (Q.v - P.v) * t}); }
        }
    }
    return out;
}

struct Frame { Aff toBuf; int w, h; std::vector<Poly> masks; uint32_t glView; long quads = 0; };

void draw_layer(Frame& F, uint32_t l, const Aff& parentToWin, float parentOpacity, int depth, Aff* viewRootOverride = nullptr, const float* viewSize = nullptr) {
    if (depth > 24) return;
    Props& p = props(l); if (getb(p, "hidden")) return;
    float opacity = parentOpacity * getf(p, "opacity", 0, 1.f); if (opacity <= 0.001f) return;
    float w = 0, h = 0, bx = 0, by = 0;
    if (has(p, "bounds", 4)) { bx = getf(p, "bounds", 0, 0); by = getf(p, "bounds", 1, 0); w = getf(p, "bounds", 2, 0); h = getf(p, "bounds", 3, 0); }
    else if (has(p, "frame", 4)) { w = getf(p, "frame", 2, 0); h = getf(p, "frame", 3, 0); }
    float ax = getf(p, "anchorPoint", 0, 0.5f), ay = getf(p, "anchorPoint", 1, 0.5f), px = 0, py = 0;
    if (has(p, "position", 2)) { px = getf(p, "position", 0, 0); py = getf(p, "position", 1, 0); }
    else if (has(p, "frame", 4)) { px = getf(p, "frame", 0, 0) + w * ax; py = getf(p, "frame", 1, 0) + h * ay; }
    Aff M = viewRootOverride ? *viewRootOverride : mul(parentToWin, mul(translate(px, py), mul(has(p, "affineTransform", 6) ? aff_cg(p, "affineTransform") : aff_3d(p, "transform"), translate(-ax * w, -ay * h))));
    if (viewSize) { w = viewSize[0]; h = viewSize[1]; }
    // own contents
    auto img = p.find("contents");
    if (img != p.end() && !img->second.empty() && img->second[0] && w > 0 && h > 0) {
        GLuint tex = texture_for(img->second[0]);
        if (tex) {
            float cx = getf(p, "contentsRect", 0, 0.f), cy = getf(p, "contentsRect", 1, 0.f), cw = getf(p, "contentsRect", 2, 1.f), ch = getf(p, "contentsRect", 3, 1.f);
            Aff toBuf = mul(F.toBuf, M); Poly q = {apply(toBuf, 0, 0, cx, cy), apply(toBuf, w, 0, cx + cw, cy), apply(toBuf, w, h, cx + cw, cy + ch), apply(toBuf, 0, h, cx, cy + ch)};
            for (auto& m : F.masks) { q = clip_poly(q, m); if (q.size() < 3) break; }
            if (q.size() >= 3) {
                p_glBindTexture(GL_TEXTURE_2D, tex); p_glColor4f(1, 1, 1, opacity); p_glBegin(6 /* GL_TRIANGLE_FAN */);
                for (auto& v : q) { p_glTexCoord2f(v.u, v.v); p_glVertex2f(v.x, (float)F.h - v.y); }          // buffer is top-left; GL's origin is bottom-left
                p_glEnd(); F.quads++;
            }
        }
    }
    bool mask = getb(p, "masksToBounds") && w > 0 && h > 0;
    if (mask) { Aff toBuf = mul(F.toBuf, M); F.masks.push_back({apply(toBuf, 0, 0), apply(toBuf, w, 0), apply(toBuf, w, h), apply(toBuf, 0, h)}); }
    auto subs = p.find("sublayers");
    if (subs != p.end()) { Aff child = mul(M, translate(-bx, -by)); auto kids = subs->second; for (uint32_t k : kids) draw_layer(F, k, child, opacity, depth + 1); }
    if (mask) F.masks.pop_back();
}

// A UIImage drawn into the rectangle (x, y, w, h) of a view's own coordinate space (M: view -> window).
void draw_image_rect(Frame& F, uint32_t img, const Aff& M, float x, float y, float w, float h, float alpha) {
    if (!img || w <= 0 || h <= 0) return; GLuint tex = texture_for(img); if (!tex) return;
    Aff toBuf = mul(F.toBuf, M); Poly q = {apply(toBuf, x, y, 0, 0), apply(toBuf, x + w, y, 1, 0), apply(toBuf, x + w, y + h, 1, 1), apply(toBuf, x, y + h, 0, 1)};
    for (auto& m : F.masks) { q = clip_poly(q, m); if (q.size() < 3) return; }
    p_glBindTexture(GL_TEXTURE_2D, tex); p_glColor4f(1, 1, 1, alpha); p_glBegin(6 /* GL_TRIANGLE_FAN */);
    for (auto& vtx : q) { p_glTexCoord2f(vtx.u, vtx.v); p_glVertex2f(vtx.x, (float)F.h - vtx.y); }
    p_glEnd(); F.quads++;
}
void draw_view(Frame& F, uint32_t v, const Aff& parentToWin, float parentAlpha, int depth) {
    if (depth > 24 || v == F.glView) return;                    // the OpenGL view itself is the scene we are drawing over
    Props& p = props(v); if (getb(p, "hidden")) return;
    float alpha = parentAlpha * getf(p, "alpha", 0, 1.f); if (alpha <= 0.001f) return;
    float w, h; Aff local; view_geometry(p, w, h, local); Aff M = mul(parentToWin, local);
    auto lay = p.find("layer");
    if (lay != p.end() && !lay->second.empty() && lay->second[0]) { float sz[2] = {w, h}; draw_layer(F, lay->second[0], M, alpha, 0, &M, sz); }
    if (std::getenv("MEG_TRACE_UI")) { Aff tb = mul(F.toBuf, M); float x0, y0, x1, y1; geom::point(tb, 0, 0, x0, y0); geom::point(tb, w, h, x1, y1);
        static std::set<uint32_t> seen; if (seen.insert(v).second) std::fprintf(stderr, "[ui] %s 0x%x %gx%g -> buffer (%.1f,%.1f)-(%.1f,%.1f) of %dx%d\n", host_class_of(v).c_str(), v, w, h, x0, y0, x1, y1, F.w, F.h); }
    for (const UIPart& part : ui_control_parts(v, host_class_of(v), w, h, 2.f))      // UILabel text, UISlider, UISwitch (ui_controls.cpp)
        draw_image_rect(F, part.img, M, part.x, part.y, part.w, part.h, alpha);
    auto subs = p.find("subviews"); if (subs != p.end()) { auto kids = subs->second; for (uint32_t k : kids) draw_view(F, k, M, alpha, depth + 1); }
}
}

long composite_uikit(int drawW, int drawH, uint32_t glView) {
    if (!glView) return 0;
    uint32_t window = 0; for (uint32_t r : ui_view_roots()) { HostObj* o = obj_of(r); if (o && o->cls == "UIWindow") window = r; }
    if (!window) return 0;
    Frame F; F.w = drawW; F.h = drawH; F.glView = glView;
    Props& gp = props(glView); float gw, gh; Aff gl; view_geometry(gp, gw, gh, gl);          // GL view: its local (buffer) space -> window space
    F.toBuf = inverse(gl);                                                                  // window -> buffer (top-left origin); y is flipped when drawing
    p_glPushAttrib(0xFFFFF); p_glPushClientAttrib(0xFFFFFFFF);
    p_glDisable(0x0B71 /* depth */); p_glDisable(0x0B50 /* lighting */); p_glDisable(0x0B44 /* cull */); p_glDisable(GL_SCISSOR_TEST); p_glDisable(0x0BC0 /* alpha test */);
    p_glEnable(0x0BE2 /* blend */); p_glBlendFunc(0x0302, 0x0303); p_glEnable(GL_TEXTURE_2D);
    p_glActiveTexture(0x84C0); p_glClientActiveTexture(0x84C0); p_glTexEnvi(0x2300, 0x2200, 0x2100 /* modulate */);
    p_glDisableClientState(0x8074); p_glDisableClientState(0x8076); p_glDisableClientState(0x8078); p_glDisableClientState(0x8075);
    p_glViewport(0, 0, drawW, drawH);                           // the projection below covers the whole drawable; the game's viewport may be
                                                                // smaller (480x320 of a 480x480 buffer), which squashed the overlay (restored by PopAttrib)
    p_glMatrixMode(0x1701); p_glPushMatrix(); p_glLoadIdentity(); p_glOrtho(0, drawW, 0, drawH, -1, 1);
    p_glMatrixMode(0x1700); p_glPushMatrix(); p_glLoadIdentity();
    auto subs = props(window).find("subviews");
    if (subs != props(window).end()) {                           // z-order: the OpenGL view is opaque, so views BELOW it in the window's subview list are hidden by it; draw only those above
        auto kids = subs->second; bool above = false;
        for (uint32_t k : kids) { if (k == glView) { above = true; continue; } if (above) draw_view(F, k, Aff(), 1.f, 0); }
    }
    p_glMatrixMode(0x1700); p_glPopMatrix(); p_glMatrixMode(0x1701); p_glPopMatrix();
    p_glPopClientAttrib(); p_glPopAttrib();
    return F.quads;
}

// One cutscene frame (top-down RGB) to the window, letterboxed, then swap. The game's GL state is saved and restored around it: attributes,
// client arrays, matrices and the framebuffer binding (the game keeps rendering into its own renderbuffer underneath).
bool gl_movie_frame(const uint8_t* rgb, int w, int h, const std::string& dumpName) {
    if (!dumpName.empty()) {
        if (FILE* f = std::fopen(dumpName.c_str(), "wb")) { std::fprintf(f, "P6\n%d %d\n255\n", w, h); std::fwrite(rgb, 1, (size_t)w * h * 3, f); std::fclose(f); }
    }
    if (!G.ok || !G.win) return false;
    if (G.winW <= 0 || G.winH <= 0) { G.winW = 2 * w; G.winH = 2 * h; SDL_SetWindowSize(G.win, G.winW, G.winH); }
    GLint fbo = 0; p_glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo);
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    p_glPushAttrib(0xFFFFF); p_glPushClientAttrib(0xFFFFFFFF);
    static GLuint tex = 0; static int tw = 0, th = 0;
    p_glActiveTexture(0x84C0); p_glClientActiveTexture(0x84C0);
    if (!tex) p_glGenTextures(1, &tex);
    p_glBindTexture(GL_TEXTURE_2D, tex);
    p_glPixelStorei(0x0CF5 /* GL_UNPACK_ALIGNMENT */, 1);
    if (tw != w || th != h) {
        p_glTexParameteri(GL_TEXTURE_2D, 0x2801, 0x2601); p_glTexParameteri(GL_TEXTURE_2D, 0x2800, 0x2601);   // min/mag LINEAR
        p_glTexParameteri(GL_TEXTURE_2D, 0x2802, 0x812F); p_glTexParameteri(GL_TEXTURE_2D, 0x2803, 0x812F);   // CLAMP_TO_EDGE
        p_glTexImage2D(GL_TEXTURE_2D, 0, 0x1907 /* RGB */, w, h, 0, 0x1907, GL_UNSIGNED_BYTE, rgb); tw = w; th = h;
    } else p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, 0x1907, GL_UNSIGNED_BYTE, rgb);
    p_glViewport(0, 0, G.winW, G.winH); p_glDisable(GL_SCISSOR_TEST);
    p_glClearColor(0, 0, 0, 1); p_glClear(0x4000 /* COLOR */);
    float sc = std::min((float)G.winW / w, (float)G.winH / h), qw = w * sc / G.winW, qh = h * sc / G.winH;   // aspect fit (MPMovieScalingModeAspectFit)
    float x0 = 0.5f - qw / 2, x1 = 0.5f + qw / 2, y0 = 0.5f - qh / 2, y1 = 0.5f + qh / 2;
    p_glDisable(0x0B71 /* depth */); p_glDisable(0x0B50 /* lighting */); p_glDisable(0x0B44 /* cull */); p_glDisable(0x0BE2 /* blend */); p_glDisable(0x0BC0 /* alpha test */);
    p_glEnable(GL_TEXTURE_2D); p_glTexEnvi(0x2300, 0x2200, 0x1E01 /* replace */); p_glColor4f(1, 1, 1, 1);
    p_glDisableClientState(0x8076); p_glDisableClientState(0x8075);                    // colour, normal arrays off
    p_glMatrixMode(0x1701); p_glPushMatrix(); p_glLoadIdentity(); p_glOrtho(0, 1, 0, 1, -1, 1);
    p_glMatrixMode(0x1700); p_glPushMatrix(); p_glLoadIdentity();
    const float v[8] = {x0, y0, x1, y0, x0, y1, x1, y1}, t[8] = {0, 1, 1, 1, 0, 0, 1, 0};     // image row 0 is the top
    p_glEnableClientState(0x8074); p_glVertexPointer(2, 0x1406 /* GL_FLOAT */, 0, v);
    p_glEnableClientState(0x8078); p_glTexCoordPointer(2, 0x1406, 0, t);
    p_glDrawArrays(0x0005 /* TRIANGLE_STRIP */, 0, 4);
    p_glMatrixMode(0x1700); p_glPopMatrix(); p_glMatrixMode(0x1701); p_glPopMatrix();
    p_glPopClientAttrib(); p_glPopAttrib();
    SDL_GL_SwapWindow(G.win);
    p_glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)fbo);
    return true;
}

static void present(Cpu* c) {
    (void)c; if (!G.ok) { G.frames++; return; }
    if (g_movieHidesGame) { G.frames++; input_pump_sdl(); return; }                    // a cutscene covers the screen
    GLint fbo = 0; p_glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo);
    G.frames++;
    if (g_compositeUI && G.drawView) { long q = composite_uikit(G.drawW, G.drawH, G.drawView); static long last = -1; if (q != last && g_traceTouch) { std::fprintf(stderr, "[ui] compositor drew %ld layer(s)\n", q); last = q; } }
    // visible screen = the game's viewport (falls back to the whole drawable)
    int sx = 0, sy = 0, sw = G.drawW, sh = G.drawH;
    if (G.vpArea > 0) { sx = G.vpX; sy = G.vpY; sw = G.vpW; sh = G.vpH; }
    if (G.win && (G.winW != 2 * sw || G.winH != 2 * sh)) { G.winW = 2 * sw; G.winH = 2 * sh; SDL_SetWindowSize(G.win, G.winW, G.winH); }
    if (!G.dumpDir.empty() && G.dumpMax > 0 && (G.frames % (uint64_t)G.dumpEvery) == 0) {
        std::vector<uint8_t> px((size_t)sw * sh * 4);
        p_glReadPixels(sx, sy, sw, sh, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        char name[64]; std::snprintf(name, sizeof name, "/frame_%05llu.ppm", (unsigned long long)G.frames);
        write_ppm(G.dumpDir + name, sw, sh, px); G.dumpMax--;
    }
    GLboolean scissor = p_glIsEnabled(GL_SCISSOR_TEST); if (scissor) p_glDisable(GL_SCISSOR_TEST);   // scissor would clip the blit
    p_glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)fbo); p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    p_glBlitFramebuffer(sx, sy, sx + sw, sy + sh, 0, 0, G.winW, G.winH, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    SDL_GL_SwapWindow(G.win);
    p_glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)fbo); if (scissor) p_glEnable(GL_SCISSOR_TEST);
    input_pump_sdl();                                                                  // window events: close, mouse (-> touches)
}
// Size of a CAEAGLLayer: a layer's size is its view's bounds (set explicitly) or frame (from initWithFrame:), else the layer's own bounds/frame,
// else the iPhone screen. The game runs in landscape, so its view is 480x320 even though the physical screen is 320x480.
static bool rect_wh(uint32_t obj, const char* key, int& w, int& h) {
    auto& p = props(obj); auto it = p.find(key); if (it == p.end() || it->second.size() < 4) return false;
    float fw, fh; std::memcpy(&fw, &it->second[2], 4); std::memcpy(&fh, &it->second[3], 4);
    if (fw <= 0 || fh <= 0) return false; w = (int)fw; h = (int)fh; return true;
}
static void layer_size(uint32_t layer, int& w, int& h) {
    w = 320; h = 480; if (!layer) return;
    auto& p = props(layer); auto own = p.find("owner");
    if (own != p.end() && !own->second.empty()) for (const char* k : {"bounds", "frame"}) if (rect_wh(own->second[0], k, w, h)) return;
    for (const char* k : {"bounds", "frame"}) if (rect_wh(layer, k, w, h)) return;
}
FN(e_initWithAPI) { /* returns self */ }
FN(e_setCurrent) { gl_init(); ret(c, 1); }                                              // +[EAGLContext setCurrentContext:] -> YES
FN(e_currentContext) { static uint32_t ctx = 0; (void)ctx; ret(c, 0); }
FN(e_renderbufferStorage) {                                                             // -renderbufferStorage:fromDrawable:  (target, layer)
    int w, h; layer_size(c->r[3], w, h); G.drawW = w; G.drawH = h;
    { auto& lp = props(c->r[3]); auto ow = lp.find("owner"); if (ow != lp.end() && !ow->second.empty()) G.drawView = ow->second[0]; }
    std::fprintf(stderr, "[gl] renderbufferStorage: drawable is %dx%d\n", w, h);
    if (G.win && (G.winW != 2 * w || G.winH != 2 * h)) { G.winW = 2 * w; G.winH = 2 * h; SDL_SetWindowSize(G.win, G.winW, G.winH); }   // window follows the drawable's aspect ratio
    if (G.ok) p_glRenderbufferStorage(c->r[2], GL_RGBA8, w, h);
    ret(c, 1);
}
FN(e_present) { present(c); ret(c, 1); }

void register_gl() {
    struct { const char* n; void (*f)(Cpu*); } t[] = {
        {"_glActiveTexture", g_glActiveTexture}, {"_glAlphaFunc", g_glAlphaFunc}, {"_glBindFramebufferOES", g_glBindFramebufferOES},
        {"_glBindRenderbufferOES", g_glBindRenderbufferOES}, {"_glBindTexture", g_glBindTexture}, {"_glBlendFunc", g_glBlendFunc},
        {"_glCheckFramebufferStatusOES", g_glCheckFramebufferStatusOES}, {"_glClear", g_glClear}, {"_glClearColor", g_glClearColor},
        {"_glClientActiveTexture", g_glClientActiveTexture}, {"_glColor4f", g_glColor4f}, {"_glColor4ub", g_glColor4ub}, {"_glColorMask", g_glColorMask},
        {"_glColorPointer", g_glColorPointer}, {"_glCompressedTexImage2D", g_glCompressedTexImage2D}, {"_glDeleteFramebuffersOES", g_glDeleteFramebuffersOES},
        {"_glDeleteRenderbuffersOES", g_glDeleteRenderbuffersOES}, {"_glDeleteTextures", g_glDeleteTextures}, {"_glDepthFunc", g_glDepthFunc},
        {"_glDepthMask", g_glDepthMask}, {"_glDisable", g_glDisable}, {"_glDisableClientState", g_glDisableClientState}, {"_glDrawArrays", g_glDrawArrays},
        {"_glDrawElements", g_glDrawElements}, {"_glEnable", g_glEnable}, {"_glEnableClientState", g_glEnableClientState},
        {"_glFramebufferRenderbufferOES", g_glFramebufferRenderbufferOES}, {"_glFrontFace", g_glFrontFace}, {"_glFrustumf", g_glFrustumf},
        {"_glGenFramebuffersOES", g_glGenFramebuffersOES}, {"_glGenRenderbuffersOES", g_glGenRenderbuffersOES}, {"_glGenTextures", g_glGenTextures},
        {"_glGetError", g_glGetError}, {"_glGetFloatv", g_glGetFloatv}, {"_glGetIntegerv", g_glGetIntegerv},
        {"_glGetRenderbufferParameterivOES", g_glGetRenderbufferParameterivOES}, {"_glGetString", g_glGetString}, {"_glIsEnabled", g_glIsEnabled},
        {"_glLineWidth", g_glLineWidth}, {"_glLoadIdentity", g_glLoadIdentity}, {"_glLoadMatrixf", g_glLoadMatrixf}, {"_glMaterialfv", g_glMaterialfv},
        {"_glMatrixMode", g_glMatrixMode}, {"_glMultMatrixf", g_glMultMatrixf}, {"_glNormalPointer", g_glNormalPointer}, {"_glOrthof", g_glOrthof},
        {"_glPixelStorei", g_glPixelStorei}, {"_glPointSize", g_glPointSize}, {"_glPolygonOffset", g_glPolygonOffset}, {"_glPopMatrix", g_glPopMatrix},
        {"_glPushMatrix", g_glPushMatrix}, {"_glReadPixels", g_glReadPixels}, {"_glRenderbufferStorageOES", g_glRenderbufferStorageOES},
        {"_glRotatef", g_glRotatef}, {"_glScalef", g_glScalef}, {"_glScissor", g_glScissor}, {"_glShadeModel", g_glShadeModel},
        {"_glTexCoordPointer", g_glTexCoordPointer}, {"_glTexEnvf", g_glTexEnvf}, {"_glTexEnvfv", g_glTexEnvfv}, {"_glTexEnvi", g_glTexEnvi},
        {"_glTexImage2D", g_glTexImage2D}, {"_glTexParameterf", g_glTexParameterf}, {"_glTexParameteri", g_glTexParameteri},
        {"_glTexSubImage2D", g_glTexSubImage2D}, {"_glTranslatef", g_glTranslatef}, {"_glVertexPointer", g_glVertexPointer}, {"_glViewport", g_glViewport},
    };
    for (auto& e : t) reg(e.n, e.f);
    (void)word_at;

    add_super("EAGLContext", "NSObject"); add_super("CAEAGLLayer", "CALayer");
    inst_method("EAGLContext", "initWithAPI:", e_initWithAPI); cls_method("EAGLContext", "setCurrentContext:", e_setCurrent);
    cls_method("EAGLContext", "currentContext", e_currentContext);
    inst_method("EAGLContext", "renderbufferStorage:fromDrawable:", e_renderbufferStorage); inst_method("EAGLContext", "presentRenderbuffer:", e_present);
}
}
