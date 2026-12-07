// UIKit controls for nib-built screens (the Options screen): UIControl (targets/actions), UISlider, UISwitch, and the drawing of UILabel,
// UISlider and UISwitch for the UIKit compositor (gl_backend.cpp). State lives in the generic UIKit property bag (setValue: -> "value",
// setOn: -> "on", setText: -> "text", ...); this file adds the behaviour the bag cannot: defaults, touch tracking and action firing.
// Text is rasterised with stb_truetype and Liberation Sans (metric-compatible with Helvetica, which the nibs name); controls without
// game-supplied images get simple iPhone OS 2-style graphics drawn on the CPU. Everything rendered is cached as UIImage host objects.
#include "hle.h"
#include "objc_internal.h"
#include "uikit_geom.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "third_party/stb_truetype.h"
#include "third_party/liberation_sans.h"
#include <SDL.h>

namespace hle {
#define FN(n) static void n(Cpu* c)
using megrt::rd32;
namespace {
using geom::fw; using geom::wf;
constexpr uint32_t kValueChanged = 1u << 12, kTouchUpInside = 1u << 6, kTouchDown = 1u << 0;

float pf(uint32_t v, const char* k, float def) { auto& p = props(v); auto it = p.find(k); return it != p.end() && !it->second.empty() ? wf(it->second[0]) : def; }
uint32_t pw(uint32_t v, const char* k, uint32_t def) { auto& p = props(v); auto it = p.find(k); return it != p.end() && !it->second.empty() ? it->second[0] : def; }

// ---- UIControl ----------------------------------------------------------------------------------------------------------------------
// targets: props "actions" = flat list of (target, SEL, event mask) triples
void fire(Cpu* c, uint32_t self, uint32_t events) {
    auto acts = props(self)["actions"];                                    // copy: an action may change the list
    for (size_t i = 0; i + 2 < acts.size(); i += 3) if (acts[i + 2] & events) send(c, acts[i], sel_name(acts[i + 1]).c_str(), self, 0);
}
FN(c_addTarget) {                                                          // -addTarget:action:forControlEvents: (target r2, SEL r3, mask on the stack)
    auto& a = props(c->r[0])["actions"]; uint32_t t = c->r[2], s = c->r[3], m = rd32(c->r[13]);
    for (size_t i = 0; i + 2 < a.size(); i += 3) if (a[i] == t && a[i + 1] == s) { a[i + 2] |= m; return; }
    a.push_back(t); a.push_back(s); a.push_back(m);
}
FN(c_removeTarget) {
    auto& a = props(c->r[0])["actions"]; uint32_t t = c->r[2], s = c->r[3];
    for (size_t i = a.size() / 3; i-- > 0;) if ((!t || a[3 * i] == t) && (!s || a[3 * i + 1] == s)) a.erase(a.begin() + (long)(3 * i), a.begin() + (long)(3 * i + 3));
}
FN(c_sendActions) { fire(c, c->r[0], c->r[2]); }
FN(c_isEnabled) { ret(c, pw(c->r[0], "enabled", 1) & 0xff); }               // controls are enabled unless told otherwise
FN(c_isTracking) { ret(c, pw(c->r[0], "tracking", 0)); }
bool touch_local(Cpu*, uint32_t self, uint32_t set, float& x, float& y) {  // the touch in an NSSet, in self's coordinates
    HostObj* s = obj_of(set); if (!s || s->items.empty()) return false;
    auto& tp = props(s->items[0]); auto it = tp.find("loc"); if (it == tp.end() || it->second.size() < 2) return false;
    geom::point(geom::inverse(geom::view_to_window(self)), wf(it->second[0]), wf(it->second[1]), x, y); return true;
}
void size_of(uint32_t v, float& w, float& h) { geom::Aff l; geom::view_geometry(props(v), w, h, l); }

// ---- UISlider -----------------------------------------------------------------------------------------------------------------------
float s_min(uint32_t v) { return pf(v, "minimumValue", 0.f); }
float s_max(uint32_t v) { return pf(v, "maximumValue", 1.f); }
float thumb_w(uint32_t v) { if (uint32_t img = pw(v, "thumbImage", 0)) if (HostObj* o = obj_of(img)) return (float)o->w; return 23.f; }
FN(s_minimumValue) { ret(c, fw(s_min(c->r[0]))); }
FN(s_maximumValue) { ret(c, fw(s_max(c->r[0]))); }
FN(s_value) { ret(c, fw(pf(c->r[0], "value", 0.f))); }
FN(s_setValue) {                                                           // -setValue: / -setValue:animated: (clamped, like UIKit)
    float v = std::max(s_min(c->r[0]), std::min(s_max(c->r[0]), wf(c->r[2]))); props(c->r[0])["value"] = {fw(v)}; }
FN(s_isContinuous) { ret(c, pw(c->r[0], "continuous", 1) & 0xff); }
void s_track(Cpu* c, uint32_t self, uint32_t set, bool end) {
    float x, y, w, h; if (!touch_local(c, self, set, x, y)) return; size_of(self, w, h);
    float tw = thumb_w(self), t = w > tw ? (x - tw / 2) / (w - tw) : 0; t = std::max(0.f, std::min(1.f, t));
    float v = s_min(self) + t * (s_max(self) - s_min(self)), old = pf(self, "value", 0.f);
    sendv(c, self, "setValue:", {fw(v)});                                  // a real message, so a subclass override would run
    if ((v != old && (pw(self, "continuous", 1) & 0xff)) || end) fire(c, self, kValueChanged);
}
FN(s_began) { props(c->r[0])["tracking"] = {1}; fire(c, c->r[0], kTouchDown); s_track(c, c->r[0], c->r[2], false); }
FN(s_moved) { if (pw(c->r[0], "tracking", 0)) s_track(c, c->r[0], c->r[2], false); }
FN(s_ended) { if (!pw(c->r[0], "tracking", 0)) return; s_track(c, c->r[0], c->r[2], true); props(c->r[0])["tracking"] = {0}; fire(c, c->r[0], kTouchUpInside); }

// ---- UISwitch -----------------------------------------------------------------------------------------------------------------------
FN(w_setOn) { props(c->r[0])["on"] = {c->r[2] & 0xff}; }                    // -setOn: / -setOn:animated:
FN(w_isOn) { ret(c, pw(c->r[0], "on", 0) & 0xff); }
FN(w_began) { props(c->r[0])["tracking"] = {1}; fire(c, c->r[0], kTouchDown); }
FN(w_ended) {
    uint32_t self = c->r[0]; if (!pw(self, "tracking", 0)) return; props(self)["tracking"] = {0};
    float x, y, w, h; if (!touch_local(c, self, c->r[2], x, y)) return; size_of(self, w, h);
    if (x < 0 || y < 0 || x > w || y > h) return;                          // released outside: no change
    send(c, self, "setOn:", !(pw(self, "on", 0) & 0xff));
    fire(c, self, kValueChanged | kTouchUpInside);
}
FN(u_noop) {}

// ---- drawing ------------------------------------------------------------------------------------------------------------------------
struct Font { stbtt_fontinfo info; bool ok = false; };
Font& font(bool bold) {
    static Font f[2];
    Font& r = f[bold ? 1 : 0];
    if (!r.ok) { const unsigned char* d = bold ? kLiberationSansBold : kLiberationSansRegular; r.ok = stbtt_InitFont(&r.info, d, stbtt_GetFontOffsetForIndex(d, 0)) != 0; }
    return r;
}
std::vector<uint32_t> utf8_codepoints(const std::string& s) {
    std::vector<uint32_t> out;
    for (size_t i = 0; i < s.size();) {
        unsigned char b = (unsigned char)s[i]; uint32_t cp; int n;
        if (b < 0x80) { cp = b; n = 1; } else if (b < 0xE0) { cp = b & 31; n = 2; } else if (b < 0xF0) { cp = b & 15; n = 3; } else { cp = b & 7; n = 4; }
        for (int k = 1; k < n && i + k < s.size(); k++) cp = cp << 6 | ((unsigned char)s[i + k] & 63);
        out.push_back(cp); i += n;
    }
    return out;
}
uint32_t make_image(int w, int h, std::vector<uint8_t> px) { uint32_t o = new_obj("UIImage", "<ui-control>"); HostObj* ho = obj_of(o); ho->w = w; ho->h = h; ho->bytes = std::move(px); return o; }
std::map<std::string, uint32_t> g_cache;
uint32_t cached(const std::string& key, int w, int h, const std::function<void(std::vector<uint8_t>&)>& draw) {
    auto it = g_cache.find(key); if (it != g_cache.end()) return it->second;
    std::vector<uint8_t> px((size_t)w * h * 4, 0); draw(px); uint32_t img = make_image(w, h, std::move(px));
    if (g_cache.size() > 4000) g_cache.clear();
    g_cache[key] = img; return img;
}
void color_of(uint32_t col, float rgba[4], float r, float g, float b, float a) {
    rgba[0] = r; rgba[1] = g; rgba[2] = b; rgba[3] = a;
    if (!col) return; auto& p = props(col); auto it = p.find("rgba"); if (it == p.end() || it->second.size() < 4) return;
    for (int i = 0; i < 4; i++) rgba[i] = wf(it->second[(size_t)i]);
}
// Draw a run of text into an RGBA bitmap: baseline at `base`, left at `x0`, pixel size `px`, colour rgba (straight alpha).
float text_width(Font& f, const std::vector<uint32_t>& cps, float px) {
    float sc = stbtt_ScaleForMappingEmToPixels(&f.info, px), w = 0;
    for (size_t i = 0; i < cps.size(); i++) { int adv, lsb; stbtt_GetCodepointHMetrics(&f.info, (int)cps[i], &adv, &lsb); w += adv * sc;
        if (i + 1 < cps.size()) w += stbtt_GetCodepointKernAdvance(&f.info, (int)cps[i], (int)cps[i + 1]) * sc; }
    return w;
}
void draw_text(std::vector<uint8_t>& px, int W, int H, Font& f, const std::vector<uint32_t>& cps, float size, float x0, float base, const float rgba[4]) {
    float sc = stbtt_ScaleForMappingEmToPixels(&f.info, size), x = x0;
    for (size_t i = 0; i < cps.size(); i++) {
        int adv, lsb, gw, gh, ox, oy; stbtt_GetCodepointHMetrics(&f.info, (int)cps[i], &adv, &lsb);
        float fx = x - std::floor(x);
        unsigned char* g = stbtt_GetCodepointBitmapSubpixel(&f.info, sc, sc, fx, 0, (int)cps[i], &gw, &gh, &ox, &oy);
        int gx = (int)std::floor(x) + ox, gy = (int)std::lround(base) + oy;
        for (int yy = 0; yy < gh; yy++) for (int xx = 0; xx < gw; xx++) {
            int X = gx + xx, Y = gy + yy; if (X < 0 || Y < 0 || X >= W || Y >= H) continue;
            float a = g[yy * gw + xx] / 255.f * rgba[3]; uint8_t* d = &px[((size_t)Y * W + X) * 4];
            float da = d[3] / 255.f, oa = a + da * (1 - a); if (oa <= 0) continue;
            for (int k = 0; k < 3; k++) d[k] = (uint8_t)std::lround(((rgba[k] * 255.f) * a + d[k] * da * (1 - a)) / oa);
            d[3] = (uint8_t)std::lround(oa * 255.f);
        }
        stbtt_FreeBitmap(g, nullptr);
        x += adv * sc; if (i + 1 < cps.size()) x += stbtt_GetCodepointKernAdvance(&f.info, (int)cps[i], (int)cps[i + 1]) * sc;
    }
}
void fill_round_rect(std::vector<uint8_t>& px, int W, int H, float x0, float y0, float x1, float y1, float rad, const float top[4], const float bot[4]) {
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
        float cx = std::max(x0 + rad, std::min(x1 - rad, x + 0.5f)), cy = std::max(y0 + rad, std::min(y1 - rad, y + 0.5f));
        float dx = x + 0.5f - cx, dy = y + 0.5f - cy, dist = std::sqrt(dx * dx + dy * dy) - rad;
        float cov = std::max(0.f, std::min(1.f, 0.5f - dist)); if (cov <= 0) continue;
        float t = H > 1 ? (float)y / (H - 1) : 0, col[4]; for (int k = 0; k < 4; k++) col[k] = top[k] + (bot[k] - top[k]) * t;
        float a = col[3] * cov; uint8_t* d = &px[((size_t)y * W + x) * 4]; float da = d[3] / 255.f, oa = a + da * (1 - a); if (oa <= 0) continue;
        for (int k = 0; k < 3; k++) d[k] = (uint8_t)std::lround((col[k] * 255.f * a + d[k] * da * (1 - a)) / oa);
        d[3] = (uint8_t)std::lround(oa * 255.f);
    }
}
uint32_t label_image(uint32_t v, float w, float h, float scale) {
    std::string text; if (uint32_t t = pw(v, "text", 0)) text = str_of(t); if (text.empty() || w <= 0 || h <= 0) return 0;
    uint32_t fo = pw(v, "font", 0); HostObj* fh = fo ? obj_of(fo) : nullptr; std::string fname = fh ? fh->str : "Helvetica";
    float size = fo ? pf(fo, "size", 17.f) : 17.f, rgba[4]; color_of(pw(v, "textColor", 0), rgba, 0, 0, 0, 1);
    uint32_t align = pw(v, "textAlignment", 0); bool fit = pw(v, "adjustsFontSizeToFitWidth", 0) & 0xff; float minSize = pf(v, "minimumFontSize", 0.f);
    bool bold = fname.find("Bold") != std::string::npos;
    char key[512]; std::snprintf(key, sizeof key, "L|%s|%s|%g|%g,%g,%g,%g|%u|%d|%g|%g|%g|%g", text.c_str(), fname.c_str(), size, rgba[0], rgba[1], rgba[2], rgba[3], align, fit, minSize, w, h, scale);
    int W = (int)std::ceil(w * scale), H = (int)std::ceil(h * scale);
    return cached(key, W, H, [&](std::vector<uint8_t>& px) {
        Font& f = font(bold); if (!f.ok) return;
        auto cps = utf8_codepoints(text); float s = size;
        if (fit) { float tw = text_width(f, cps, s); if (tw > w) s = std::max(minSize > 0 ? minSize : 1.f, s * w / tw); }   // shrink to fit, down to minimumFontSize
        float px_ = s * scale, sc = stbtt_ScaleForMappingEmToPixels(&f.info, px_); int asc, desc, gap; stbtt_GetFontVMetrics(&f.info, &asc, &desc, &gap);
        float lineH = (asc - desc) * sc, base = (H - lineH) / 2 + asc * sc, tw = text_width(f, cps, px_);
        float x0 = align == 1 ? (W - tw) / 2 : align == 2 ? W - tw : 0;
        draw_text(px, W, H, f, cps, px_, x0, base, rgba);
    });
}
}  // namespace

// Parts to draw for a control, in the view's own coordinates (gl_backend.cpp draws them after the view's layer).
struct UIPart { uint32_t img; float x, y, w, h; };
std::vector<UIPart> ui_control_parts(uint32_t v, const std::string& cls, float w, float h, float scale) {
    std::vector<UIPart> out;
    auto is = [&](const char* k) { for (std::string s = cls; !s.empty(); s = host_superclass(s)) if (s == k) return true; return false; };
    if (is("UILabel")) { if (uint32_t img = label_image(v, w, h, scale)) out.push_back({img, 0, 0, w, h}); }
    else if (is("UISlider")) {
        float mn = s_min(v), mx = s_max(v), t = mx > mn ? (pf(v, "value", 0.f) - mn) / (mx - mn) : 0; t = std::max(0.f, std::min(1.f, t));
        uint32_t thumb = pw(v, "thumbImage", 0), minT = pw(v, "minimumTrackImage", 0), maxT = pw(v, "maximumTrackImage", 0);
        float tw = thumb && obj_of(thumb) ? (float)obj_of(thumb)->w : 23.f, th = thumb && obj_of(thumb) ? (float)obj_of(thumb)->h : 23.f;
        float tx = (w - tw) * t, cxm = tx + tw / 2;
        float trackH = minT && obj_of(minT) ? (float)obj_of(minT)->h : 9.f, ty = (h - trackH) / 2;
        int TW = std::max(2, (int)std::ceil(w * scale)), THh = std::max(2, (int)std::ceil(trackH * scale));
        if (!minT) { char k[64]; std::snprintf(k, sizeof k, "Smin|%d|%d", TW, THh);
            minT = cached(k, TW, THh, [&](std::vector<uint8_t>& px) { float a[4] = {0.45f, 0.63f, 0.95f, 1}, b[4] = {0.13f, 0.38f, 0.86f, 1}; fill_round_rect(px, TW, THh, 0.5f, 0.5f, TW - 0.5f, THh - 0.5f, THh / 2.f - 0.5f, a, b); }); }
        if (!maxT) { char k[64]; std::snprintf(k, sizeof k, "Smax|%d|%d", TW, THh);
            maxT = cached(k, TW, THh, [&](std::vector<uint8_t>& px) { float a[4] = {0.98f, 0.98f, 0.98f, 1}, b[4] = {0.82f, 0.82f, 0.82f, 1}; fill_round_rect(px, TW, THh, 0.5f, 0.5f, TW - 0.5f, THh - 0.5f, THh / 2.f - 0.5f, a, b); }); }
        // the track images span the whole width; show the left part up to the thumb centre from the min image, the rest from the max image
        out.push_back({minT, 0, ty, cxm, trackH}); out.back().img = minT;
        out.push_back({maxT, cxm, ty, w - cxm, trackH});
        if (!thumb) { int S = std::max(2, (int)std::ceil(tw * scale)); char k[64]; std::snprintf(k, sizeof k, "Sthumb|%d", S);
            thumb = cached(k, S, S, [&](std::vector<uint8_t>& px) { float e[4] = {0.55f, 0.55f, 0.55f, 1}, a[4] = {1, 1, 1, 1}, b[4] = {0.85f, 0.85f, 0.85f, 1};
                fill_round_rect(px, S, S, 0.5f, 0.5f, S - 0.5f, S - 0.5f, S / 2.f - 0.5f, e, e); fill_round_rect(px, S, S, 1.5f * scale, 1.5f * scale, S - 1.5f * scale, S - 1.5f * scale, S / 2.f - 1.5f * scale, a, b); }); }
        out.push_back({thumb, tx, (h - th) / 2, tw, th});
    } else if (is("UISwitch")) {
        bool on = pw(v, "on", 0) & 0xff; int W = std::max(2, (int)std::ceil(w * scale)), H = std::max(2, (int)std::ceil(h * scale));
        char k[64]; std::snprintf(k, sizeof k, "W|%d|%d|%d", on, W, H);
        uint32_t img = cached(k, W, H, [&](std::vector<uint8_t>& px) {
            float rad = 6.f * scale, edge[4] = {0.45f, 0.45f, 0.45f, 1};
            fill_round_rect(px, W, H, 0.5f, 0.5f, W - 0.5f, H - 0.5f, rad, edge, edge);
            float onT[4] = {0.16f, 0.45f, 0.92f, 1}, onB[4] = {0.35f, 0.62f, 0.98f, 1}, offT[4] = {0.92f, 0.92f, 0.92f, 1}, offB[4] = {1, 1, 1, 1};
            fill_round_rect(px, W, H, 1.5f, 1.5f, W - 1.5f, H - 1.5f, rad - 1, on ? onT : offT, on ? onB : offB);
            float knobW = W * 0.42f, kx = on ? W - knobW : 0, kT[4] = {0.97f, 0.97f, 0.97f, 1}, kB[4] = {0.8f, 0.8f, 0.8f, 1};
            fill_round_rect(px, W, H, kx + 0.5f, 0.5f, kx + knobW - 0.5f, H - 0.5f, rad, edge, edge);
            fill_round_rect(px, W, H, kx + 1.5f, 1.5f, kx + knobW - 1.5f, H - 1.5f, rad - 1, kT, kB);
            Font& f = font(true); if (!f.ok) return;
            auto cps = utf8_codepoints(on ? "ON" : "OFF"); float size = 15.f * scale, tw = text_width(f, cps, size), sc = stbtt_ScaleForMappingEmToPixels(&f.info, size);
            int asc, desc, gap; stbtt_GetFontVMetrics(&f.info, &asc, &desc, &gap);
            float area0 = on ? 0 : knobW, area1 = on ? W - knobW : W, base = (H - (asc - desc) * sc) / 2 + asc * sc;
            float white[4] = {1, 1, 1, 1}, grey[4] = {0.45f, 0.45f, 0.45f, 1};
            draw_text(px, W, H, f, cps, size, area0 + (area1 - area0 - tw) / 2, base, on ? white : grey);
        });
        out.push_back({img, 0, 0, w, h});
    }
    return out;
}

// ---- UIAlertView ------------------------------------------------------------------------------------------------------------------
// The engine's Platform::AlertOK / AlertOKCancel / AlertRetry (iPhoneButtonBox) build an alert, add buttons, -show it and then spin
// [[NSRunLoop currentRunLoop] runMode:beforeDate:] while -isVisible; iPhoneAlertDelegate records the clicked button. Interactive runs
// (--realtime) show a native dialog (SDL_ShowMessageBox) and report the click to the delegate before -show returns; headless/scripted runs
// answer with the cancel button (logged) so they never block. Button indices follow UIKit: cancel first (if any), then the others, then added ones.
static std::vector<uint32_t>& alert_buttons(uint32_t a) { return props(a)["buttons"]; }
FN(a_init) {                                    // -initWithTitle:message:delegate:cancelButtonTitle:otherButtonTitles:(nil-terminated varargs)
    uint32_t self = c->r[0]; auto& p = props(self);
    p["title"] = {c->r[2]}; p["message"] = {c->r[3]}; p["delegate"] = {arg(c, 4)}; p["visible"] = {0};
    auto& b = alert_buttons(self); b.clear(); uint32_t cancel = arg(c, 5);
    p["cancelButtonIndex"] = {cancel ? 0u : 0xFFFFFFFFu}; if (cancel) b.push_back(cancel);
    for (int i = 6; i < 14; i++) { uint32_t t = arg(c, i); if (!t) break; b.push_back(t); }
    std::fprintf(stderr, "[alert] created: \"%s\" -- %s\n", str_of(c->r[2]).c_str(), str_of(c->r[3]).c_str());
    ret(c, self);
}
FN(a_addButton) { auto& b = alert_buttons(c->r[0]); b.push_back(c->r[2]); ret(c, (uint32_t)b.size() - 1); }
FN(a_numberOfButtons) { ret(c, (uint32_t)alert_buttons(c->r[0]).size()); }
FN(a_buttonTitle) { auto& b = alert_buttons(c->r[0]); ret(c, c->r[2] < b.size() ? b[c->r[2]] : 0); }
FN(a_cancelIndex) { ret(c, pw(c->r[0], "cancelButtonIndex", 0xFFFFFFFFu)); }
FN(a_setCancelIndex) { props(c->r[0])["cancelButtonIndex"] = {c->r[2]}; }
FN(a_isVisible) { ret(c, pw(c->r[0], "visible", 0) & 0xff); }
static void alert_finish(Cpu* c, uint32_t self, uint32_t index) {
    props(self)["visible"] = {0};
    uint32_t del = pw(self, "delegate", 0);
    std::fprintf(stderr, "[alert] answered with button %d\n", (int)index);
    if (del && responds(del, "alertView:clickedButtonAtIndex:")) send(c, del, "alertView:clickedButtonAtIndex:", self, index);
    if (del && responds(del, "alertView:didDismissWithButtonIndex:")) send(c, del, "alertView:didDismissWithButtonIndex:", self, index);
}
FN(a_dismiss) { alert_finish(c, c->r[0], c->r[2]); }                 // -dismissWithClickedButtonIndex:animated:
FN(a_show) {
    uint32_t self = c->r[0]; auto& b = alert_buttons(self);
    std::string title = str_of(pw(self, "title", 0)), msg = str_of(pw(self, "message", 0));
    std::fprintf(stderr, "[alert] shown: \"%s\" -- %s\n", title.c_str(), msg.c_str());
    props(self)["visible"] = {1};
    uint32_t cancel = pw(self, "cancelButtonIndex", 0xFFFFFFFFu), answer = cancel != 0xFFFFFFFFu ? cancel : 0;
    if (g_realtime && !b.empty()) {
        std::vector<std::string> titles; for (uint32_t t : b) titles.push_back(str_of(t));
        std::vector<SDL_MessageBoxButtonData> bd;
        for (size_t i = 0; i < titles.size(); i++) {
            SDL_MessageBoxButtonData d{}; d.buttonid = (int)i; d.text = titles[i].c_str();
            if (i == cancel) d.flags |= SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT;
            if ((cancel == 0xFFFFFFFFu && i == 0) || (cancel != 0xFFFFFFFFu && i != cancel && (bd.empty() || bd.back().buttonid == (int)cancel))) d.flags |= SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT;
            bd.push_back(d);
        }
        SDL_MessageBoxData md{}; md.flags = SDL_MESSAGEBOX_INFORMATION; md.window = SDL_GL_GetCurrentWindow(); md.title = title.c_str(); md.message = msg.c_str();
        md.numbuttons = (int)bd.size(); md.buttons = bd.data();
        int hit = -1; if (SDL_ShowMessageBox(&md, &hit) == 0 && hit >= 0) answer = (uint32_t)hit;
    }
    alert_finish(c, self, b.empty() ? 0 : answer);
}

uint32_t nib_load(Cpu* c, const std::string& nibName, uint32_t owner);                 // nib_loader.cpp
FN(h_loadNib) { ret(c, nib_load(c, str_of(c->r[2]), c->r[3])); }                        // -[NSBundle loadNibNamed:owner:options:]

void register_ui_controls() {
    add_super("UIControl", "UIView"); add_super("UISlider", "UIControl"); add_super("UISwitch", "UIControl"); add_super("UILabel", "UIView");
    inst_method("NSBundle", "loadNibNamed:owner:options:", h_loadNib);
    add_super("UIAlertView", "UIView");
    inst_method("UIAlertView", "initWithTitle:message:delegate:cancelButtonTitle:otherButtonTitles:", a_init); inst_method("UIAlertView", "show", a_show);
    inst_method("UIAlertView", "addButtonWithTitle:", a_addButton); inst_method("UIAlertView", "numberOfButtons", a_numberOfButtons);
    inst_method("UIAlertView", "buttonTitleAtIndex:", a_buttonTitle); inst_method("UIAlertView", "cancelButtonIndex", a_cancelIndex);
    inst_method("UIAlertView", "setCancelButtonIndex:", a_setCancelIndex); inst_method("UIAlertView", "isVisible", a_isVisible); inst_method("UIAlertView", "visible", a_isVisible);
    inst_method("UIAlertView", "dismissWithClickedButtonIndex:animated:", a_dismiss);
    inst_method("UIControl", "addTarget:action:forControlEvents:", c_addTarget); inst_method("UIControl", "removeTarget:action:forControlEvents:", c_removeTarget);
    inst_method("UIControl", "sendActionsForControlEvents:", c_sendActions); inst_method("UIControl", "isEnabled", c_isEnabled); inst_method("UIControl", "enabled", c_isEnabled);
    inst_method("UIControl", "isTracking", c_isTracking);
    inst_method("UISlider", "value", s_value); inst_method("UISlider", "setValue:", s_setValue); inst_method("UISlider", "setValue:animated:", s_setValue);
    inst_method("UISlider", "minimumValue", s_minimumValue); inst_method("UISlider", "maximumValue", s_maximumValue);
    inst_method("UISlider", "isContinuous", s_isContinuous);
    inst_method("UISlider", "touchesBegan:withEvent:", s_began); inst_method("UISlider", "touchesMoved:withEvent:", s_moved);
    inst_method("UISlider", "touchesEnded:withEvent:", s_ended); inst_method("UISlider", "touchesCancelled:withEvent:", s_ended);
    inst_method("UISwitch", "isOn", w_isOn); inst_method("UISwitch", "on", w_isOn); inst_method("UISwitch", "setOn:", w_setOn); inst_method("UISwitch", "setOn:animated:", w_setOn);
    inst_method("UISwitch", "touchesBegan:withEvent:", w_began); inst_method("UISwitch", "touchesEnded:withEvent:", w_ended);
    inst_method("UISwitch", "touchesMoved:withEvent:", u_noop); inst_method("UISwitch", "touchesCancelled:withEvent:", u_noop);
}
}
