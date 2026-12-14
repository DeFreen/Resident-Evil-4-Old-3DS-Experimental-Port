// kos3ds: a captured Tile Accelerator scene drawn with citro3d on the top screen.
//
// The stream is parsed as the TA does: global parameters (polygon / sprite / modifier headers) set the state for the
// vertex parameters after them; strips end at the end-of-strip bit. Every strip becomes triangles in one per-list
// vertex array; the opaque, punch-through and translucent lists are drawn in that order, as the ISP/TSP would.
// Vertices stay in the console's screen space (x, y pixels of the 640x480 frame, z = 1/w); the vertex shader maps
// them to the rotated 3DS framebuffer with w = 1/z for perspective-correct texturing.
#include <3ds.h>
#include <citro3d.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#include <dc/pvr.h>
#include "k3ds.h"
#include "scene.h"
#include "texcache.h"
#include "gen/ta_shbin.h"
#include "gen/gm_shbin.h"
#include "sdfs.h"

extern "C" void re4dc_log(const char* fmt, ...);

namespace {
struct GVert { float x, y, z; float u, v; uint32_t rgba; };   // rgba: R in the low byte (GPU_UNSIGNED_BYTE x4)
static_assert(sizeof(GVert) == 24, "vertex layout");

constexpr int kMaxVerts = 60000;          // per frame, all lists
constexpr int kMaxDraws = 4096;
unsigned g_draw_drops, g_tri_drops, g_bad_tris;
constexpr float kGuardX = 320.0f, kGuardY = 240.0f;   // the clip band around the PVR screen (pixels)
float g_sw = 640.0f, g_sh = 480.0f;                   // the scene's PVR screen size
int g_bars;                                           // letterbox bars seen this frame (1 top, 2 bottom)
int g_wide_frames;                                    // consecutive frames with both bars (hysteresis)

struct DrawState {
    uint32_t isp, tsp, tcw;               // header words 1..3 (the TA's ISP/TSP and texture control words)
    uint8_t list;                         // PVR_LIST_*
    uint8_t textured;
    int8_t clip;                          // user tile clip: -1 none, else the clip rectangle index
};
struct Draw { DrawState st; int first, count; int gm; };   // first / count: indices (v92); gm >= 0: a GPU meshlet (v93)
// v93: static scenery meshlets the game handed over whole (marker blocks, native_static.cpp gm_emit)
struct GmRec { const uint8_t* base; unsigned nv; const uint8_t* strips; unsigned sbytes; uint32_t hash; const uint32_t* lut;
               uint32_t andm, orb; float uv[4]; float m[16]; };
constexpr int kMaxGm = 3072;
GmRec g_gmr[kMaxGm];
int g_ngm;

C3D_RenderTarget* g_top;
DVLB_s* g_dvlb;
shaderProgram_s g_prog;
int g_u_xf, g_u_zk;
GVert* g_vbo[2];
int g_vbo_i;
Draw g_draws[3][kMaxDraws];
int g_ndraws[3];
GVert* g_v;
int g_nv;
constexpr int kMaxIdx = 120000;
uint16_t* g_ibo[2];
uint16_t* g_i;
int g_ni;
uint8_t g_oc[kMaxVerts];                  // per vertex: guard-band outcode (1 2 4 8), 0x80 invalid
float g_fog_dens;                         // this scene's fog density (for fog_alpha)
const Scene* g_fog_scene;
float g_cull_invw;                        // v96: 1 / draw distance (0: off)
uint32_t fog_alpha(float invw);
bool g_full_logged;
uint32_t g_clip[4];                       // the last user tile clip, in tiles

inline int list_slot(int list) { return list == PVR_LIST_OP_POLY ? 0 : list == PVR_LIST_PT_POLY ? 1 : 2; }

inline uint32_t argb_to_rgba(uint32_t c) {
    // 0xAARRGGBB -> bytes R, G, B, A (little endian word 0xAABBGGRR)
    return (c & 0xff00ff00u) | ((c >> 16) & 0xffu) | ((c & 0xffu) << 16);
}
inline uint32_t float_rgba(float a, float r, float g, float b) {
    auto q = [](float f) -> uint32_t { if (!(f > 0.0f)) return 0; if (f >= 1.0f) return 255; return uint32_t(f * 255.0f + 0.5f); };
    return q(r) | (q(g) << 8) | (q(b) << 16) | (q(a) << 24);
}
inline float f32(const uint32_t* w, int i) { float f; memcpy(&f, w + i, 4); return f; }
inline float uv16(uint32_t h) { const uint32_t b = h << 16; float f; memcpy(&f, &b, 4); return f; }

// --------------------------------------------------------------------------------------------- state
struct Builder {
    DrawState st{};
    int list = 0;
    // strip assembly: indices of the last two vertices
    int strip[2];
    int strip_n = 0;
    bool parity = false;
    // the header's face colours (intensity modes)
    float face[4] = {1, 1, 1, 1};
    int col_type = 0, uvfmt16 = 0, textured = 0, use_alpha = 1;
    bool fog = false;     // v92: table fog on this opaque draw, computed once per vertex here (was a pass afterwards)
    int slot = 0;

    void begin_draw() {
        slot = list_slot(st.list);
        const uint32_t fc = (st.tsp >> 22) & 3;
        fog = slot == 0 && (fc == 0 || fc == 3);
        if (g_ndraws[slot] > 0) {
            Draw& last = g_draws[slot][g_ndraws[slot] - 1];
            if (last.gm < 0 && !memcmp(&last.st, &st, sizeof st) && last.first + last.count == g_ni) return;   // same state: extend
        }
        if (g_ndraws[slot] >= kMaxDraws) { ++g_draw_drops; return; }
        Draw* d = &g_draws[slot][g_ndraws[slot]++];
        d->st = st; d->first = g_ni; d->count = 0; d->gm = -1;
    }
    // v92: unique vertices + 16-bit indices. Each vertex is checked, fogged and classified against the guard band
    // once (a strip vertex is in up to three triangles); triangles are three indices.
    int push(GVert v) {
        if (g_nv >= kMaxVerts) {
            if (!g_full_logged) { re4dc_log("render: vertex array full (%d)\n", kMaxVerts); g_full_logged = true; }
            return -1;
        }
        uint8_t oc = 0;
        const float m = 1.0e6f;
        // NaN / infinite / absurd coordinates: the PICA rasterizer can spend practically forever on such a triangle
        if (!(fabsf(v.x) < m && fabsf(v.y) < m && v.z > 0.0f && v.z < 1.0e9f && fabsf(v.u) < 1.0e4f && fabsf(v.v) < 1.0e4f))
            oc = 0x80;
        else {
            if (v.x < -kGuardX) oc |= 1;
            if (v.x > g_sw + kGuardX) oc |= 2;
            if (v.y < -kGuardY) oc |= 4;
            if (v.y > g_sh + kGuardY) oc |= 8;
        }
        if (slot == 0) {
            uint32_t a = 255;
            if (fog && !oc) a = fog_alpha(v.z);
            else if (fog) a = oc & 0x80 ? 255 : fog_alpha(v.z);
            v.rgba = (v.rgba & 0x00ffffffu) | (a << 24);
        }
        g_v[g_nv] = v;
        g_oc[g_nv] = oc;
        return g_nv++;
    }
    void emit_tri(int ia, int ib, int ic) {
        if (ia < 0 || ib < 0 || ic < 0) return;
        const uint8_t oa = g_oc[ia], ob = g_oc[ib], ocx = g_oc[ic];
        if ((oa | ob | ocx) & 0x80) {
            if (g_bad_tris++ < 8) re4dc_log("render: bad triangle dropped\n");
            return;
        }
        const GVert& a = g_v[ia]; const GVert& b = g_v[ib]; const GVert& c = g_v[ic];
        // the game's 16:9 letterbox: black full-width bars above y 60 and below y 420 (see k3ds_render_pending)
        if (((a.rgba | b.rgba | c.rgba) & 0x00ffffffu) == 0) {
            const float lx = fminf(a.x, fminf(b.x, c.x)), hx = fmaxf(a.x, fmaxf(b.x, c.x));
            const float ly = fminf(a.y, fminf(b.y, c.y)), hy = fmaxf(a.y, fmaxf(b.y, c.y));
            if (lx <= 2.0f && hx >= g_sw - 2.0f) {
                if (hy <= g_sh * 0.125f + 2.0f && ly <= 1.0f) g_bars |= 1;
                if (ly >= g_sh * 0.875f - 2.0f && hy >= g_sh - 1.0f) g_bars |= 2;
            }
        }
        // v96 draw distance: opaque / punch-through triangles wholly beyond it (fully fogged) are not drawn
        if (slot != 2 && g_cull_invw > 0.0f && a.z < g_cull_invw && b.z < g_cull_invw && c.z < g_cull_invw) return;
        if (!(oa | ob | ocx)) { emit_idx(ia, ib, ic); return; }
        if (oa & ob & ocx) return;   // wholly outside one guard edge: nothing of it can show
        // The PICA does not clip against the screen edges: a triangle reaching far off screen (the ground near the
        // camera spans thousands of pixels) is lost. Triangles past the guard band are clipped here in screen
        // space: 1/w is linear on screen, u and v are interpolated as u/w, colours linearly.
        const float x0 = -kGuardX, x1 = g_sw + kGuardX, y0 = -kGuardY, y1 = g_sh + kGuardY;
        GVert poly[2][9];
        int n = 3, cur = 0;
        poly[0][0] = a; poly[0][1] = b; poly[0][2] = c;
        for (int plane = 0; plane < 4 && n >= 3; ++plane) {
            GVert* in = poly[cur];
            GVert* out = poly[cur ^ 1];
            int m = 0;
            for (int i = 0; i < n; ++i) {
                const GVert& p = in[i];
                const GVert& q = in[(i + 1) % n];
                const float dp = plane_dist(p, plane, x0, x1, y0, y1), dq = plane_dist(q, plane, x0, x1, y0, y1);
                if (dp >= 0) { if (m < 9) out[m++] = p; }
                if ((dp >= 0) != (dq >= 0) && m < 9) out[m++] = lerp(p, q, dp / (dp - dq));
            }
            n = m; cur ^= 1;
        }
        if (n < 3) return;
        int idx[9];
        for (int i = 0; i < n; ++i) {
            if (g_nv >= kMaxVerts) return;
            g_v[g_nv] = poly[cur][i];          // already fogged (interpolated alpha)
            g_oc[g_nv] = 0;
            idx[i] = g_nv++;
        }
        for (int i = 1; i + 1 < n; ++i) emit_idx(idx[0], idx[i], idx[i + 1]);
    }
    static float plane_dist(const GVert& v, int plane, float x0, float x1, float y0, float y1) {
        switch (plane) { case 0: return v.x - x0; case 1: return x1 - v.x; case 2: return v.y - y0; default: return y1 - v.y; }
    }
    static GVert lerp(const GVert& p, const GVert& q, float t) {
        GVert r;
        r.x = p.x + (q.x - p.x) * t;
        r.y = p.y + (q.y - p.y) * t;
        r.z = p.z + (q.z - p.z) * t;
        const float uw = p.u * p.z + (q.u * q.z - p.u * p.z) * t, vw = p.v * p.z + (q.v * q.z - p.v * p.z) * t;
        r.u = r.z != 0.0f ? uw / r.z : p.u;
        r.v = r.z != 0.0f ? vw / r.z : p.v;
        uint32_t c = 0;
        for (int k = 0; k < 32; k += 8) {
            const float cp = float((p.rgba >> k) & 0xff), cq = float((q.rgba >> k) & 0xff);
            c |= uint32_t(cp + (cq - cp) * t + 0.5f) << k;
        }
        r.rgba = c;
        return r;
    }
    void emit_idx(int a, int b, int c) {
        if (g_ni + 3 > kMaxIdx) {
            if (!g_full_logged) { re4dc_log("render: index array full (%d)\n", kMaxIdx); g_full_logged = true; }
            return;
        }
        if (!g_ndraws[slot]) return;
        Draw& d = g_draws[slot][g_ndraws[slot] - 1];
        if (d.gm >= 0 || d.first + d.count != g_ni) {
            const int before = g_ndraws[slot];
            begin_draw();
            if (g_ndraws[slot] == before) { ++g_tri_drops; return; }   // no draw for these indices
        }
        g_i[g_ni++] = uint16_t(a); g_i[g_ni++] = uint16_t(b); g_i[g_ni++] = uint16_t(c);
        g_draws[slot][g_ndraws[slot] - 1].count += 3;
    }
    void vertex(const GVert& v, bool eos) {
        const int i = push(v);
        if (strip_n < 2) { strip[strip_n++] = i; }
        else {
            // strips alternate winding: keep every triangle in the strip's first winding
            if (!parity) emit_tri(strip[0], strip[1], i); else emit_tri(strip[1], strip[0], i);
            parity = !parity;
            strip[0] = strip[1]; strip[1] = i;
        }
        if (eos) { strip_n = 0; parity = false; }
    }
};

// --------------------------------------------------------------------------------------------- parse
void parse(const Scene& s) {
    Builder b;
    const uint8_t* p = s.data;
    const uint8_t* end = s.data + s.bytes;
    bool in_list = false;
    int list_type = PVR_LIST_OP_POLY;
    bool modifier = false;
    bool sprite = false;
    while (p + 32 <= end) {
        const uint32_t* w = reinterpret_cast<const uint32_t*>(p);
        const uint32_t pcw = w[0];
        const uint32_t type = pcw >> 29;
        if (type == 0) {                                   // end of list
            in_list = false; b.strip_n = 0; p += 32; continue;
        }
        if (type == 1) {                                   // user tile clip
            g_clip[0] = w[4]; g_clip[1] = w[5]; g_clip[2] = w[6]; g_clip[3] = w[7];
            p += 32; continue;
        }
        if (type == 2) { p += 32; continue; }              // object list set: not used by the game
        if (type == 3) {                                   // v93: a GPU meshlet marker (128 bytes)
            if ((pcw & 0xffff) == 0x4D47 && p + 128 <= end) {
                const int sl = list_slot(b.st.list);
                if (in_list && g_ngm < kMaxGm && g_ndraws[sl] < kMaxDraws) {
                    GmRec& r = g_gmr[g_ngm];
                    r.base = reinterpret_cast<const uint8_t*>(uintptr_t(w[1])); r.nv = w[2];
                    r.strips = reinterpret_cast<const uint8_t*>(uintptr_t(w[3])); r.sbytes = w[4]; r.hash = w[5];
                    r.lut = reinterpret_cast<const uint32_t*>(uintptr_t(w[6])); r.andm = w[7]; r.orb = w[8];
                    memcpy(r.uv, w + 9, 16); memcpy(r.m, w + 16, 64);
                    Draw& d = g_draws[sl][g_ndraws[sl]++];
                    d.st = b.st; d.first = 0; d.count = 0; d.gm = g_ngm++;
                }
                b.strip_n = 0; b.parity = false;
                p += 128;
            } else p += 32;
            continue;
        }
        if (type == 4 || type == 5) {                      // polygon / modifier volume / sprite header
            if (!in_list) { list_type = int((pcw >> 24) & 7); in_list = true; }
            modifier = list_type == PVR_LIST_OP_MOD || list_type == PVR_LIST_TR_MOD;
            sprite = type == 5;
            b.strip_n = 0; b.parity = false;
            if (modifier) { p += 32; continue; }
            b.col_type = int((pcw >> 4) & 3);
            b.textured = int((pcw >> 3) & 1);
            b.uvfmt16 = int(pcw & 1);
            const bool offset = (pcw >> 2) & 1;
            b.st.isp = w[1]; b.st.tsp = w[2]; b.st.tcw = b.textured ? w[3] : 0;
            b.st.list = uint8_t(list_type);
            b.st.textured = uint8_t(b.textured);
            const uint32_t uclip = (pcw >> 16) & 3;
            b.st.clip = uclip == 2 ? 0 : -1;
            b.use_alpha = (w[2] >> 20) & 1;
            int hdr = 32;
            if (sprite) {
                // sprite: base colour (packed) in word 4
                const uint32_t c = w[4];
                b.face[0] = ((c >> 24) & 0xff) / 255.0f; b.face[1] = ((c >> 16) & 0xff) / 255.0f;
                b.face[2] = ((c >> 8) & 0xff) / 255.0f; b.face[3] = (c & 0xff) / 255.0f;
            } else if (b.col_type == 2) {                  // intensity: face colour in the header
                const int at = offset ? 8 : 4;
                if (offset) hdr = 64;
                b.face[0] = f32(w, at); b.face[1] = f32(w, at + 1); b.face[2] = f32(w, at + 2); b.face[3] = f32(w, at + 3);
            }
            b.begin_draw();
            p += hdr;
            continue;
        }
        if (type != 7) { p += 32; continue; }              // unknown: skip a block
        const bool eos = (pcw >> 28) & 1;
        if (modifier) { p += 64; continue; }               // modifier volume triangle: shadows are not drawn yet
        if (sprite) {
            if (p + 64 > end) break;
            // A B C (xyz) D (xy); D completes the parallelogram; UVs of A B C packed 16:16
            GVert a{}, bb{}, c{}, d{};
            a.x = f32(w, 1); a.y = f32(w, 2); a.z = f32(w, 3);
            bb.x = f32(w, 4); bb.y = f32(w, 5); bb.z = f32(w, 6);
            c.x = f32(w, 7); c.y = f32(w, 8); c.z = f32(w, 9);
            d.x = f32(w, 10); d.y = f32(w, 11); d.z = a.z + c.z - bb.z;
            if (b.textured) {
                a.u = uv16(w[13] >> 16); a.v = uv16(w[13] & 0xffff);
                bb.u = uv16(w[14] >> 16); bb.v = uv16(w[14] & 0xffff);
                c.u = uv16(w[15] >> 16); c.v = uv16(w[15] & 0xffff);
                d.u = a.u + c.u - bb.u; d.v = a.v + c.v - bb.v;
            }
            const uint32_t col = float_rgba(b.use_alpha ? b.face[0] : 1.0f, b.face[1], b.face[2], b.face[3]);
            a.rgba = bb.rgba = c.rgba = d.rgba = col;
            const int ia = b.push(a), ib = b.push(bb), ic = b.push(c), id = b.push(d);
            b.emit_tri(ia, ib, ic);
            b.emit_tri(ia, ic, id);
            p += 64;
            continue;
        }
        GVert v{};
        v.x = f32(w, 1); v.y = f32(w, 2); v.z = f32(w, 3);
        int vsize = 32;
        if (!b.textured) {
            switch (b.col_type) {
                case 0: v.rgba = argb_to_rgba(w[6]); break;
                case 1: v.rgba = float_rgba(f32(w, 4), f32(w, 5), f32(w, 6), f32(w, 7)); break;
                default: { const float i = f32(w, 6); v.rgba = float_rgba(b.face[0], b.face[1] * i, b.face[2] * i, b.face[3] * i); } break;
            }
        } else {
            if (b.uvfmt16) { v.u = uv16(w[4] >> 16); v.v = uv16(w[4] & 0xffff); }
            else { v.u = f32(w, 4); v.v = f32(w, 5); }
            switch (b.col_type) {
                case 0: v.rgba = argb_to_rgba(w[6]); break;
                case 1: v.rgba = float_rgba(f32(w, 8), f32(w, 9), f32(w, 10), f32(w, 11)); vsize = 64; break;
                default: { const float i = f32(w, 6); v.rgba = float_rgba(b.face[0], b.face[1] * i, b.face[2] * i, b.face[3] * i); } break;
            }
        }
        if (!b.use_alpha) v.rgba |= 0xff000000u;
        if (p + vsize > end) break;
        b.vertex(v, eos);
        p += vsize;
    }
}

// --------------------------------------------------------------------------------------------- GPU state
GPU_BLENDFACTOR src_factor(uint32_t f) {
    static const GPU_BLENDFACTOR t[8] = { GPU_ZERO, GPU_ONE, GPU_DST_COLOR, GPU_ONE_MINUS_DST_COLOR,
                                          GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA, GPU_DST_ALPHA, GPU_ONE_MINUS_DST_ALPHA };
    return t[f & 7];
}
GPU_BLENDFACTOR dst_factor(uint32_t f) {
    static const GPU_BLENDFACTOR t[8] = { GPU_ZERO, GPU_ONE, GPU_SRC_COLOR, GPU_ONE_MINUS_SRC_COLOR,
                                          GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA, GPU_DST_ALPHA, GPU_ONE_MINUS_DST_ALPHA };
    return t[f & 7];
}
GPU_TESTFUNC depth_func(uint32_t m) {
    static const GPU_TESTFUNC t[8] = { GPU_NEVER, GPU_LESS, GPU_EQUAL, GPU_LEQUAL, GPU_GREATER, GPU_NOTEQUAL, GPU_GEQUAL, GPU_ALWAYS };
    return t[m & 7];
}

// Renderer diagnostics: /3ds/re4dc-3ds/rdebug.txt holds a number. 1: no fog. 2: no textures (vertex colour only).
// 3: depth test off (always, writes kept). 4: 2 + 3.
int g_rdebug = -1;
void apply(const DrawState& st, const Scene& s, float* xf) {
    (void)xf;
    if (g_rdebug < 0) {
        g_rdebug = 0;
        if (SdFile* f = sd_open("/3ds/re4dc-3ds/rdebug.txt", SD_READ)) {
            char b[8] = {};
            sd_read_at(f, 0, b, sizeof b - 1);
            sd_close(f);
            g_rdebug = atoi(b);
            re4dc_log("render: debug mode %d\n", g_rdebug);
        }
    }
    const uint32_t isp = st.isp, tsp = st.tsp;
    // depth
    const bool zwrite = !((isp >> 26) & 1);
    GPU_TESTFUNC zf = depth_func(isp >> 29);
    if (st.list == PVR_LIST_TR_POLY && !(isp >> 29)) zf = GPU_GEQUAL;
    if (g_rdebug == 3 || g_rdebug == 4) zf = GPU_ALWAYS;
    C3D_DepthTest(true, zf, zwrite ? GPU_WRITE_ALL : GPU_WRITE_COLOR);
    C3D_CullFace(GPU_CULL_NONE);
    // blending / alpha test
    if (st.list == PVR_LIST_OP_POLY) {
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
        C3D_AlphaTest(false, GPU_ALWAYS, 0);
    } else if (st.list == PVR_LIST_PT_POLY) {
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
        C3D_AlphaTest(true, GPU_GEQUAL, int(s.pt_alpha_ref));
    } else {
        const GPU_BLENDFACTOR sf = src_factor(tsp >> 29), df = dst_factor(tsp >> 26);
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, sf, df, sf, df);
        C3D_AlphaTest(false, GPU_ALWAYS, 0);
    }
    // texture + combiner
    C3D_TexEnv* env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    const C3D_Tex* tex = (st.textured && g_rdebug != 2 && g_rdebug != 4) ? k3ds_tex_get(st.tcw, tsp, s) : nullptr;
    if (!tex) {
        C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
        C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    } else {
        C3D_TexBind(0, const_cast<C3D_Tex*>(tex));
        const uint32_t shading = (tsp >> 6) & 3;
        const bool ignore_tex_alpha = (tsp >> 19) & 1;
        switch (shading) {
            case 0:   // decal
                C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
                C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
                break;
            case 1:   // modulate
                C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
                C3D_TexEnvFunc(env, C3D_RGB, GPU_MODULATE);
                C3D_TexEnvSrc(env, C3D_Alpha, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
                C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
                break;
            case 2:   // decal alpha: texture over the vertex colour by the texture's alpha
                C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_TEXTURE0);
                C3D_TexEnvOpRgb(env, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_ALPHA);
                C3D_TexEnvFunc(env, C3D_RGB, GPU_INTERPOLATE);
                C3D_TexEnvSrc(env, C3D_Alpha, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
                C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
                break;
            default:  // modulate alpha
                C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
                C3D_TexEnvFunc(env, C3D_Both, GPU_MODULATE);
                if (ignore_tex_alpha) {
                    C3D_TexEnvSrc(env, C3D_Alpha, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
                    C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
                }
                break;
        }
    }
    for (int i = 1; i < 6; ++i) C3D_TexEnvInit(C3D_GetTexEnv(i));
    // table fog on the opaque list: rgb = previous * a + fog colour * (1 - a), a = 1 - fog (apply_fog)
    const uint32_t fc = (tsp >> 22) & 3;
    if (st.list == PVR_LIST_OP_POLY && (fc == 0 || fc == 3) && g_rdebug != 1) {
        C3D_TexEnv* f = C3D_GetTexEnv(1);
        C3D_TexEnvInit(f);
        C3D_TexEnvSrc(f, C3D_RGB, GPU_PREVIOUS, GPU_CONSTANT, GPU_PRIMARY_COLOR);
        C3D_TexEnvOpRgb(f, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_ALPHA);
        C3D_TexEnvFunc(f, C3D_RGB, GPU_INTERPOLATE);
        C3D_TexEnvSrc(f, C3D_Alpha, GPU_PREVIOUS, GPU_PREVIOUS, GPU_PREVIOUS);
        C3D_TexEnvFunc(f, C3D_Alpha, GPU_REPLACE);
        const uint32_t c = s.fog_color;   // 0x00RRGGBB
        C3D_TexEnvColor(f, ((c >> 16) & 0xff) | (c & 0xff00) | ((c & 0xff) << 16) | 0xff000000u);
    }
}

// ------------------------------------------------------------------------------------------ GPU meshlets (v93)
// The stored corners of a static meshlet, converted once to a GPU vertex buffer (u16 x y z pad, u16 u v, RGBA8:
// 16 bytes) and its strips to a triangle index list, kept in linear memory while frames keep using them.
struct GmVert { int16_t x, y, z, pad; int16_t u, v; uint32_t rgba; };
static_assert(sizeof(GmVert) == 16, "gm vertex");
struct GmEntry { const uint8_t* base; const uint8_t* strips; unsigned nv; uint32_t hash, andm, orb;
                 GmVert* vb; uint16_t* ib; int ni; uint32_t frame; size_t bytes; };
constexpr int kGmSlots = 4096;
constexpr size_t kGmBudget = 2u << 20;
GmEntry g_gme[kGmSlots];
size_t g_gm_bytes;
uint32_t g_gm_frame;
DVLB_s* g_gm_dvlb;
shaderProgram_s g_gm_prog;
int g_gm_u_xf = -1, g_gm_u_rows = -1, g_gm_u_uv = -1, g_gm_u_fogp = -1, g_gm_u_fogt = -1;
unsigned g_gm_draws, g_gm_builds, g_gm_fail;

uint32_t gm_hash(const uint8_t* vb, unsigned nv, const uint8_t* sb, unsigned sbytes) {
    uint32_t h = 0x811c9dc5u;
    const unsigned nvb = nv * 12u < 32u ? nv * 12u : 32u, nsb = sbytes < 16u ? sbytes : 16u;
    for (unsigned i = 0; i < nvb; ++i) h = (h ^ vb[i]) * 16777619u;
    for (unsigned i = 0; i < nsb; ++i) h = (h ^ sb[i]) * 16777619u;
    return h;
}
void gm_free(GmEntry& e) {
    if (e.vb) linearFree(e.vb);
    if (e.ib) linearFree(e.ib);
    g_gm_bytes -= e.bytes;
    memset(&e, 0, sizeof e);
}
// frees entries unused for 'age' frames (never the ones of the frames in flight)
void gm_evict(uint32_t age) {
    for (auto& e : g_gme) if (e.base && g_gm_frame - e.frame > age) gm_free(e);
}
GmEntry* gm_get(const GmRec& r) {
    uint32_t h = uint32_t(uintptr_t(r.base)) * 2654435761u ^ r.hash ^ r.andm * 40503u ^ r.orb;
    unsigned i = (h >> 7) % kGmSlots;
    GmEntry* freeslot = nullptr;
    for (int probe = 0; probe < 16; ++probe, i = (i + 1) % kGmSlots) {
        GmEntry& e = g_gme[i];
        if (!e.base) { if (!freeslot) freeslot = &e; continue; }
        if (e.base == r.base && e.nv == r.nv && e.strips == r.strips && e.hash == r.hash && e.andm == r.andm && e.orb == r.orb) {
            e.frame = g_gm_frame;
            return &e;
        }
    }
    if (!freeslot) { gm_evict(8); return nullptr; }
    // build: the game's memory must still hold what the marker described
    if (r.nv == 0 || r.nv > 256 || !r.lut || gm_hash(r.base, r.nv, r.strips, r.sbytes) != r.hash) { ++g_gm_fail; return nullptr; }
    int ntri = 0;
    for (const uint8_t *q = r.strips, *qe = r.strips + r.sbytes; q < qe;) { const unsigned n = *q++; if (n >= 3) ntri += int(n) - 2; q += n; }
    const size_t vbytes = sizeof(GmVert) * r.nv, ibytes = sizeof(uint16_t) * size_t(ntri) * 3;
    if (g_gm_bytes + vbytes + ibytes > kGmBudget) gm_evict(8);
    if (g_gm_bytes + vbytes + ibytes > kGmBudget || !ntri) { ++g_gm_fail; return nullptr; }
    GmVert* vb = static_cast<GmVert*>(linearAlloc(vbytes));
    uint16_t* ib = static_cast<uint16_t*>(linearAlloc(ibytes));
    if (!vb || !ib) { if (vb) linearFree(vb); if (ib) linearFree(ib); ++g_gm_fail; gm_evict(8); return nullptr; }
    for (unsigned k = 0; k < r.nv; ++k) {
        uint16_t f[6];
        memcpy(f, r.base + 12 * k, 12);
        const uint32_t c = f[5];
        const uint32_t argb = ((r.lut[c >> 8] | r.lut[256 + (c & 255u)]) & r.andm) | r.orb;
        vb[k] = GmVert{ int16_t(f[0]), int16_t(f[1]), int16_t(f[2]), 0, int16_t(f[3]), int16_t(f[4]), argb_to_rgba(argb) };
    }
    int ni = 0;
    for (const uint8_t *q = r.strips, *qe = r.strips + r.sbytes; q < qe;) {
        const unsigned n = *q++;
        for (unsigned t = 2; t < n; ++t) {
            // strips alternate winding: every triangle in the strip's first winding (as Builder::vertex)
            const uint16_t a = q[t - 2], b = q[t - 1], c = q[t];
            if ((t & 1) == 0) { ib[ni++] = a; ib[ni++] = b; ib[ni++] = c; }
            else { ib[ni++] = b; ib[ni++] = a; ib[ni++] = c; }
        }
        q += n;
    }
    GSPGPU_FlushDataCache(vb, vbytes);
    GSPGPU_FlushDataCache(ib, ibytes);
    GmEntry& e = *freeslot;
    e = GmEntry{ r.base, r.strips, r.nv, r.hash, r.andm, r.orb, vb, ib, ni, g_gm_frame, vbytes + ibytes };
    g_gm_bytes += e.bytes;
    ++g_gm_builds;
    return &e;
}
bool g_gm_bound;
void gm_bind(const Scene& s, const float* xf) {
    C3D_BindProgram(&g_gm_prog);
    C3D_AttrInfo* ai = C3D_GetAttrInfo();
    AttrInfo_Init(ai);
    AttrInfo_AddLoader(ai, 0, GPU_SHORT, 4);
    AttrInfo_AddLoader(ai, 1, GPU_SHORT, 2);
    AttrInfo_AddLoader(ai, 2, GPU_UNSIGNED_BYTE, 4);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, g_gm_u_xf, xf[0], xf[1], xf[2], xf[3]);
    // the fog table (128 entries: hi, lo) as 64 pairs
    for (int k = 0; k < 64; ++k) {
        const uint32_t e0 = s.fog_table[2 * k], e1 = s.fog_table[2 * k + 1];
        C3D_FVUnifSet(GPU_VERTEX_SHADER, g_gm_u_fogt + k, float((e0 >> 8) & 0xff) / 255.0f, float(e0 & 0xff) / 255.0f,
                      float((e1 >> 8) & 0xff) / 255.0f, float(e1 & 0xff) / 255.0f);
    }
    g_gm_bound = true;
}
void ta_bind(const float* xf, float k) {
    C3D_BindProgram(&g_prog);
    C3D_AttrInfo* ai = C3D_GetAttrInfo();
    AttrInfo_Init(ai);
    AttrInfo_AddLoader(ai, 0, GPU_FLOAT, 3);
    AttrInfo_AddLoader(ai, 1, GPU_FLOAT, 2);
    AttrInfo_AddLoader(ai, 2, GPU_UNSIGNED_BYTE, 4);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, g_u_xf, xf[0], xf[1], xf[2], xf[3]);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, g_u_zk, k, 0, 0, 0);
    C3D_BufInfo* bi = C3D_GetBufInfo();
    BufInfo_Init(bi);
    BufInfo_Add(bi, g_v, sizeof(GVert), 3, 0x210);
    g_gm_bound = false;
}
void gm_draw(const GmRec& r, const DrawState& st, const Scene& s, const float* xf, float dens) {
    GmEntry* e = gm_get(r);
    if (!e) return;
    if (!g_gm_bound) gm_bind(s, xf);
    C3D_BufInfo* bi = C3D_GetBufInfo();
    BufInfo_Init(bi);
    BufInfo_Add(bi, e->vb, sizeof(GmVert), 3, 0x210);
    // rows of the screen matrix (vp_host_xmtrx is [column][row]: m[4 * c + r])
    for (int row = 0; row < 4; ++row)
        C3D_FVUnifSet(GPU_VERTEX_SHADER, g_gm_u_rows + row, r.m[row], r.m[4 + row], r.m[8 + row], r.m[12 + row]);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, g_gm_u_uv, r.uv[0], r.uv[1], r.uv[2], r.uv[3]);
    const uint32_t fc = (st.tsp >> 22) & 3;
    const bool op = st.list == PVR_LIST_OP_POLY;
    const bool fog = op && (fc == 0 || fc == 3);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, g_gm_u_fogp, dens, fog ? 1.0f : 0.0f, 0.0f, op ? 1.0f : 0.0f);
    C3D_DrawElements(GPU_TRIANGLES, e->ni, C3D_UNSIGNED_SHORT, e->ib);
    ++g_gm_draws;
}
}  // namespace

extern "C" {
int k3ds_gpu_scenery = 1;   // the game's gm_emit (native_static.cpp) checks it; launcher: gpu_off.txt clears it
void k3ds_gm_stats(unsigned* draws, unsigned* builds, unsigned* fails, unsigned* kib) {
    *draws = g_gm_draws; *builds = g_gm_builds; *fails = g_gm_fail; *kib = unsigned(g_gm_bytes >> 10);
    g_gm_draws = 0;
}

void k3ds_render_init(void) {
    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE * 4);
    g_top = C3D_RenderTargetCreate(240, 400, GPU_RB_RGBA8, GPU_RB_DEPTH24_STENCIL8);
    C3D_RenderTargetSetOutput(g_top, GFX_TOP, GFX_LEFT,
                              GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
                              GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) |
                              GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
    g_dvlb = DVLB_ParseFile((u32*)ta_shbin, ta_shbin_size);
    shaderProgramInit(&g_prog);
    shaderProgramSetVsh(&g_prog, &g_dvlb->DVLE[0]);
    C3D_BindProgram(&g_prog);
    g_u_xf = shaderInstanceGetUniformLocation(g_prog.vertexShader, "xf");
    g_u_zk = shaderInstanceGetUniformLocation(g_prog.vertexShader, "zk");
    C3D_AttrInfo* ai = C3D_GetAttrInfo();
    AttrInfo_Init(ai);
    AttrInfo_AddLoader(ai, 0, GPU_FLOAT, 3);
    AttrInfo_AddLoader(ai, 1, GPU_FLOAT, 2);
    AttrInfo_AddLoader(ai, 2, GPU_UNSIGNED_BYTE, 4);
    for (auto& v : g_vbo) {
        v = static_cast<GVert*>(linearAlloc(sizeof(GVert) * kMaxVerts));
        if (!v) re4dc_3ds_fatal("render: no linear memory for vertices");
    }
    for (auto& x : g_ibo) {
        x = static_cast<uint16_t*>(linearAlloc(sizeof(uint16_t) * kMaxIdx));
        if (!x) re4dc_3ds_fatal("render: no linear memory for indices");
    }
    g_gm_dvlb = DVLB_ParseFile((u32*)gm_shbin, gm_shbin_size);
    shaderProgramInit(&g_gm_prog);
    shaderProgramSetVsh(&g_gm_prog, &g_gm_dvlb->DVLE[0]);
    g_gm_u_xf = shaderInstanceGetUniformLocation(g_gm_prog.vertexShader, "xf");
    g_gm_u_rows = shaderInstanceGetUniformLocation(g_gm_prog.vertexShader, "rows");
    g_gm_u_uv = shaderInstanceGetUniformLocation(g_gm_prog.vertexShader, "uvk");
    g_gm_u_fogp = shaderInstanceGetUniformLocation(g_gm_prog.vertexShader, "fogp");
    g_gm_u_fogt = shaderInstanceGetUniformLocation(g_gm_prog.vertexShader, "fogt");
    if (g_gm_u_rows < 0 || g_gm_u_fogt < 0) { k3ds_gpu_scenery = 0; re4dc_log("render: gm shader uniforms missing\n"); }
    C3D_BindProgram(&g_prog);
    k3ds_tex_init();
    re4dc_log("render: citro3d ready (%d vertices x 2), GPU scenery %s\n", kMaxVerts, k3ds_gpu_scenery ? "on" : "off");
}

// Diagnostics: with /3ds/re4dc-3ds/dump.on present, scenes 900..3000 (every 60th) are written raw to the SD.
static void dump_scene(const Scene* s) {
    static int enabled = -1;
    static unsigned n;
    ++n;
    if (enabled < 0) {
        SdFile* f = sd_open("/3ds/re4dc-3ds/dump.on", SD_READ);
        enabled = f != nullptr;
        if (f) sd_close(f);
    }
    if (!enabled) return;
    // L + R + SELECT held: this scene and the whole PVR RAM go to the SD card (renderer diagnostics)
    static unsigned last_dump;
    const u32 held = hidKeysHeld();
    if ((held & (KEY_L | KEY_R | KEY_SELECT)) != (KEY_L | KEY_R | KEY_SELECT) || n - last_dump < 120) return;
    last_dump = n;
    {
        char vp[64];
        snprintf(vp, sizeof vp, "/3ds/re4dc-3ds/vram_%05u.bin", n);
        if (SdFile* v = sd_open(vp, SD_WRITE | SD_CREATE | SD_TRUNC)) {
            sd_write_at(v, 0, re4dc_pvr_vram, 8u << 20);
            sd_close(v);
        }
    }
    char path[64];
    snprintf(path, sizeof path, "/3ds/re4dc-3ds/scene_%05u.bin", n);
    SdFile* f = sd_open(path, SD_WRITE | SD_CREATE | SD_TRUNC);
    if (!f) return;
    uint32_t hdr[8] = { 0x53443352u, uint32_t(s->bytes), uint32_t(s->w), uint32_t(s->h), s->pal_format, s->pt_alpha_ref, s->frame, 0 };
    uint64_t off = 0;
    sd_write_at(f, off, hdr, sizeof hdr); off += sizeof hdr;
    sd_write_at(f, off, s->palette, sizeof s->palette); off += sizeof s->palette;
    sd_write_at(f, off, s->data, s->bytes);
    sd_close(f);
    re4dc_log("render: scene %u dumped (%u bytes)\n", n, unsigned(s->bytes));
}

// PVR table fog (TSP fog control 0 / 3) on the opaque list: the factor comes from the fog table indexed by
// W * FOG_DENSITY (the PVR's float index: 16 steps per power of two), and goes into the vertex alpha (unused by the
// opaque list) as 1 - fog, which a second combiner stage uses to mix towards FOG_TABLE_COLOR.
static float fog_factor(const Scene& s, float invw, float density) {
    if (!(invw > 0.0f)) return 1.0f;
    float z = density / invw;
    if (z < 1.0f) z = 1.0f;
    if (z > 255.9999f) z = 255.9999f;
    // z = 2^ex * (1 + f): table index ex*16 + int(16 f), fraction from the next mantissa bits (no frexpf)
    uint32_t bits; memcpy(&bits, &z, 4);
    const int ex = int((bits >> 23) & 0xff) - 127;
    const uint32_t man = bits & 0x7fffff;
    int i = ex * 16 + int(man >> 19);
    if (i < 0) i = 0;
    if (i > 127) i = 127;
    const float fr = float(man & 0x7ffff) * (1.0f / 524288.0f);
    const uint32_t ent = s.fog_table[i];
    const float hi = float((ent >> 8) & 0xff), lo = float(ent & 0xff);
    return (hi + (lo - hi) * fr) * (1.0f / 255.0f);
}
static float fog_density(const Scene& s) {
    const uint32_t r = s.fog_density;
    const float mant = float((r >> 8) & 0xff) / 128.0f;
    const int ex = int(int8_t(r & 0xff));
    return ldexpf(mant, ex);
}
namespace {
uint32_t fog_alpha(float invw) {
    const float f = fog_factor(*g_fog_scene, invw, g_fog_dens);
    return uint32_t((1.0f - f) * 255.0f + 0.5f);
}
}
[[maybe_unused]] static void apply_fog(const Scene& s) {
    const float dens = fog_density(s);
    for (int i = 0; i < g_ndraws[0]; ++i) {
        const Draw& d = g_draws[0][i];
        const uint32_t fc = (d.st.tsp >> 22) & 3;
        if (fc != 0 && fc != 3) {   // no fog on this draw: opaque alpha only
            for (int k = d.first; k < d.first + d.count; ++k) g_v[k].rgba |= 0xff000000u;
            continue;
        }
        for (int k = d.first; k < d.first + d.count; ++k) {
            uint32_t a = 255;
            {
                const float f = fog_factor(s, g_v[k].z, dens);
                a = uint32_t((1.0f - f) * 255.0f + 0.5f);
            }
            g_v[k].rgba = (g_v[k].rgba & 0x00ffffffu) | (a << 24);
        }
    }
}


// ------------------------------------------------------------------------------------------- port credit
// A 5x7 bitmap font (rows top to bottom, bit 4 = left column) for the credit drawn over the title screen's top line.
namespace {
struct Glyph { char c; uint8_t r[7]; };
const Glyph kFont[] = {
    {'A',{0x0e,0x11,0x11,0x1f,0x11,0x11,0x11}}, {'B',{0x1e,0x11,0x11,0x1e,0x11,0x11,0x1e}},
    {'C',{0x0e,0x11,0x10,0x10,0x10,0x11,0x0e}}, {'D',{0x1e,0x11,0x11,0x11,0x11,0x11,0x1e}},
    {'E',{0x1f,0x10,0x10,0x1e,0x10,0x10,0x1f}}, {'F',{0x1f,0x10,0x10,0x1e,0x10,0x10,0x10}},
    {'G',{0x0e,0x11,0x10,0x17,0x11,0x11,0x0f}}, {'H',{0x11,0x11,0x11,0x1f,0x11,0x11,0x11}},
    {'I',{0x0e,0x04,0x04,0x04,0x04,0x04,0x0e}}, {'K',{0x11,0x12,0x14,0x18,0x14,0x12,0x11}},
    {'L',{0x10,0x10,0x10,0x10,0x10,0x10,0x1f}}, {'M',{0x11,0x1b,0x15,0x15,0x11,0x11,0x11}},
    {'N',{0x11,0x19,0x15,0x13,0x11,0x11,0x11}}, {'O',{0x0e,0x11,0x11,0x11,0x11,0x11,0x0e}},
    {'P',{0x1e,0x11,0x11,0x1e,0x10,0x10,0x10}}, {'R',{0x1e,0x11,0x11,0x1e,0x14,0x12,0x11}},
    {'S',{0x0f,0x10,0x10,0x0e,0x01,0x01,0x1e}}, {'T',{0x1f,0x04,0x04,0x04,0x04,0x04,0x04}},
    {'U',{0x11,0x11,0x11,0x11,0x11,0x11,0x0e}}, {'W',{0x11,0x11,0x11,0x15,0x15,0x15,0x0a}},
    {'Y',{0x11,0x11,0x0a,0x04,0x04,0x04,0x04}}, {'2',{0x0e,0x11,0x01,0x02,0x04,0x08,0x1f}},
    {'3',{0x1e,0x01,0x01,0x0e,0x01,0x01,0x1e}}, {'4',{0x02,0x06,0x0a,0x12,0x1f,0x02,0x02}},
    {'-',{0x00,0x00,0x00,0x1f,0x00,0x00,0x00}}, {'.',{0x00,0x00,0x00,0x00,0x00,0x0c,0x0c}},
};
const Glyph* glyph(char c) { for (const auto& g : kFont) if (g.c == c) return &g; return nullptr; }

volatile int g_title_rno = -1;
volatile uint64_t g_title_us;

void quad(float x0, float y0, float x1, float y1, uint32_t rgba) {
    if (g_nv + 4 > kMaxVerts || g_ni + 6 > kMaxIdx || g_ndraws[2] <= 0) return;
    GVert a{x0, y0, 1000.0f, 0, 0, rgba}, b{x1, y0, 1000.0f, 0, 0, rgba}, c{x1, y1, 1000.0f, 0, 0, rgba}, d{x0, y1, 1000.0f, 0, 0, rgba};
    Draw& dr = g_draws[2][g_ndraws[2] - 1];
    const int v0 = g_nv;
    g_v[g_nv++] = a; g_v[g_nv++] = b; g_v[g_nv++] = c; g_v[g_nv++] = d;
    const uint16_t q[6] = {uint16_t(v0), uint16_t(v0 + 1), uint16_t(v0 + 2), uint16_t(v0), uint16_t(v0 + 2), uint16_t(v0 + 3)};
    for (int k = 0; k < 6; ++k) g_i[g_ni++] = q[k];
    dr.count += 6;
}
float text_width(const char* t, float px) { return float(strlen(t)) * 6.0f * px - px; }
void text(const char* t, float x, float y, float px, uint32_t rgba) {
    for (; *t; ++t, x += 6.0f * px) {
        const Glyph* g = glyph(*t);
        if (!g) continue;
        for (int r = 0; r < 7; ++r)
            for (int col = 0; col < 5; ++col)
                if (g->r[r] >> (4 - col) & 1) quad(x + col * px, y + r * px, x + (col + 1) * px, y + (r + 1) * px, rgba);
    }
}
// On the title menu, over the port line at the top of the picture: who made this port and what it is built on.
void credit_overlay(const Scene& s) {
    const int rno = g_title_rno;
    if (rno < 2 || rno > 6 || k3ds_us() - g_title_us > 200000u) return;
    if (g_ndraws[2] >= kMaxDraws) return;
    Draw& d = g_draws[2][g_ndraws[2]++];
    memset(&d.st, 0, sizeof d.st);
    d.st.list = PVR_LIST_TR_POLY;
    d.st.isp = 7u << 29;                            // depth: always
    d.st.tsp = (1u << 29) | (0u << 26) | (1u << 20); // src one, dst zero; vertex alpha
    d.st.clip = -1;
    d.first = g_ni; d.count = 0; d.gm = -1;
    const char* l1 = "3DS PORT BY HARDWARELANDIA";
    const char* l2 = "BASED ON RE4DC BY LAMB2K";
    const float px = 2.0f, cx = float(s.w) * 0.5f;
    const float w = fmaxf(text_width(l1, px), text_width(l2, px));
    quad(cx - w * 0.5f - 6.0f, 2.0f, cx + w * 0.5f + 6.0f, 2.0f + 2 * 9 * px + 4.0f, 0xff000000u);
    text(l1, cx - text_width(l1, px) * 0.5f, 4.0f, px, 0xffffffffu);
    text(l2, cx - text_width(l2, px) * 0.5f, 4.0f + 9 * px, px, 0xffc8c8c8u);
}
}  // namespace

extern "C" void k3ds_title_tick(int rno) { g_title_rno = rno; g_title_us = k3ds_us(); }

// One scene: parse, then draw OP, PT, TR. Returns 1 when a frame was drawn.
volatile int k3ds_render_stage, k3ds_render_detail;   // hang diagnostics (launcher.cpp heartbeat)
volatile uint32_t k3ds_stage_us[5];   // per-stage time since the watchdog last read it: parse, fog, tex, gpu, vblank
int k3ds_render_pending(void) {
    Scene* s = k3ds_scene_take();
    if (!s) return 0;
    k3ds_render_stage = 1;
    dump_scene(s);
    const uint64_t t0 = k3ds_us();
    g_v = g_vbo[g_vbo_i]; g_i = g_ibo[g_vbo_i]; g_vbo_i ^= 1;
    g_nv = 0; g_ni = 0; g_ngm = 0;
    g_fog_scene = s; g_fog_dens = fog_density(*s);
    { extern float k3ds_draw_far; g_cull_invw = k3ds_draw_far > 0.0f ? 1.0f / (k3ds_draw_far * 1.05f) : 0.0f; } g_ndraws[0] = g_ndraws[1] = g_ndraws[2] = 0;
    g_sw = float(s->w); g_sh = float(s->h);
    g_bars = 0;
    parse(*s);
    const uint64_t t1 = k3ds_us(); k3ds_stage_us[0] += uint32_t(t1 - t0);
    k3ds_render_stage = 2;
    {
        static unsigned n, mv, md[3], drops0, tris0;
        if (g_nv > int(mv)) mv = unsigned(g_nv);
        for (int i = 0; i < 3; ++i) if (g_ndraws[i] > int(md[i])) md[i] = unsigned(g_ndraws[i]);
        if (++n % 300 == 0) {
            re4dc_log("render: peak verts %u draws %u/%u/%u drops %u draws %u tris (300 scenes)\n", mv, md[0], md[1], md[2],
                      g_draw_drops - drops0, g_tri_drops - tris0);
            mv = md[0] = md[1] = md[2] = 0; drops0 = g_draw_drops; tris0 = g_tri_drops;
        }
    }
    credit_overlay(*s);
    g_wide_frames = g_bars == 3 ? (g_wide_frames < 8 ? g_wide_frames + 1 : 8) : (g_wide_frames > 0 ? g_wide_frames - 1 : 0);
    const uint64_t t2 = k3ds_us(); k3ds_stage_us[1] += uint32_t(t2 - t1);
    k3ds_render_stage = 3;
    k3ds_tex_frame(s->frame);
    // the depth scale: z_ndc = -k / w, k = 1 / (the largest 1/w in the frame)
    float zmax = 1e-6f;
    for (int i = 0; i < g_nv; ++i) if (g_v[i].z > zmax && g_v[i].z < 1e7f) zmax = g_v[i].z;
    const float k = 1.0f / (zmax * 1.0001f);
    GSPGPU_FlushDataCache(g_v, sizeof(GVert) * size_t(g_nv));
    GSPGPU_FlushDataCache(g_i, sizeof(uint16_t) * size_t(g_ni));

    const uint64_t t3 = k3ds_us(); k3ds_stage_us[2] += uint32_t(t3 - t2);
    k3ds_render_stage = 4;
    C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
    const uint32_t bg = 0xff | (uint32_t(s->bg[2] * 255.0f) << 8) | (uint32_t(s->bg[1] * 255.0f) << 16) |
                        (uint32_t(s->bg[0] * 255.0f) << 24);
    C3D_RenderTargetClear(g_top, C3D_CLEAR_ALL, bg, 0);
    C3D_FrameDrawOn(g_top);
    // 640x480 (or 320x240) -> 4:3 in the middle of 400x240
    // 4:3 screens (title, menus) keep their shape in the middle of 400x240. In play the game draws a 16:9 picture
    // between black bars (y 60..420 of 480): that band fills the 16:9 top screen (uniform scale, a few pixels of
    // each side cropped).
    const bool wide = g_wide_frames >= 4;
    const float band_y = wide ? float(s->h) * 0.125f : 0.0f;
    const float band_h = wide ? float(s->h) * 0.75f : float(s->h);
    const float scale = 240.0f / band_h;
    const float ox = (400.0f - float(s->w) * scale) * 0.5f;
    float xf[4] = { 2.0f * scale / 400.0f, 2.0f * scale / 240.0f, 2.0f * ox / 400.0f - 1.0f,
                    -1.0f - 2.0f * band_y * scale / 240.0f };
    C3D_FVUnifSet(GPU_VERTEX_SHADER, g_u_xf, xf[0], xf[1], xf[2], xf[3]);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, g_u_zk, k, 0, 0, 0);
    C3D_BufInfo* bi = C3D_GetBufInfo();
    BufInfo_Init(bi);
    BufInfo_Add(bi, g_v, sizeof(GVert), 3, 0x210);
    g_gm_bound = false;
    ++g_gm_frame;
    for (int sl = 0; sl < 3; ++sl)
        for (int i = 0; i < g_ndraws[sl]; ++i) {
            const Draw& d = g_draws[sl][i];
            if (d.gm < 0 && d.count <= 0) continue;
            k3ds_render_stage = 5 + sl; k3ds_render_detail = i;
            k3ds_tex_deferred = false;
            apply(d.st, *s, xf);
            if (k3ds_tex_deferred) continue;   // its texture comes next frame: drawn untextured it would flash
            if (d.gm >= 0) { gm_draw(g_gmr[d.gm], d.st, *s, xf, g_fog_dens); continue; }
            if (g_gm_bound) ta_bind(xf, k);
            C3D_DrawElements(GPU_TRIANGLES, d.count, C3D_UNSIGNED_SHORT, g_i + d.first);
        }
    if (g_gm_bound) ta_bind(xf, k);
    {
        static unsigned n;
        if (++n % 300 == 0)
            re4dc_log("render: gpu meshlets %u draws %u builds %u fails, %u KiB cached\n", g_gm_draws, g_gm_builds, g_gm_fail,
                      unsigned(g_gm_bytes >> 10));
    }
    k3ds_render_stage = 8;
    C3D_FrameEnd(0);
    k3ds_render_stage = 0;
    k3ds_stage_us[3] += uint32_t(k3ds_us() - t3);
    k3ds_scene_done(s, k3ds_us() - t0);
    return 1;
}

}  // extern "C"
