// UIKit geometry shared by the compositor (gl_backend.cpp) and hit-testing / touch delivery (input.cpp).
// A view maps its local space to its superview by  center + transform * (p - size/2);  a layer by  position + transform * (p - anchor*size).
// Matrices are CoreGraphics-style 2D affines: x' = a*x + c*y + tx,  y' = b*x + d*y + ty.
#pragma once
#include "objc_internal.h"
#include <cmath>
#include <cstring>

namespace hle {
namespace geom {
struct Aff { float a = 1, b = 0, c = 0, d = 1, tx = 0, ty = 0; };
inline Aff mul(const Aff& m, const Aff& n) {                   // p' = m(n(p))
    Aff r; r.a = m.a * n.a + m.c * n.b; r.b = m.b * n.a + m.d * n.b; r.c = m.a * n.c + m.c * n.d; r.d = m.b * n.c + m.d * n.d;
    r.tx = m.a * n.tx + m.c * n.ty + m.tx; r.ty = m.b * n.tx + m.d * n.ty + m.ty; return r;
}
inline Aff translate(float x, float y) { Aff r; r.tx = x; r.ty = y; return r; }
inline Aff inverse(const Aff& m) {
    float det = m.a * m.d - m.b * m.c; if (std::fabs(det) < 1e-9f) return Aff();
    Aff r; r.a = m.d / det; r.b = -m.b / det; r.c = -m.c / det; r.d = m.a / det; r.tx = -(r.a * m.tx + r.c * m.ty); r.ty = -(r.b * m.tx + r.d * m.ty); return r;
}
inline void point(const Aff& m, float x, float y, float& ox, float& oy) { ox = m.a * x + m.c * y + m.tx; oy = m.b * x + m.d * y + m.ty; }
inline float wf(uint32_t w) { float f; std::memcpy(&f, &w, 4); return f; }
inline uint32_t fw(float f) { uint32_t w; std::memcpy(&w, &f, 4); return w; }
inline bool has(Props& p, const char* k, size_t n) { auto it = p.find(k); return it != p.end() && it->second.size() >= n; }
inline float getf(Props& p, const char* k, size_t i, float def) { auto it = p.find(k); return it != p.end() && it->second.size() > i ? wf(it->second[i]) : def; }
inline bool getb(Props& p, const char* k) { auto it = p.find(k); return it != p.end() && !it->second.empty() && (it->second[0] & 0xff); }
// The generic property setter stores 16 words for EVERY by-value struct (2 registers + 14 stack words), so the stored length says nothing about the type.
// The type comes from the context: UIView.transform is a CGAffineTransform (a b c d tx ty), CALayer.transform is a CATransform3D (use m11 m12 m21 m22 m41 m42).
inline Aff aff_cg(Props& p, const char* k) {
    Aff r; auto it = p.find(k); if (it == p.end() || it->second.size() < 6) return r;
    r.a = wf(it->second[0]); r.b = wf(it->second[1]); r.c = wf(it->second[2]); r.d = wf(it->second[3]); r.tx = wf(it->second[4]); r.ty = wf(it->second[5]); return r;
}
inline Aff aff_3d(Props& p, const char* k) {
    Aff r; auto it = p.find(k); if (it == p.end() || it->second.size() < 16) return r;
    r.a = wf(it->second[0]); r.b = wf(it->second[1]); r.c = wf(it->second[4]); r.d = wf(it->second[5]); r.tx = wf(it->second[12]); r.ty = wf(it->second[13]); return r;
}
// A view's size and its matrix to its superview space.
inline void view_geometry(Props& p, float& w, float& h, Aff& local) {
    w = h = 0; if (has(p, "bounds", 4)) { w = getf(p, "bounds", 2, 0); h = getf(p, "bounds", 3, 0); } else if (has(p, "frame", 4)) { w = getf(p, "frame", 2, 0); h = getf(p, "frame", 3, 0); }
    float cx, cy; if (has(p, "center", 2)) { cx = getf(p, "center", 0, 0); cy = getf(p, "center", 1, 0); } else if (has(p, "frame", 4)) { cx = getf(p, "frame", 0, 0) + w / 2; cy = getf(p, "frame", 1, 0) + h / 2; } else { cx = w / 2; cy = h / 2; }
    local = mul(translate(cx, cy), mul(aff_cg(p, "transform"), translate(-w / 2, -h / 2)));
}
inline uint32_t superview_of(uint32_t v) { auto& p = props(v); auto it = p.find("superview"); return it != p.end() && !it->second.empty() ? it->second[0] : 0; }
// view-local -> window space: compose the chain of local matrices up to (not including) the window.
inline Aff view_to_window(uint32_t v) {
    Aff m; for (int guard = 0; v && guard < 64; guard++) { HostObj* o = obj_of(v); if (o && o->cls == "UIWindow") break; float w, h; Aff l; view_geometry(props(v), w, h, l); m = mul(l, m); v = superview_of(v); }
    return m;
}
}
}
