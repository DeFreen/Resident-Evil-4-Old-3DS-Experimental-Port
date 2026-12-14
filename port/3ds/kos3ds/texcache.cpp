// kos3ds: PVR texture decode and cache.
//
// A PVR texture is named by its texture control word (address, format, VQ, mipmap, palette selector) and its size
// bits; it is decoded once into PICA tiled layout and kept until the PVR RAM pages under it change (pvr.cpp counts
// writes per 4 KiB page), its palette changes, or the cache needs the room (least recently drawn first).
#include <3ds.h>
#include <citro3d.h>
#include <string.h>
#include <stdlib.h>
#include <dc/pvr.h>
#include "k3ds.h"
#include "texcache.h"

extern "C" void re4dc_log(const char* fmt, ...);

namespace {
constexpr int kSlots = 1024;
constexpr uint32_t kBudget = 12u << 20;        // decoded bytes kept in linear memory
constexpr uint32_t kMaxDim = 256;   // v82: 256 on the Old 3DS (was 512)              // larger textures are halved (memory; the top screen is 400x240)

struct Entry {
    bool used;
    uint32_t tcw, size_bits;
    uint32_t gen, pal_hash, src_hash;
    uint32_t last_frame;
    uint32_t bytes;
    C3D_Tex tex;
};
Entry g_e[kSlots];
uint32_t g_bytes;
uint32_t g_frame;
uint16_t* g_tmp16;                             // decode scratch: kMaxDim^2 16-bit texels
uint32_t* g_tmp32;
const Scene* g_scene;
uint32_t g_twx[1024], g_twy[1024];             // KOS TWIDOUT parts: x in the odd bits, y in the even bits
uint32_t g_pix[8], g_piy[8];                   // PICA in-tile Z order parts
int g_yuv_y[256], g_yuv_rv[256], g_yuv_gu[256], g_yuv_gv[256], g_yuv_bu[256];   // BT.601 terms (x256, +128 rounding)
uint8_t g_clamp[384 + 256 + 512];              // index + 384: clamp to 0..255

const uint32_t kMipPoint[11] = { 0x3, 0x4, 0x8, 0x18, 0x58, 0x158, 0x558, 0x1558, 0x5558, 0x15558, 0x55558 };
const uint32_t kVqMip[11] = { 0x0, 0x1, 0x2, 0x6, 0x16, 0x56, 0x156, 0x556, 0x1556, 0x5556, 0x15556 };

inline uint32_t twid(uint32_t x, uint32_t y) {      // KOS TWIDOUT(x, y): y in the even bits, x in the odd bits
    uint32_t r = 0;
    for (uint32_t i = 0; i < 10; ++i) r |= ((y >> i) & 1u) << (2 * i) | ((x >> i) & 1u) << (2 * i + 1);
    return r;
}
inline int ilog2(uint32_t v) { int r = 0; while (v > 1) { v >>= 1; ++r; } return r; }

// PICA tiled index (8x8 tiles in rows, Z-order inside with x in the even bits); row 0 is sampled at t = 1.
inline uint32_t pica_index(uint32_t x, uint32_t y, uint32_t w) {
    const uint32_t tile = (y >> 3) * (w >> 3) + (x >> 3);
    const uint32_t in = (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3);
    return tile * 64 + in;
}

// --------------------------------------------------------------------------------------------- texel formats
// the average of four 16-bit PICA texels (RGB565, RGBA5551 or RGBA4)
inline uint16_t avg16(GPU_TEXCOLOR f, uint16_t a, uint16_t b, uint16_t c, uint16_t d) {
    int sh[4], bits[4], n;
    if (f == GPU_RGB565) { n = 3; sh[0] = 11; bits[0] = 5; sh[1] = 5; bits[1] = 6; sh[2] = 0; bits[2] = 5; }
    else if (f == GPU_RGBA5551) { n = 4; sh[0] = 11; bits[0] = 5; sh[1] = 6; bits[1] = 5; sh[2] = 1; bits[2] = 5; sh[3] = 0; bits[3] = 1; }
    else { n = 4; sh[0] = 12; bits[0] = 4; sh[1] = 8; bits[1] = 4; sh[2] = 4; bits[2] = 4; sh[3] = 0; bits[3] = 4; }
    uint32_t r = 0;
    for (int i = 0; i < n; ++i) {
        const uint32_t m = (1u << bits[i]) - 1;
        const uint32_t v = ((a >> sh[i]) & m) + ((b >> sh[i]) & m) + ((c >> sh[i]) & m) + ((d >> sh[i]) & m);
        r |= (bits[i] == 1 ? (v >= 2 ? 1u : 0u) : ((v + 2) >> 2)) << sh[i];
    }
    return uint16_t(r);
}
inline uint16_t argb1555_to_rgba5551(uint16_t c) { return uint16_t((c << 1) | (c >> 15)); }
inline uint16_t argb4444_to_rgba4(uint16_t c) { return uint16_t((c << 4) | (c >> 12)); }
inline uint32_t argb8888_to_rgba8(uint32_t c) {        // PICA RGBA8 word: R in the top byte, A in the low byte
    return (c << 8) | (c >> 24);
}
inline uint16_t yuv_to_565(int y, int u, int v) {
    const int c = y - 16, d = u - 128, e = v - 128;
    int r = (298 * c + 409 * e + 128) >> 8, g = (298 * c - 100 * d - 208 * e + 128) >> 8, b = (298 * c + 516 * d + 128) >> 8;
    r = r < 0 ? 0 : r > 255 ? 255 : r; g = g < 0 ? 0 : g > 255 ? 255 : g; b = b < 0 ? 0 : b > 255 ? 255 : b;
    return uint16_t(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

struct Desc {
    uint32_t addr, w, h, fmt, stride;
    bool vq, mip, twiddled, pal;
    uint32_t pal_base;
};

uint32_t texel_index(const Desc& d, uint32_t x, uint32_t y) {
    if (!d.twiddled) return y * d.stride + x;
    const uint32_t m = d.w < d.h ? d.w : d.h;
    return twid(x & (m - 1), y & (m - 1)) + (x / m + y / m) * m * m;
}

// The 16-bit texel (x, y) of a non-paletted texture.
uint16_t texel16(const Desc& d, const uint8_t* vram, uint32_t x, uint32_t y) {
    if (d.vq) {
        const uint8_t* code = vram + d.addr;
        const uint32_t m = (d.w < d.h ? d.w : d.h) >> 1;
        const uint32_t bx = x >> 1, by = y >> 1;
        const uint32_t bi = twid(bx & (m - 1), by & (m - 1)) + (bx / m + by / m) * m * m;
        const uint8_t* idx = code + 2048 + (d.mip ? kVqMip[ilog2(d.w)] : 0);
        const uint16_t* e = reinterpret_cast<const uint16_t*>(code + idx[bi] * 8);
        return e[(y & 1) | ((x & 1) << 1)];
    }
    const uint32_t base = d.addr + (d.mip ? kMipPoint[ilog2(d.w)] * 2 : 0);
    return *reinterpret_cast<const uint16_t*>(vram + ((base + texel_index(d, x, y) * 2) & 0x7ffffe));
}

uint32_t pal_index(const Desc& d, const uint8_t* vram, uint32_t x, uint32_t y) {
    const uint32_t i = texel_index(d, x, y);
    if (d.fmt == 5) {           // 4bpp
        const uint32_t base = d.addr + (d.mip ? kMipPoint[ilog2(d.w)] / 2 : 0);
        const uint8_t b = vram[(base + i / 2) & 0x7fffff];
        return d.pal_base + ((i & 1) ? (b >> 4) : (b & 15));
    }
    const uint32_t base = d.addr + (d.mip ? kMipPoint[ilog2(d.w)] : 0);
    return d.pal_base + vram[(base + i) & 0x7fffff];
}

uint32_t hash_pal(const Scene& s, uint32_t base, uint32_t n) {
    uint32_t h = 2166136261u ^ s.pal_format;
    for (uint32_t i = 0; i < n; ++i) h = (h ^ s.palette[(base + i) & 1023]) * 16777619u;
    return h;
}

void drop(Entry& e) {
    if (!e.used) return;
    C3D_TexDelete(&e.tex);
    g_bytes -= e.bytes;
    e.used = false;
}

void make_room(uint32_t need) {
    while (g_bytes + need > kBudget) {
        Entry* victim = nullptr;
        for (auto& e : g_e)
            if (e.used && e.last_frame != g_frame && (!victim || e.last_frame < victim->last_frame)) victim = &e;
        if (!victim) return;
        drop(*victim);
    }
}

bool decode(Entry& e, const Desc& d, const Scene& s) {
    const uint8_t* vram = re4dc_pvr_vram;
    uint32_t shift = 0;
    while ((d.w >> shift) > kMaxDim || (d.h >> shift) > kMaxDim) ++shift;
    if (d.fmt == 3 && !d.pal && d.w >= 64) shift = shift ? shift : 1;   // YUV (movies): a new picture every frame, shown at under half size on the top screen
    const uint32_t ow = d.w >> shift, oh = d.h >> shift;
    GPU_TEXCOLOR fmt;
    bool wide = false;
    if (d.pal) {
        const uint32_t pf = s.pal_format & 3;
        fmt = pf == 0 ? GPU_RGBA5551 : pf == 1 ? GPU_RGB565 : pf == 2 ? GPU_RGBA4 : GPU_RGBA8;
        wide = pf == 3;
    } else {
        switch (d.fmt) {
            case 0: fmt = GPU_RGBA5551; break;
            case 2: fmt = GPU_RGBA4; break;
            default: fmt = GPU_RGB565; break;      // 565, YUV422 (converted), bump (shown as colour)
        }
    }
    const uint32_t bytes = ow * oh * (wide ? 4 : 2);
    // A mipmapped PVR texture gets PICA mip levels (built by the GPU from level 0): without them a dense ground
    // texture seen from afar samples as noise.
    const bool mips = d.mip && ow >= 16 && oh >= 16;
    make_room(mips ? bytes + bytes / 3 : bytes);
    if (!(mips ? C3D_TexInitMipmap(&e.tex, uint16_t(ow), uint16_t(oh), fmt)
               : C3D_TexInit(&e.tex, uint16_t(ow), uint16_t(oh), fmt))) return false;
    e.bytes = mips ? C3D_TexCalcTotalSize(e.tex.size, e.tex.maxLevel) : bytes;
    // Separable index tables (one decode per texture, 268 MHz CPU): twiddled source offsets and PICA tile offsets
    // are an OR of an x part and a y part.
    const uint32_t m = d.w < d.h ? d.w : d.h;           // twiddle square side
    const uint32_t mh = m >> 1;                         // VQ: 2x2 blocks
    const uint32_t* tx = g_twx; const uint32_t* ty = g_twy;
    const uint32_t mip16 = d.mip ? kMipPoint[ilog2(d.w)] * 2 : 0;
    const uint8_t* vq_code = vram + d.addr;
    const uint8_t* vq_idx = vq_code + 2048 + (d.mip ? kVqMip[ilog2(d.w)] : 0);
    const uint32_t pf = s.pal_format & 3;
    if (d.fmt == 3 && !d.pal && !d.vq && !d.twiddled && !d.mip) {
        // movie pictures (non-twiddled YUV422, a new one every frame): table-driven, two texels per pair
        for (uint32_t y = 0; y < oh; ++y) {
            const uint32_t sy = y << shift;
            const uint32_t row_tile = (y >> 3) * (ow >> 3) * 64, row_in = g_piy[y & 7];
            const uint8_t* row = vram + ((d.addr + sy * d.stride * 2) & 0x7ffffe);
            for (uint32_t x = 0; x < ow; ++x) {
                const uint32_t sx = x << shift, ex = sx & ~1u;
                const uint8_t* q = row + ex * 2;           // U Y0 V Y1
                const int yv = (sx & 1) ? q[3] : q[1];
                const int ty = g_yuv_y[yv], u = q[0], v = q[2];
                const uint8_t* c = g_clamp + 384;
                const uint32_t r = c[(ty + g_yuv_rv[v]) >> 8], gg = c[(ty + g_yuv_gu[u] + g_yuv_gv[v]) >> 8], b = c[(ty + g_yuv_bu[u]) >> 8];
                g_tmp16[row_tile + (x >> 3) * 64 + (g_pix[x & 7] | row_in)] = uint16_t(((r >> 3) << 11) | ((gg >> 2) << 5) | (b >> 3));
            }
        }
    } else
    for (uint32_t y = 0; y < oh; ++y) {
        const uint32_t sy = y << shift;
        const uint32_t row_tile = (y >> 3) * (ow >> 3) * 64, row_in = g_piy[y & 7];
        // source row parts
        const uint32_t ty_part = ty[sy & (m - 1)], ty_blk = (sy / m);
        const uint32_t tyh_part = mh ? ty[(sy >> 1) & (mh - 1)] : 0, tyh_blk = mh ? (sy >> 1) / mh : 0;
        for (uint32_t x = 0; x < ow; ++x) {
            const uint32_t sx = x << shift;
            const uint32_t o = row_tile + (x >> 3) * 64 + (g_pix[x & 7] | row_in);
            if (d.vq) {
                const uint32_t bx = sx >> 1;
                const uint32_t bi = (tx[bx & (mh - 1)] | tyh_part) + (bx / mh + tyh_blk) * mh * mh;
                const uint16_t* ent = reinterpret_cast<const uint16_t*>(vq_code + vq_idx[bi] * 8);
                const uint16_t c = ent[(sy & 1) | ((sx & 1) << 1)];
                g_tmp16[o] = d.fmt == 0 ? argb1555_to_rgba5551(c) : d.fmt == 2 ? argb4444_to_rgba4(c) : c;
                continue;
            }
            const uint32_t i = d.twiddled ? (tx[sx & (m - 1)] | ty_part) + (sx / m + ty_blk) * m * m : sy * d.stride + sx;
            if (d.pal) {
                uint32_t pi;
                if (d.fmt == 5) {
                    const uint8_t b = vram[(d.addr + mip16 / 4 + i / 2) & 0x7fffff];
                    pi = d.pal_base + ((i & 1) ? (b >> 4) : (b & 15));
                } else {
                    pi = d.pal_base + vram[(d.addr + mip16 / 2 + i) & 0x7fffff];
                }
                const uint32_t c = s.palette[pi & 1023];
                if (wide) g_tmp32[o] = argb8888_to_rgba8(c);
                else g_tmp16[o] = pf == 0 ? argb1555_to_rgba5551(uint16_t(c)) : pf == 2 ? argb4444_to_rgba4(uint16_t(c)) : uint16_t(c);
                continue;
            }
            const uint8_t* base = vram + d.addr + mip16;
            if (d.fmt == 3) {
                // YUV422: pairs of texels share U / V (U Y0 V Y1 in two 16-bit words)
                const uint32_t ex = sx & ~1u;
                const uint32_t ia = d.twiddled ? (tx[ex & (m - 1)] | ty_part) + (ex / m + ty_blk) * m * m : sy * d.stride + ex;
                const uint32_t ib = d.twiddled ? (tx[(ex + 1) & (m - 1)] | ty_part) + ((ex + 1) / m + ty_blk) * m * m : ia + 1;
                const uint16_t a = *reinterpret_cast<const uint16_t*>(vram + ((d.addr + mip16 + ia * 2) & 0x7ffffe));
                const uint16_t b = *reinterpret_cast<const uint16_t*>(vram + ((d.addr + mip16 + ib * 2) & 0x7ffffe));
                const int yv = (sx & 1) ? (b >> 8) : (a >> 8);
                g_tmp16[o] = yuv_to_565(yv, a & 0xff, b & 0xff);
                continue;
            }
            (void)base;
            const uint16_t c = *reinterpret_cast<const uint16_t*>(vram + ((d.addr + mip16 + i * 2) & 0x7ffffe));
            g_tmp16[o] = d.fmt == 0 ? argb1555_to_rgba5551(c) : d.fmt == 2 ? argb4444_to_rgba4(c) : c;
        }
    }
    memcpy(e.tex.data, wide ? static_cast<void*>(g_tmp32) : static_cast<void*>(g_tmp16), bytes);
    if (mips) {
        // the mip chain, box-filtered on the CPU from each level to the next (tiled layout both sides)
        uint32_t pw = ow, ph = oh;
        const void* prev = e.tex.data;
        for (int level = 1; level <= e.tex.maxLevel; ++level) {
            const uint32_t lw = pw >> 1, lh = ph >> 1;
            void* dst = C3D_TexGetImagePtr(&e.tex, e.tex.data, level, nullptr);
            for (uint32_t y = 0; y < lh; ++y)
                for (uint32_t x = 0; x < lw; ++x) {
                    const uint32_t i0 = pica_index(2 * x, 2 * y, pw), i1 = pica_index(2 * x + 1, 2 * y, pw),
                                   i2 = pica_index(2 * x, 2 * y + 1, pw), i3 = pica_index(2 * x + 1, 2 * y + 1, pw);
                    const uint32_t o = pica_index(x, y, lw);
                    if (wide) {
                        const uint32_t* q = static_cast<const uint32_t*>(prev);
                        uint32_t r = 0;
                        for (int k = 0; k < 32; k += 8)
                            r |= ((((q[i0] >> k) & 255) + ((q[i1] >> k) & 255) + ((q[i2] >> k) & 255) + ((q[i3] >> k) & 255) + 2) >> 2) << k;
                        static_cast<uint32_t*>(dst)[o] = r;
                    } else {
                        const uint16_t* q = static_cast<const uint16_t*>(prev);
                        static_cast<uint16_t*>(dst)[o] = avg16(fmt, q[i0], q[i1], q[i2], q[i3]);
                    }
                }
            prev = dst; pw = lw; ph = lh;
        }
        C3D_TexSetFilterMipmap(&e.tex, GPU_LINEAR);
    }
    C3D_TexFlush(&e.tex);
    g_bytes += e.bytes;
    return true;
}
}  // namespace

void k3ds_tex_init(void) {
    for (uint32_t v = 0; v < 1024; ++v) { g_twx[v] = twid(v, 0); g_twy[v] = twid(0, v); }
    for (uint32_t v = 0; v < 8; ++v) { g_pix[v] = pica_index(v, 0, 8); g_piy[v] = pica_index(0, v, 8); }
    for (int i = 0; i < 256; ++i) {
        g_yuv_y[i] = 298 * (i - 16) + 128;
        g_yuv_rv[i] = 409 * (i - 128); g_yuv_gu[i] = -100 * (i - 128); g_yuv_gv[i] = -208 * (i - 128); g_yuv_bu[i] = 516 * (i - 128);
    }
    for (int i = 0; i < int(sizeof g_clamp); ++i) { const int v = i - 384; g_clamp[i] = uint8_t(v < 0 ? 0 : v > 255 ? 255 : v); }
    g_tmp32 = static_cast<uint32_t*>(malloc(kMaxDim * kMaxDim * 4));
    g_tmp16 = reinterpret_cast<uint16_t*>(g_tmp32);
    if (!g_tmp32) re4dc_3ds_fatal("texture cache: no scratch memory");
}

uint64_t g_decode_us;   // decode time spent on the current frame
bool k3ds_tex_deferred;  // the last k3ds_tex_get put its decode off to a later frame (render.cpp skips that draw)
void k3ds_tex_frame(uint32_t frame) { g_frame = frame + 1; g_decode_us = 0; }

const C3D_Tex* k3ds_tex_get(uint32_t tcw, uint32_t tsp, const Scene& s) {
    g_scene = &s;
    Desc d;
    d.addr = (tcw & 0x1fffff) << 3;
    d.w = 8u << ((tsp >> 3) & 7);
    d.h = 8u << (tsp & 7);
    d.fmt = (tcw >> 27) & 7;
    d.vq = (tcw >> 30) & 1;
    d.mip = (tcw >> 31) & 1;
    d.pal = d.fmt == 5 || d.fmt == 6;
    d.twiddled = d.pal || d.vq || !((tcw >> 26) & 1);
    d.pal_base = d.fmt == 5 ? ((tcw >> 21) & 0x3f) * 16 : ((tcw >> 25) & 3) * 256;
    d.stride = d.w;
    if (!d.twiddled && ((tcw >> 25) & 1)) d.stride = (re4dc_pvr_regs[0xe4 / 4] & 31) * 32;   // PVR_TEXTURE_MODULO
    if (d.mip && d.w != d.h) d.mip = false;
    if (d.w > 1024 || d.h > 1024) return nullptr;
    // the bytes the texture covers, for the change check
    uint32_t span;
    if (d.vq) span = 2048 + d.w * d.h / 4 + (d.mip ? kVqMip[ilog2(d.w)] : 0);
    else {
        const uint32_t bpp = d.fmt == 5 ? 4 : d.fmt == 6 ? 8 : 16;
        span = (d.twiddled ? d.w : d.stride) * d.h * bpp / 8 + (d.mip ? kMipPoint[ilog2(d.w)] * 2 : 0);
    }
    const uint32_t gen = k3ds_vram_gen(d.addr, span);
    // Writes that reach texture memory without passing a tracked path (plain stores through a PVR pointer) do not
    // move the page generations: a sampled hash of the texture's bytes catches them.
    uint32_t sh = 2166136261u;
    {
        const uint32_t n = span / 4, step = n > 96 ? n / 96 : 1;
        const uint8_t* base = re4dc_pvr_vram;
        for (uint32_t k = 0; k < n; k += step) {
            uint32_t w;
            memcpy(&w, base + ((d.addr + k * 4) & 0x7ffffc), 4);
            sh = (sh ^ w) * 16777619u;
        }
    }
    const uint32_t ph = d.pal ? hash_pal(s, d.pal_base, d.fmt == 5 ? 16 : 256) : 0;
    const uint32_t size_bits = tsp & 0x3f;
    uint32_t h = (tcw * 2654435761u) ^ (size_bits * 40503u);
    Entry* free_slot = nullptr;
    for (int probe = 0; probe < 16; ++probe) {
        Entry& e = g_e[(h + probe) & (kSlots - 1)];
        if (e.used && e.tcw == tcw && e.size_bits == size_bits) {
            if (e.gen != gen || e.pal_hash != ph || e.src_hash != sh) { drop(e); free_slot = &e; break; }
            e.last_frame = g_frame;
            goto params_for;
        }
        if (!e.used && !free_slot) free_slot = &e;
    }
    if (!free_slot) {
        // the probe window is full: reuse its oldest entry
        Entry* old = &g_e[h & (kSlots - 1)];
        for (int probe = 1; probe < 16; ++probe) {
            Entry& e = g_e[(h + probe) & (kSlots - 1)];
            if (e.last_frame < old->last_frame) old = &e;
        }
        drop(*old);
        free_slot = old;
    }
    {
        Entry& e = *free_slot;
        // At most ~40 ms of decoding per frame: a room's first frame needs every texture, and decoding them all at
        // once held one picture for seconds on the console. The rest come in over the next frames.
        if (g_decode_us > 40000 && d.fmt != 3) { k3ds_tex_deferred = true; return nullptr; }   // movies: never put off
        const uint64_t t0 = k3ds_us();
        const bool ok = decode(e, d, s);
        g_decode_us += k3ds_us() - t0;
        if (!ok) return nullptr;
        e.used = true; e.tcw = tcw; e.size_bits = size_bits; e.gen = gen; e.pal_hash = ph; e.src_hash = sh; e.last_frame = g_frame;
        h = uint32_t(&e - g_e);
        Entry& r = g_e[h];
        const uint32_t filt = (tsp >> 13) & 3;
        const GPU_TEXTURE_FILTER_PARAM f = filt ? GPU_LINEAR : GPU_NEAREST;
        C3D_TexSetFilter(&r.tex, f, f);
        const GPU_TEXTURE_WRAP_PARAM wu = ((tsp >> 16) & 1) ? GPU_CLAMP_TO_EDGE : ((tsp >> 18) & 1) ? GPU_MIRRORED_REPEAT : GPU_REPEAT;
        const GPU_TEXTURE_WRAP_PARAM wv = ((tsp >> 15) & 1) ? GPU_CLAMP_TO_EDGE : ((tsp >> 17) & 1) ? GPU_MIRRORED_REPEAT : GPU_REPEAT;
        C3D_TexSetWrap(&r.tex, wu, wv);
        return &r.tex;
    }
params_for:
    for (int probe = 0; probe < 16; ++probe) {
        Entry& e = g_e[(h + probe) & (kSlots - 1)];
        if (e.used && e.tcw == tcw && e.size_bits == size_bits) {
            const uint32_t filt = (tsp >> 13) & 3;
            const GPU_TEXTURE_FILTER_PARAM f = filt ? GPU_LINEAR : GPU_NEAREST;
            C3D_TexSetFilter(&e.tex, f, f);
            const GPU_TEXTURE_WRAP_PARAM wu = ((tsp >> 16) & 1) ? GPU_CLAMP_TO_EDGE : ((tsp >> 18) & 1) ? GPU_MIRRORED_REPEAT : GPU_REPEAT;
            const GPU_TEXTURE_WRAP_PARAM wv = ((tsp >> 15) & 1) ? GPU_CLAMP_TO_EDGE : ((tsp >> 17) & 1) ? GPU_MIRRORED_REPEAT : GPU_REPEAT;
            C3D_TexSetWrap(&e.tex, wu, wv);
            return &e.tex;
        }
    }
    return nullptr;
}
