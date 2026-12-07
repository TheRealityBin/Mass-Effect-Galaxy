// Mouse -> UIKit touch events.
//
// The game reads touches in -[iPhoneOGLVideo touchesBegan/Moved/Ended:withEvent:] (and in a few UIKit overlay views). Each handler receives an NSSet of
// UITouch objects and calls -locationInView: / -tapCount. A left mouse press creates one UITouch that lives from Began through Moved* to Ended.
//
// Pipeline:  SDL mouse event -> raw queue (input_pump_sdl) -> run loop (input_deliver) -> view-local point -> touchesXxx:withEvent: message.
// Delivery happens only from the run loop, never from inside another guest call, which matches how UIKit dispatches events.
//
// Test hooks: --inject "F:down:X,Y;F:move:X,Y;F:up:X,Y;F:click:X,Y" pushes synthetic SDL events when timer firing F is reached. X,Y are in game screen
// coordinates (480x320, origin top-left). --trace-touch logs every delivered touch.
#include "objc_internal.h"
#include "uikit_geom.h"
#include <SDL.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

using namespace megrt;

namespace hle {
bool g_traceTouch = false;

namespace {
struct Raw { int type; float wx, wy; };           // 0 = down, 1 = move, 2 = up (window pixels)
std::vector<Raw> g_queue;
bool g_leftDown = false;
double g_ptrX = 0, g_ptrY = 0, g_ptrVX = 0, g_ptrVY = 0; bool g_ptrDown = false, g_ptrInit = false;   // virtual pointer driven by the gamepad's right stick (window pixels)

struct Scripted { int frame; int type; float sx, sy; };
std::vector<Scripted> g_script;

// the single live touch
uint32_t g_touch = 0, g_view = 0;
int g_tapCount = 0; float g_lastDownX = -1000, g_lastDownY = -1000; double g_lastDownT = -1000;
double now_s() { static auto t0 = std::chrono::steady_clock::now(); return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); }


// ---- accelerometer emulation ---------------------------------------------------------------------------------------------------------------------------
// The game steers by tilting the device. We keep a "move" input (screen-right / screen-up, each -1..1) from WASD or the left stick and convert it to the
// gravity vector a tilted device would report (UIAcceleration is gravity in device axes: flat face-up = (0, 0, -1)). A single UIAcceleration object is reused for
// every sample because the guest-visible allocation area is small (60 samples/s would exhaust it in minutes).
double g_moveX = 0, g_moveY = 0;                  // keyboard / left stick, screen-right and screen-up
double g_stickX = 0, g_stickY = 0;                // gamepad left stick (kept separate so keys and stick combine)
bool g_keyL = false, g_keyR = false, g_keyU = false, g_keyD = false;
bool g_rawTiltSet = false; double g_rawTilt[3] = {0, 0, -1};     // --tilt overrides the model with an explicit device-frame vector (for calibration)
double g_accInterval = 0.1, g_accNext = 0; uint32_t g_accDelegate = 0, g_accObj = 0, g_accelerometer = 0;
// Tilt model. The game is played in landscape, held tilted toward the player. maxTiltDeg is how far a full deflection leans the device from neutral.
// Calibrated against the running game (see STATUS.md): landscape with the home button on the right, so screen-up = device +x and screen-right = device -y.
struct TiltModel { double maxTiltDeg = 30.0; double neutralDeg = 0.0; bool swapXY = true; double signX = -1.0, signY = 1.0; } g_model;
struct ScriptedMove { int frame; double mx, my; bool raw; double x, y, z; };
std::vector<ScriptedMove> g_moves;

void log_input(const char* why) {                // --trace-touch: show every change of the emulated controls
    if (!g_traceTouch) return;
    std::fprintf(stderr, "[input] %-9s move=(%+.2f,%+.2f) stick=(%+.2f,%+.2f) pointer=(%.0f,%.0f)%s\n", why, g_moveX, g_moveY, g_stickX, g_stickY, g_ptrX, g_ptrY, g_ptrDown ? " PRESSED" : "");
}
void compute_accel(double& ax, double& ay, double& az) {
    if (g_rawTiltSet) { ax = g_rawTilt[0]; ay = g_rawTilt[1]; az = g_rawTilt[2]; static uint32_t r2 = 12345u; auto n2 = [&]() { r2 = r2 * 1664525u + 1013904223u; return ((double)((r2 >> 8) & 0xFFFF) / 65535.0 - 0.5) * 0.004; }; ax += n2(); ay += n2(); az += n2(); return; }
    double mx = std::max(-1.0, std::min(1.0, g_moveX + g_stickX)), my = std::max(-1.0, std::min(1.0, g_moveY + g_stickY));
    const double r = 3.14159265358979323846 / 180.0, tx = mx * g_model.maxTiltDeg * r, ty = my * g_model.maxTiltDeg * r, n = g_model.neutralDeg * r;
    // gravity components along the two screen axes for lean angles tx (rightwards) and ty (upwards), from a neutral lean n toward the player
    double gx = std::sin(tx), gy = std::sin(ty), gz = -std::sqrt(std::max(0.0, 1.0 - gx * gx - gy * gy));
    (void)n;
    // screen axes -> device axes. Landscape: screen-right and screen-up are the device's -y and +x (or the reverse), which swapXY/signs select.
    double dx = g_model.swapXY ? gy * g_model.signY : gx * g_model.signX, dy = g_model.swapXY ? gx * g_model.signX : gy * g_model.signY;
    ax = dx; ay = dy; az = gz;
    // Real accelerometers are never perfectly still: the sensor noise (~ +-0.002 g) means a new sample differs from the last one almost every time. The game
    // depends on that: createAccelMoveEvent only posts an event for an axis whose value CHANGED, and the player behavior calibrates its neutral posture from the
    // first event after the level loads. A perfectly constant emulated reading would never trigger that calibration. Deterministic pseudo-noise keeps runs reproducible.
    static uint32_t rng = 0x9E3779B9u; auto noise = [&]() { rng = rng * 1664525u + 1013904223u; return ((double)((rng >> 8) & 0xFFFF) / 65535.0 - 0.5) * 0.004; };
    ax += noise(); ay += noise(); az += noise();
}

uint32_t fbits(float f) { uint32_t w; std::memcpy(&w, &f, 4); return w; }
float bitsf(uint32_t w) { float f; std::memcpy(&f, &w, 4); return f; }
uint32_t make_set(const std::vector<uint32_t>& items) { uint32_t s = new_obj("NSSet"); obj_of(s)->items = items; return s; }

// window pixel -> the game's view-local (UIKit, origin top-left) coordinates.
// The game renders into a (possibly larger) buffer and only the region addressed by its viewport is the visible screen. GL's origin is bottom-left.
bool to_view(const GlGeometry& g, float wx, float wy, float& vx, float& vy) {
    if (!g.valid || g.winW <= 0 || g.winH <= 0 || g.vpW <= 0 || g.vpH <= 0) return false;
    vx = (float)g.vpX + wx * (float)g.vpW / (float)g.winW;
    vy = (float)(g.drawH - (g.vpY + g.vpH)) + wy * (float)g.vpH / (float)g.winH;
    return true;
}
void set_loc(uint32_t t, float x, float y, bool keepPrev) {
    auto& p = props(t); if (!keepPrev) p["prev"] = p.count("loc") ? p["loc"] : std::vector<uint32_t>{fbits(x), fbits(y)};
    p["loc"] = {fbits(x), fbits(y)};
}
uint32_t g_set = 0, g_event = 0;                                   // reused for every delivery: the guest-visible allocation area is small
void ensure_event() { if (!g_set) g_set = new_obj("NSSet"); if (!g_event) g_event = new_obj("UIEvent"); }
void dispatch(Cpu* c, const char* sel, uint32_t touch) {
    ensure_event(); obj_of(g_set)->items = {touch}; props(g_event)["touches"] = {g_set};
    send(c, g_view, sel, g_set, g_event);
}
// Would UIKit deliver this touch to anything? True if the hit view or a superview below the window handles touches (a game class
// with touchesBegan:withEvent:, or a UIControl), or if the hit view is visibly drawn (a background colour or an image), as a dialog is.
// When false, a device would drop the touch at the window; here it goes to the game's OpenGL view instead. That matters for the Options
// screen: its transparent 401x198 UIKit view overlaps the game's own GL "BACK" button, which then only worked at its bottom edge.
bool touch_has_taker(uint32_t hit) {
    auto drawn = [](uint32_t v) {
        auto& p = props(v); auto bg = p.find("backgroundColor");
        if (bg != p.end() && !bg->second.empty() && bg->second[0]) { auto& cp = props(bg->second[0]); auto rgba = cp.find("rgba"); if (rgba != cp.end() && rgba->second.size() >= 4 && geom::wf(rgba->second[3]) > 0.01f) return true; }
        auto lay = p.find("layer"); if (lay != p.end() && !lay->second.empty() && lay->second[0]) { auto& lp = props(lay->second[0]); auto ct = lp.find("contents"); if (ct != lp.end() && !ct->second.empty() && ct->second[0]) return true; }
        return false;
    };
    if (drawn(hit)) return true;
    for (uint32_t v = hit, guard = 0; v && guard < 32; v = geom::superview_of(v), guard++) {
        HostObj* o = obj_of(v); if (o && o->cls == "UIWindow") break;
        if (responds(v, "touchesBegan:withEvent:") || responds(v, "touchesEnded:withEvent:")) return true;
        for (std::string k = host_class_of(v); !k.empty() && k != "NSObject"; k = host_superclass(k)) if (k == "UIControl") return true;
    }
    return false;
}
uint32_t find_window() { for (uint32_t r : ui_view_roots()) { HostObj* o = obj_of(r); if (o && o->cls == "UIWindow") return r; } return 0; }
}

// ---------------------------------------------------------------------------------------------------------------------------------------------
void input_pump_sdl() {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (movie_active()) {                                   // a cutscene covers the screen: presses go to it, not to the game
            // A click skips only if it began during the movie: the button press that STARTED the movie (e.g. YES on the new-game dialog,
            // which acts on touch-down) must not skip it with its own release.
            static bool armed = false;
            if (e.type == SDL_MOUSEBUTTONDOWN && e.button.button == SDL_BUTTON_LEFT) armed = true;
            bool press = (e.type == SDL_MOUSEBUTTONUP && e.button.button == SDL_BUTTON_LEFT && armed)
                      || (e.type == SDL_KEYDOWN && !e.key.repeat && (e.key.keysym.sym == SDLK_ESCAPE || e.key.keysym.sym == SDLK_RETURN || e.key.keysym.sym == SDLK_SPACE))
                      || (e.type == SDL_CONTROLLERBUTTONDOWN && (e.cbutton.button == SDL_CONTROLLER_BUTTON_A || e.cbutton.button == SDL_CONTROLLER_BUTTON_B || e.cbutton.button == SDL_CONTROLLER_BUTTON_START));
            if (e.type == SDL_MOUSEBUTTONUP && e.button.button == SDL_BUTTON_LEFT) armed = false;
            if (press && movie_request_skip()) std::fprintf(stderr, "[input] skip cutscene\n");
            if (e.type == SDL_MOUSEBUTTONDOWN || e.type == SDL_MOUSEBUTTONUP || e.type == SDL_MOUSEMOTION) { g_leftDown = false; continue; }
            if (e.type == SDL_CONTROLLERBUTTONDOWN || e.type == SDL_CONTROLLERBUTTONUP) continue;
            if ((e.type == SDL_KEYDOWN || e.type == SDL_KEYUP) && (e.key.keysym.sym == SDLK_ESCAPE || e.key.keysym.sym == SDLK_RETURN || e.key.keysym.sym == SDLK_SPACE)) continue;
        }
        switch (e.type) {
            case SDL_QUIT: std::fprintf(stderr, "[input] window closed\n"); std::fflush(nullptr); std::_Exit(0);
            case SDL_MOUSEBUTTONDOWN: if (e.button.button == SDL_BUTTON_LEFT) { g_leftDown = true; g_queue.push_back({0, (float)e.button.x, (float)e.button.y}); } break;
            case SDL_MOUSEMOTION: if (g_leftDown && (e.motion.state & SDL_BUTTON_LMASK)) g_queue.push_back({1, (float)e.motion.x, (float)e.motion.y}); break;
            case SDL_MOUSEBUTTONUP: if (e.button.button == SDL_BUTTON_LEFT && g_leftDown) { g_leftDown = false; g_queue.push_back({2, (float)e.button.x, (float)e.button.y}); } break;
            case SDL_KEYDOWN: case SDL_KEYUP: {
                bool d = e.type == SDL_KEYDOWN; if (e.key.repeat) break;
                switch (e.key.keysym.sym) {
                    case SDLK_a: case SDLK_LEFT:  g_keyL = d; break; case SDLK_d: case SDLK_RIGHT: g_keyR = d; break;
                    case SDLK_w: case SDLK_UP:    g_keyU = d; break; case SDLK_s: case SDLK_DOWN:  g_keyD = d; break;
                    case SDLK_ESCAPE: if (d) { std::fprintf(stderr, "[input] Escape pressed: exiting\n"); std::fflush(nullptr); std::_Exit(0); } break;
                    default: break;
                }
                g_moveX = (g_keyR ? 1.0 : 0.0) - (g_keyL ? 1.0 : 0.0); g_moveY = (g_keyU ? 1.0 : 0.0) - (g_keyD ? 1.0 : 0.0); log_input("key");
                break; }
            case SDL_CONTROLLERDEVICEADDED: {
                if (SDL_IsGameController(e.cdevice.which) && SDL_GameControllerOpen(e.cdevice.which)) std::fprintf(stderr, "[input] game controller connected: %s\n", SDL_GameControllerNameForIndex(e.cdevice.which));
                break; }
            case SDL_CONTROLLERAXISMOTION: {
                // Left stick = tilt. Right stick = virtual pointer (below). Dead zone 0.15, then rescaled so the useful range is smooth.
                double v = e.caxis.value / 32767.0; double dz = 0.15; double a = std::fabs(v) < dz ? 0.0 : (std::fabs(v) - dz) / (1.0 - dz) * (v < 0 ? -1.0 : 1.0);
                switch (e.caxis.axis) {
                    case SDL_CONTROLLER_AXIS_LEFTX: g_stickX = a; break;
                    case SDL_CONTROLLER_AXIS_LEFTY: g_stickY = -a; break;                       // stick up is negative; our "up" is positive
                    case SDL_CONTROLLER_AXIS_RIGHTX: g_ptrVX = a; break;
                    case SDL_CONTROLLER_AXIS_RIGHTY: g_ptrVY = a; break;
                    default: break;
                }
                log_input("stick");
                break; }
            case SDL_CONTROLLERBUTTONDOWN: case SDL_CONTROLLERBUTTONUP: {
                bool d = e.type == SDL_CONTROLLERBUTTONDOWN;                                     // A or right shoulder acts as a screen press at the virtual pointer
                if ((e.cbutton.button == SDL_CONTROLLER_BUTTON_A || e.cbutton.button == SDL_CONTROLLER_BUTTON_RIGHTSHOULDER) && d != g_ptrDown) {
                    if (!g_ptrInit) { GlGeometry gg = gl_geometry(); if (gg.winW > 0) { g_ptrX = gg.winW / 2.0; g_ptrY = gg.winH / 2.0; g_ptrInit = true; } }
                    g_ptrDown = d; g_queue.push_back({d ? 0 : 2, (float)g_ptrX, (float)g_ptrY}); g_leftDown = d; log_input(d ? "pad-down" : "pad-up");
                }
                break; }
            default: break;
        }
    }
}

void input_inject_parse(const std::string& spec) {
    std::stringstream ss(spec); std::string item;
    while (std::getline(ss, item, ';')) {
        int f = 0, used = 0; char kind[16] = {0};
        if (std::sscanf(item.c_str(), "%d:%15[a-z]:%n", &f, kind, &used) < 2 || used == 0) { std::fprintf(stderr, "[input] bad --inject item '%s'\n", item.c_str()); continue; }
        std::string k = kind, arg = item.substr((size_t)used); float x = 0, y = 0;
        if (k == "keydown" || k == "keyup") { g_script.push_back({f, k == "keydown" ? 10 : 11, (float)(arg.empty() ? 0 : arg[0]), 0}); continue; }         // F:keydown:w
        if (k == "lstick" || k == "rstick") { if (std::sscanf(arg.c_str(), "%f,%f", &x, &y) == 2) g_script.push_back({f, k == "lstick" ? 12 : 13, x, y}); continue; }   // F:lstick:x,y (-1..1)
        if (k == "padbtn") { g_script.push_back({f, arg == "down" ? 14 : 15, 0, 0}); continue; }                                                                // F:padbtn:down|up  (A button)
        if (std::sscanf(arg.c_str(), "%f,%f", &x, &y) != 2) { std::fprintf(stderr, "[input] bad --inject item '%s'\n", item.c_str()); continue; }
        if (k == "click") { g_script.push_back({f, 0, x, y}); g_script.push_back({f + 4, 2, x, y}); }
        else if (k == "down") g_script.push_back({f, 0, x, y}); else if (k == "move") g_script.push_back({f, 1, x, y}); else if (k == "up") g_script.push_back({f, 2, x, y});
        else std::fprintf(stderr, "[input] unknown --inject kind '%s'\n", kind);
    }
}

// Called once per timer firing: push the scripted events due at this frame as real SDL events (so the SDL translation above is exercised too).
void input_tick(int frame) {
    for (auto& m : g_moves) if (m.frame == frame) { if (m.raw) { g_rawTiltSet = true; g_rawTilt[0] = m.x; g_rawTilt[1] = m.y; g_rawTilt[2] = m.z; } else { g_rawTiltSet = false; g_moveX = m.mx; g_moveY = m.my; } }
    GlGeometry g = gl_geometry();
    for (auto& s : g_script) {
        if (s.frame != frame) continue;
        SDL_Event e; std::memset(&e, 0, sizeof e);
        if (s.type == 10 || s.type == 11) { e.type = s.type == 10 ? SDL_KEYDOWN : SDL_KEYUP; e.key.state = s.type == 10 ? SDL_PRESSED : SDL_RELEASED; e.key.keysym.sym = (SDL_Keycode)(int)s.sx; SDL_PushEvent(&e); continue; }
        if (s.type == 12 || s.type == 13) {                                                    // controller sticks: values -1..1 -> SDL's signed 16-bit range (y is inverted: up is negative)
            e.type = SDL_CONTROLLERAXISMOTION; e.caxis.axis = s.type == 12 ? SDL_CONTROLLER_AXIS_LEFTX : SDL_CONTROLLER_AXIS_RIGHTX; e.caxis.value = (Sint16)(s.sx * 32767); SDL_PushEvent(&e);
            e.caxis.axis = s.type == 12 ? SDL_CONTROLLER_AXIS_LEFTY : SDL_CONTROLLER_AXIS_RIGHTY; e.caxis.value = (Sint16)(-s.sy * 32767); SDL_PushEvent(&e); continue; }
        if (s.type == 14 || s.type == 15) { e.type = s.type == 14 ? SDL_CONTROLLERBUTTONDOWN : SDL_CONTROLLERBUTTONUP; e.cbutton.button = SDL_CONTROLLER_BUTTON_A; SDL_PushEvent(&e); continue; }
        if (!g.valid || g.vpW <= 0) continue;
        float wx = s.sx * (float)g.winW / (float)g.vpW, wy = s.sy * (float)g.winH / (float)g.vpH;
        if (s.type == 1) { e.type = SDL_MOUSEMOTION; e.motion.x = (int)wx; e.motion.y = (int)wy; e.motion.state = SDL_BUTTON_LMASK; }
        else { e.type = s.type == 0 ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP; e.button.button = SDL_BUTTON_LEFT; e.button.x = (int)wx; e.button.y = (int)wy; e.button.state = s.type == 0 ? SDL_PRESSED : SDL_RELEASED; }
        SDL_PushEvent(&e);
    }
}

void input_deliver(Cpu* c) {
    input_pump_sdl();
    if (g_ptrVX != 0 || g_ptrVY != 0) {                                                       // right stick: move the virtual pointer (window pixels)
        static double last = now_s(); double t = now_s(), dt = g_realtime ? std::min(0.05, t - last) : 0.004; last = t; GlGeometry gg = gl_geometry();   // headless runs advance 4 ms per firing
        if (gg.winW > 0) {
            if (!g_ptrInit) { g_ptrX = gg.winW / 2.0; g_ptrY = gg.winH / 2.0; g_ptrInit = true; } g_ptrX = std::max(0.0, std::min((double)gg.winW - 1, g_ptrX + g_ptrVX * 600.0 * dt)); g_ptrY = std::max(0.0, std::min((double)gg.winH - 1, g_ptrY + g_ptrVY * 600.0 * dt));
                           if (g_ptrDown) g_queue.push_back({1, (float)g_ptrX, (float)g_ptrY}); }
    }
    if (g_queue.empty()) return;
    GlGeometry g = gl_geometry();
    std::vector<Raw> q; q.swap(g_queue);
    if (!g.valid || !g.view) { if (g_traceTouch) std::fprintf(stderr, "[touch] dropped %zu event(s): no OpenGL view yet\n", q.size()); return; }
    for (const Raw& r : q) {
        float vx, vy; if (!to_view(g, r.wx, r.wy, vx, vy)) continue;
        if (r.type == 0) {                                                                      // began
            double t = now_s(); float dx = vx - g_lastDownX, dy = vy - g_lastDownY;
            g_tapCount = (t - g_lastDownT < 0.35 && dx * dx + dy * dy < 15 * 15) ? g_tapCount + 1 : 1;
            g_lastDownT = t; g_lastDownX = vx; g_lastDownY = vy;
            g_touch = new_obj("UITouch");
            float px, py; geom::point(geom::view_to_window(g.view), vx, vy, px, py);                  // touch locations are kept in WINDOW space
            ensure_event(); uint32_t window = find_window(), target = g.view;
            if (window) { uint32_t hit = send3(c, window, "hitTest:withEvent:", geom::fw(px), geom::fw(py), g_event); if (hit && hit != window) target = hit; }
            if (target != g.view && !touch_has_taker(target)) {                // deliberate deviation, see touch_has_taker()
                if (g_traceTouch) std::fprintf(stderr, "[touch] %s is a transparent overlay that ignores touches -> passed to the game's view\n", objc_description(target).c_str());
                target = g.view;
            }
            g_view = target;
            set_loc(g_touch, px, py, false); props(g_touch)["tap"] = {(uint32_t)g_tapCount}; props(g_touch)["phase"] = {0}; props(g_touch)["view"] = {g_view};
            std::vector<uint32_t> tt; tt.push_back(fbits((float)t)); props(g_touch)["ts"] = tt;
            if (g_traceTouch) std::fprintf(stderr, "[touch] began  window-px(%.0f,%.0f) -> gl-view(%.1f,%.1f) -> UIWindow(%.1f,%.1f) tap=%d target=%s\n", r.wx, r.wy, vx, vy, px, py, g_tapCount, objc_description(g_view).c_str());
            dispatch(c, "touchesBegan:withEvent:", g_touch);
        } else if (g_touch) {
            float px, py; geom::point(geom::view_to_window(g.view), vx, vy, px, py);
            set_loc(g_touch, px, py, false); props(g_touch)["phase"] = {r.type == 1 ? 1u : 3u};
            if (g_traceTouch) std::fprintf(stderr, "[touch] %-6s window-px(%.0f,%.0f) -> UIWindow(%.1f,%.1f) target=%s\n", r.type == 1 ? "moved" : "ended", r.wx, r.wy, px, py, objc_description(g_view).c_str());
            dispatch(c, r.type == 1 ? "touchesMoved:withEvent:" : "touchesEnded:withEvent:", g_touch);
            if (r.type == 2) { send(c, g_touch, "release"); g_touch = 0; }
        }
    }
}

// --move "F:mx,my;..." sets the move input (screen-right, screen-up in -1..1) at timer firing F.  --tilt "F:x,y,z;..." forces an explicit device-frame vector (calibration).
void input_script_moves(const std::string& spec, bool raw) {
    std::stringstream ss(spec); std::string item;
    while (std::getline(ss, item, ';')) {
        int f = 0; double a = 0, b = 0, c = 0; ScriptedMove m{}; m.raw = raw;
        int n = std::sscanf(item.c_str(), raw ? "%d:%lf,%lf,%lf" : "%d:%lf,%lf", &f, &a, &b, &c);
        if (n < (raw ? 4 : 3)) { std::fprintf(stderr, "[input] bad %s item '%s'\n", raw ? "--tilt" : "--move", item.c_str()); continue; }
        m.frame = f; if (raw) { m.x = a; m.y = b; m.z = c; } else { m.mx = a; m.my = b; }
        g_moves.push_back(m);
    }
}
// --tilt-model "deg=30,swap=1,sx=1,sy=1": calibration knobs for the move -> device-axes mapping.
void input_set_tilt_model(const std::string& spec) {
    std::stringstream ss(spec); std::string kv;
    while (std::getline(ss, kv, ',')) { auto eq = kv.find('='); if (eq == std::string::npos) continue; std::string k = kv.substr(0, eq); double v = std::atof(kv.c_str() + eq + 1);
        if (k == "deg") g_model.maxTiltDeg = v; else if (k == "swap") g_model.swapXY = v != 0; else if (k == "sx") g_model.signX = v; else if (k == "sy") g_model.signY = v; }
}
// Deliver UIAcceleration samples to the delegate at the interval it asked for, on the (virtual or real) run-loop clock.
void input_accel_tick(Cpu* c, double vnow) {
    if (!g_accDelegate || vnow < g_accNext) return;
    g_accNext = vnow + std::max(0.001, g_accInterval);
    double ax, ay, az; compute_accel(ax, ay, az);
    if (!g_accObj) g_accObj = new_obj("UIAcceleration");
    auto put = [&](const char* k, double v) { uint64_t b; std::memcpy(&b, &v, 8); props(g_accObj)[k] = {(uint32_t)b, (uint32_t)(b >> 32)}; };
    put("x", ax); put("y", ay); put("z", az); put("t", vnow);
    static uint32_t accel = 0; if (!accel) { auto it = g_img->importAddr.find("_OBJC_CLASS_$_UIAccelerometer"); (void)it; }
    send(c, g_accDelegate, "accelerometer:didAccelerate:", g_accelerometer, g_accObj);
}

// ---------------------------------------------------------------------------------------------------------------------------------------------
static void put_point(uint32_t out, const std::vector<uint32_t>& w) { wr32(out, w.size() > 0 ? w[0] : 0); wr32(out + 4, w.size() > 1 ? w[1] : 0); }
#define FN(n) static void n(Cpu* c)
static void touch_point(Cpu* c, const char* key) {                                           // stret: r0 = out, r1 = the UITouch, r3 = the view argument (nil = window space)
    auto& w = props(c->r[1])[key]; float wx = w.size() > 0 ? bitsf(w[0]) : 0, wy = w.size() > 1 ? bitsf(w[1]) : 0, x = wx, y = wy;
    if (c->r[3]) geom::point(geom::inverse(geom::view_to_window(c->r[3])), wx, wy, x, y);
    wr32(c->r[0], fbits(x)); wr32(c->r[0] + 4, fbits(y));
}
FN(t_loc)  { touch_point(c, "loc"); }
FN(t_prev) { touch_point(c, "prev"); }
FN(t_tap)  { auto& p = props(c->r[0])["tap"]; ret(c, p.empty() ? 1u : p[0]); }
FN(t_phase){ auto& p = props(c->r[0])["phase"]; ret(c, p.empty() ? 0u : p[0]); }
FN(t_time) { auto& p = props(c->r[0])["ts"]; retd(c, p.empty() ? 0.0 : (double)bitsf(p[0])); }
FN(t_view) { auto& p = props(c->r[0])["view"]; ret(c, p.empty() ? 0u : p[0]); }
FN(e_all)  { auto& p = props(c->r[0])["touches"]; ret(c, p.empty() ? 0u : p[0]); }
FN(e_time) { retd(c, now_s()); }
FN(s_any)  { HostObj* o = obj_of(c->r[0]); ret(c, o && !o->items.empty() ? o->items[0] : 0u); }
FN(s_count){ HostObj* o = obj_of(c->r[0]); ret(c, o ? (uint32_t)o->items.size() : 0u); }
FN(s_all)  { HostObj* o = obj_of(c->r[0]); uint32_t a = new_obj("NSMutableArray"); if (o) obj_of(a)->items = o->items; ret(c, a); }
FN(s_has)  { HostObj* o = obj_of(c->r[0]); bool f = false; if (o) for (uint32_t x : o->items) f |= x == c->r[2]; ret(c, f ? 1u : 0u); }
FN(s_fast) {                                                                                  // for (t in touches): one batch, then done
    HostObj* o = obj_of(c->r[0]); uint32_t st = c->r[2];
    if (!o || rd32(st) != 0) { if (uint32_t buf = rd32(st + 12)) { gfree(buf); wr32(st + 12, 0); } ret(c, 0); return; }
    uint32_t n = (uint32_t)o->items.size(), buf = gmalloc(4 * std::max(n, 1u));
    for (uint32_t i = 0; i < n; i++) wr32(buf + 4 * i, o->items[i]);
    static uint32_t mutations = 0; if (!mutations) mutations = gdata(4);
    wr32(st, 1); wr32(st + 4, buf); wr32(st + 8, mutations); wr32(st + 12, buf); ret(c, n);
}

FN(acc_x) { auto& p = props(c->r[0])["x"]; uint64_t b = p.size() > 1 ? ((uint64_t)p[1] << 32 | p[0]) : 0; double v; std::memcpy(&v, &b, 8); retd(c, v); }
FN(acc_y) { auto& p = props(c->r[0])["y"]; uint64_t b = p.size() > 1 ? ((uint64_t)p[1] << 32 | p[0]) : 0; double v; std::memcpy(&v, &b, 8); retd(c, v); }
FN(acc_z) { auto& p = props(c->r[0])["z"]; uint64_t b = p.size() > 1 ? ((uint64_t)p[1] << 32 | p[0]) : 0; double v; std::memcpy(&v, &b, 8); retd(c, v); }
FN(acc_t) { auto& p = props(c->r[0])["t"]; uint64_t b = p.size() > 1 ? ((uint64_t)p[1] << 32 | p[0]) : 0; double v; std::memcpy(&v, &b, 8); retd(c, v); }
FN(accm_shared) { if (!g_accelerometer) g_accelerometer = new_obj("UIAccelerometer"); ret(c, g_accelerometer); }
FN(accm_interval) { g_accInterval = argd(c, 2); }                                                  // NSTimeInterval is a double in r2:r3
FN(accm_delegate) { g_accDelegate = c->r[2]; if (g_accDelegate) std::fprintf(stderr, "[input] accelerometer delegate set (update interval %.4f s)\n", g_accInterval); }

// ---- UIView defaults: hit-testing and the responder chain ----
FN(v_pointInside) {                                                                           // point (r2,r3) is in the view's own coordinates
    float x = bitsf(c->r[2]), y = bitsf(c->r[3]), w, h; geom::Aff l; geom::view_geometry(props(c->r[0]), w, h, l);
    ret(c, (w > 0 && h > 0 && x >= 0 && y >= 0 && x <= w && y <= h) ? 1u : 0u);
}
FN(v_hitTest) {                                                                               // standard UIKit algorithm; subviews are asked topmost-first, as real messages so overrides run
    uint32_t self = c->r[0], ev = rd32(c->r[13]); float x = bitsf(c->r[2]), y = bitsf(c->r[3]); Props& p = props(self);
    HostObj* o = obj_of(self); bool isWindow = o && o->cls == "UIWindow";
    auto ui = p.find("userInteractionEnabled"); if (ui != p.end() && !ui->second.empty() && !(ui->second[0] & 0xff)) { ret(c, 0); return; }
    if (geom::getb(p, "hidden") || geom::getf(p, "alpha", 0, 1.f) < 0.01f) { ret(c, 0); return; }
    if (!isWindow && !send3(c, self, "pointInside:withEvent:", c->r[2], c->r[3], ev)) { ret(c, 0); return; }
    auto subs = p.find("subviews");
    if (subs != p.end()) {
        auto kids = subs->second;
        for (size_t i = kids.size(); i-- > 0;) {
            float w, h, cx, cy; geom::Aff l; geom::view_geometry(props(kids[i]), w, h, l); geom::point(geom::inverse(l), x, y, cx, cy);
            if (uint32_t hit = send3(c, kids[i], "hitTest:withEvent:", geom::fw(cx), geom::fw(cy), ev)) { ret(c, hit); return; }
        }
    }
    ret(c, self);
}
// A view that does not handle a touch passes it to its next responder, its superview.
static void forward_touch(Cpu* c, const char* sel) { if (uint32_t sv = geom::superview_of(c->r[0])) send(c, sv, sel, c->r[2], c->r[3]); }
FN(r_began) { forward_touch(c, "touchesBegan:withEvent:"); }
FN(r_moved) { forward_touch(c, "touchesMoved:withEvent:"); }
FN(r_ended) { forward_touch(c, "touchesEnded:withEvent:"); }
FN(r_cancelled) { forward_touch(c, "touchesCancelled:withEvent:"); }

void register_input() {
    add_super("UIAcceleration", "NSObject");
    inst_method("UIAcceleration", "x", acc_x); inst_method("UIAcceleration", "y", acc_y); inst_method("UIAcceleration", "z", acc_z); inst_method("UIAcceleration", "timestamp", acc_t);
    cls_method("UIAccelerometer", "sharedAccelerometer", accm_shared);
    inst_method("UIAccelerometer", "setUpdateInterval:", accm_interval); inst_method("UIAccelerometer", "setDelegate:", accm_delegate);
    inst_method("UIView", "hitTest:withEvent:", v_hitTest); inst_method("UIView", "pointInside:withEvent:", v_pointInside);
    inst_method("UIView", "touchesBegan:withEvent:", r_began); inst_method("UIView", "touchesMoved:withEvent:", r_moved);
    inst_method("UIView", "touchesEnded:withEvent:", r_ended); inst_method("UIView", "touchesCancelled:withEvent:", r_cancelled);
    add_super("UITouch", "NSObject"); add_super("UIEvent", "NSObject"); add_super("NSSet", "NSObject");
    inst_method("UITouch", "locationInView:", t_loc); inst_method("UITouch", "previousLocationInView:", t_prev); inst_method("UITouch", "tapCount", t_tap);
    inst_method("UITouch", "phase", t_phase); inst_method("UITouch", "timestamp", t_time); inst_method("UITouch", "view", t_view);
    inst_method("UIEvent", "allTouches", e_all); inst_method("UIEvent", "touchesForView:", e_all); inst_method("UIEvent", "timestamp", e_time);
    inst_method("NSSet", "anyObject", s_any); inst_method("NSSet", "count", s_count); inst_method("NSSet", "allObjects", s_all);
    inst_method("NSSet", "containsObject:", s_has); inst_method("NSSet", "countByEnumeratingWithState:objects:count:", s_fast);
}
}
