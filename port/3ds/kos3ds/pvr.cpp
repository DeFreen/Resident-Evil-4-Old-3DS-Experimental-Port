// kos3ds: the PowerVR2 as the game sees it. Registers are an array, texture memory is RAM, and the Tile
// Accelerator is a RAM capture of the command stream (headers + vertices, as the SH-4 sends them through the
// store queues or pvr_prim). pvr_scene_finish() hands the capture to render.cpp, which draws it with citro3d.
#include <3ds.h>
#include <dc/pvr.h>
#include <dc/sq.h>
#include <dc/video.h>
#include <kos/thread.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>
#include <malloc.h>
extern "C" {
#include "kos/pvr_internal.h"
}
#include "k3ds.h"
#include <kos/genwait.h>
#include "scene.h"

extern "C" void re4dc_log(const char* fmt, ...);

extern "C" {
volatile uint32_t re4dc_pvr_regs[0x2000 / 4];
uint8_t* re4dc_pvr_vram;
volatile pvr_state_t pvr_state;
}

namespace {
constexpr uint32_t kVramSize = 8u << 20;
constexpr size_t kCapture = 1280u << 10;        // one scene's TA stream (play peaks ~0.7 MiB; the staging window needs as much again)

Scene g_scene[2];
int g_fill = 0;                                 // the scene the game is writing
volatile int g_ready_index = -1;                // a finished scene waiting for the renderer
volatile int g_drawing = -1;                    // the scene the renderer is converting
volatile uint32_t g_frames_drawn;
uint8_t* g_cur;                                 // TA write cursor (inside g_scene[g_fill].data)
uint8_t* g_end;                                 // end of the published stream
bool g_overflow_logged;
LightLock g_scene_lock = 1;           // unlocked: usable from static constructors, before main
int g_open_list = -1;
float g_bg[3];

// VRAM writes: one generation per 4 KiB page, so the renderer knows a decoded texture is stale.
constexpr unsigned kPageShift = 12;
volatile uint32_t g_page_gen[kVramSize >> kPageShift];

// Store-queue writes to the TA land in a staging window, and each sq_flush() appends that 32-byte burst to the
// capture, as the console's TA FIFO takes bursts in flush order whatever address they were written at. Writers
// keep their own sq pointers (a world batch holds one across parts while the clipper submits through pvr_prim):
// writing straight into the capture let a stale pointer overwrite what was appended since.
constexpr size_t kStaging = kCapture + (64u << 10);
uint8_t* g_staging;
inline bool in_staging(const void* p) {
    const uint8_t* b = static_cast<const uint8_t*>(p);
    return b >= g_staging && b < g_staging + kStaging;
}
}  // namespace

extern "C" {

// ------------------------------------------------------------------------------------------------ VRAM
void k3ds_vram_written(const void* p, size_t bytes) {
    const uintptr_t a = uintptr_t(p) - uintptr_t(re4dc_pvr_vram);
    if (a >= kVramSize || !bytes) return;
    uintptr_t e = a + bytes;
    if (e > kVramSize) e = kVramSize;
    for (uintptr_t pg = a >> kPageShift; pg <= (e - 1) >> kPageShift; ++pg) ++g_page_gen[pg];
}
uint32_t k3ds_vram_gen(uint32_t offset, uint32_t bytes) {
    uint32_t h = 0;
    if (offset >= kVramSize) return 0;
    uint32_t e = offset + bytes;
    if (e > kVramSize) e = kVramSize;
    for (uint32_t pg = offset >> kPageShift; pg <= (e - 1) >> kPageShift; ++pg) h = h * 31u + g_page_gen[pg];
    return h;
}

void k3ds_pvr_boot(void) {
    // 16 MiB aligned so that (address & 0xffffff) is the PVR RAM offset, as on the console (0xa5000000).
    re4dc_pvr_vram = static_cast<uint8_t*>(linearMemAlign(kVramSize, 16u << 20));
    if (!re4dc_pvr_vram) re4dc_pvr_vram = static_cast<uint8_t*>(linearMemAlign(kVramSize, kVramSize));
    if (!re4dc_pvr_vram) re4dc_3ds_fatal("PVR RAM: no 8 MiB of linear memory");
    memset(re4dc_pvr_vram, 0, kVramSize);
    for (auto& s : g_scene) {
        // v81: linear memory (spare after the village loads), so the newlib heap keeps room for threads and files
        s.data = static_cast<uint8_t*>(linearMemAlign(kCapture, 32));
        if (!s.data) s.data = static_cast<uint8_t*>(memalign(32, kCapture));
        if (!s.data) re4dc_3ds_fatal("PVR: no memory for the TA capture");
    }
    g_staging = static_cast<uint8_t*>(memalign(32, kStaging));
    if (!g_staging) re4dc_3ds_fatal("PVR: no memory for the store-queue window");
    g_cur = g_end = g_scene[0].data;
    re4dc_log("pvr: PVR RAM at %p, TA capture 2 x %u KiB\n", re4dc_pvr_vram, unsigned(kCapture >> 10));
}

// ------------------------------------------------------------------------------------------------ YUV converter
// The TA's YUV converter (0x10800000): YUV420 macroblocks (U 8x8, V 8x8, then Y as four 8x8 blocks, 384 bytes)
// arrive in 32-byte store-queue bursts and leave as a YUV422 texture (U Y0 V Y1 per texel pair, rows of
// (cfg width + 1) * 16 texels) at PVR_YUV_ADDR. PVR_YUV_STAT counts the macroblocks written.
namespace {
uint32_t g_yuv_sq[16] __attribute__((aligned(32)));   // the two store-queue halves the game alternates
uint8_t g_yuv_mb[384];
unsigned g_yuv_fill, g_yuv_count;

void yuv_macroblock() {
    const uint32_t addr = re4dc_pvr_regs[PVR_YUV_ADDR / 4] & 0x7fffffu;
    const uint32_t cfg = re4dc_pvr_regs[PVR_YUV_CFG / 4];
    const unsigned tw = (cfg & 0x3f) + 1, th = ((cfg >> 8) & 0x3f) + 1;
    const unsigned n = g_yuv_count;
    if (n >= tw * th) return;
    const unsigned mx = n % tw, my = n / tw, stride = tw * 16 * 2;
    const uint8_t* u = g_yuv_mb;
    const uint8_t* v = g_yuv_mb + 64;
    const uint8_t* y = g_yuv_mb + 128;
    uint8_t* base = re4dc_pvr_vram + addr + my * 16 * stride + mx * 16 * 2;
    for (unsigned r = 0; r < 16; ++r) {
        uint8_t* o = base + r * stride;
        for (unsigned c = 0; c < 16; c += 2) {
            const unsigned blk = (r >> 3) * 2 + (c >> 3);
            const uint8_t* yb = y + blk * 64 + (r & 7) * 8 + (c & 7);
            const unsigned ci = (r >> 1) * 8 + (c >> 1);
            o[c * 2 + 0] = u[ci];
            o[c * 2 + 1] = yb[0];
            o[c * 2 + 2] = v[ci];
            o[c * 2 + 3] = yb[1];
        }
    }
    k3ds_vram_written(base, 15 * stride + 32);
    re4dc_pvr_regs[PVR_YUV_STAT / 4] = ++g_yuv_count;
}
void yuv_burst(const void* src) {
    memcpy(g_yuv_mb + g_yuv_fill, src, 32);
    g_yuv_fill += 32;
    if (g_yuv_fill == sizeof g_yuv_mb) { yuv_macroblock(); g_yuv_fill = 0; }
}
}  // namespace

// ------------------------------------------------------------------------------------------------ store queues
uint32_t* sq_lock(void* dest) {
    const uintptr_t d = uintptr_t(dest);
    if ((d & 0xff000000u) == 0x10000000u) {
        if ((d & 0x00800000u)) {   // a new picture: PVR_YUV_ADDR / PVR_YUV_CFG were just written
            g_yuv_fill = g_yuv_count = 0;
            re4dc_pvr_regs[PVR_YUV_STAT / 4] = 0;
            return g_yuv_sq;
        }
        return reinterpret_cast<uint32_t*>(g_staging + (g_cur - g_scene[g_fill].data));
    }
    return static_cast<uint32_t*>(dest);       // texture memory: plain RAM, written in place
}
void sq_unlock(void) {}
void sq_wait(void) {}
void re4dc_sq_flush(void* src) {
    uint8_t* p = static_cast<uint8_t*>(src);
    if (p >= reinterpret_cast<uint8_t*>(g_yuv_sq) && p < reinterpret_cast<uint8_t*>(g_yuv_sq + 16)) {
        yuv_burst(p);
        return;
    }
    if (in_staging(p)) {
        p = reinterpret_cast<uint8_t*>(uintptr_t(p) & ~uintptr_t(31));
        if (p + 32 > g_staging + kStaging) return;
        if (g_cur + 32 <= g_scene[g_fill].data + kCapture) { memcpy(g_cur, p, 32); g_cur += 32; }
        else if (!g_overflow_logged) { re4dc_log("pvr: TA capture full (%u KiB)\n", unsigned(kCapture >> 10)); g_overflow_logged = true; }
    } else {
        k3ds_vram_written(src, 32);
    }
}
void* sq_cpy(void* dest, const void* src, size_t n) {
    const uintptr_t d = uintptr_t(dest);
    if ((d & 0xff000000u) == 0x10000000u) {
        if (g_cur + n <= g_scene[g_fill].data + kCapture) { memcpy(g_cur, src, n); g_cur += n; }
        return dest;
    }
    if (in_staging(dest)) {   // a store-queue window pointer (re4dc_ta_put): the bursts go to the TA in order
        if (g_cur + n <= g_scene[g_fill].data + kCapture) { memcpy(g_cur, src, n); g_cur += n; }
        else if (!g_overflow_logged) { re4dc_log("pvr: TA capture full (%u KiB)\n", unsigned(kCapture >> 10)); g_overflow_logged = true; }
        return dest;
    }
    memcpy(dest, src, n);
    k3ds_vram_written(dest, n);
    return dest;
}
void* sq_fast_cpy(void* dest, const void* src, size_t n) { return sq_cpy(dest, src, n * 32); }
void* sq_set(void* s, uint32_t c, size_t n) { memset(s, int(c), n); k3ds_vram_written(s, n); return s; }
void* sq_set16(void* s, uint32_t c, size_t n) {
    uint16_t* p = static_cast<uint16_t*>(s);
    for (size_t i = 0; i < n / 2; ++i) p[i] = uint16_t(c);
    k3ds_vram_written(s, n);
    return s;
}
void* sq_set32(void* s, uint32_t c, size_t n) {
    uint32_t* p = static_cast<uint32_t*>(s);
    for (size_t i = 0; i < n / 4; ++i) p[i] = c;
    k3ds_vram_written(s, n);
    return s;
}
void sq_clr(void* dest, size_t n) { sq_set32(dest, 0, n); }

// ------------------------------------------------------------------------------------------------ init
int pvr_init(const pvr_init_params_t* params) {
    if (!re4dc_pvr_vram) k3ds_pvr_boot();
    memset(const_cast<pvr_state_t*>(&pvr_state), 0, sizeof pvr_state);
    pvr_state.valid = 1;
    pvr_state.w = vid_mode ? vid_mode->width : 640;
    pvr_state.h = vid_mode ? vid_mode->height : 480;
    pvr_state.tw = pvr_state.w / 32;
    pvr_state.th = pvr_state.h / 32;
    pvr_state.vbuf_doublebuf = !params->vbuf_doublebuf_disabled;
    pvr_state.fsaa = params->fsaa_enabled;
    for (int i = 0; i < PVR_OPB_COUNT; ++i) {
        pvr_state.opb_size[i] = params->opb_sizes[i];
        if (params->opb_sizes[i]) pvr_state.lists_enabled |= 1u << i;
    }
    pvr_state.dma_mode = 0;
    // The console's PVR RAM layout (KOS pvr_allocate_buffers): frame buffers, then per TA buffer the vertex buffer,
    // the object pointer buffers and the tile matrix; textures above. Kept so the game's budget sees the same space.
    const uint32_t fb = uint32_t(pvr_state.w) * uint32_t(pvr_state.h) * 2;
    uint32_t opb = 0;
    for (int i = 0; i < PVR_OPB_COUNT; ++i) opb += uint32_t(params->opb_sizes[i]) * 4;
    opb *= uint32_t(pvr_state.tw * pvr_state.th) * (1 + params->opb_overflow_count);
    const uint32_t ta = params->vertex_buf_size + opb + uint32_t(pvr_state.tw * pvr_state.th) * 24 + 64;
    const uint32_t nta = pvr_state.vbuf_doublebuf ? 2 : 1;
    uint32_t at = 0;
    for (int i = 0; i < 2; ++i) {
        pvr_state.frame_buffers[i].frame = at;
        pvr_state.frame_buffers[i].frame_size = fb;
        at += fb;
    }
    for (uint32_t i = 0; i < 2; ++i) {
        pvr_state.ta_buffers[i].vertex = at;
        pvr_state.ta_buffers[i].vertex_size = params->vertex_buf_size;
        if (i < nta) at += (ta + 31) & ~31u;
    }
    pvr_state.texture_base = (at + 0xfff) & ~0xfffu;
    re4dc_log("pvr: %dx%d, lists %02lx, texture RAM from %lu KiB (%lu KiB free)\n", pvr_state.w, pvr_state.h,
              (unsigned long)pvr_state.lists_enabled, (unsigned long)(pvr_state.texture_base >> 10),
              (unsigned long)((kVramSize - pvr_state.texture_base) >> 10));
    PVR_SET(PVR_PT_ALPHA_REF, 0xff);
    PVR_SET(PVR_FB_ADDR, pvr_state.frame_buffers[0].frame);
    pvr_mem_initialize(reinterpret_cast<pvr_ptr_t>(PVR_RAM_INT_BASE + pvr_state.texture_base), kVramSize - pvr_state.texture_base);
    pvr_mem_reset();
    return 0;
}
int pvr_init_defaults(void) {
    pvr_init_params_t p = {};
    p.opb_sizes[PVR_LIST_OP_POLY] = PVR_BINSIZE_16;
    p.opb_sizes[PVR_LIST_TR_POLY] = PVR_BINSIZE_16;
    p.vertex_buf_size = 512 * 1024;
    return pvr_init(&p);
}
int pvr_shutdown(void) { return 0; }
uint64_t g_perf_wait_us, g_perf_render_us;   // perf line: the game waiting for the renderer / the renderer's work
void k3ds_perf_take(uint32_t* wait_us, uint32_t* render_us) {
    *wait_us = uint32_t(g_perf_wait_us); *render_us = uint32_t(g_perf_render_us);
    g_perf_wait_us = g_perf_render_us = 0;
}
uint32_t k3ds_frame_count(void) { return uint32_t(pvr_state.frame_count); }
volatile uint32_t k3ds_game_frame;   // v95: scenes the game finished (its frame number, for the animation LOD)
volatile float k3ds_fog_w_full;      // v95: see pvr_scene_finish
float k3ds_draw_far = 7000.0f;       // v96: draw distance in mm (0: the game's own); launcher reads distancia.txt
float k3ds_fog_start = 3000.0f;

// ------------------------------------------------------------------------------------------------ scenes
void pvr_scene_begin(void) {
    Scene& s = g_scene[g_fill];
    g_cur = g_end = s.data;
    g_overflow_logged = false;
    // KOS: the TA counts as busy from the first list_begin (pvr_start_ta_rendering) until the render starts.
    pvr_state.ta_checked_ready = 0;
    pvr_state.lists_closed = 0;
    pvr_state.list_reg_open = pvr_list_t(-1);
    pvr_state.reg_start_time = k3ds_us() * 1000ULL;
    g_open_list = -1;
}


int pvr_list_begin(pvr_list_t list) {
    if (g_open_list >= 0 && g_open_list != int(list)) pvr_list_finish();
    g_open_list = int(list);
    pvr_state.list_reg_open = list;
    if (!pvr_state.ta_checked_ready) {
        pvr_state.ta_checked_ready = 1;
        pvr_state.ta_busy = 1;
    }
    (void)0;
    return 0;
}
int pvr_list_finish(void) {
    if (g_open_list < 0) return -1;
    if (g_cur + 32 <= g_scene[g_fill].data + kCapture) {
        memset(g_cur, 0, 32);                        // end of list: parameter control word type 0
        g_cur += 32;
    }
    pvr_state.lists_transferred |= 1u << g_open_list;
    pvr_state.lists_closed |= 1u << g_open_list;
    g_open_list = -1;
    pvr_state.list_reg_open = pvr_list_t(-1);
    return 0;
}
int pvr_prim(const void* data, size_t size) {
    if (g_cur + size > g_scene[g_fill].data + kCapture) {
        if (!g_overflow_logged) { re4dc_log("pvr: TA capture full (%u KiB)\n", unsigned(kCapture >> 10)); g_overflow_logged = true; }
        return -1;
    }
    memcpy(g_cur, data, size);
    g_cur += size;
    return 0;
}
int pvr_list_prim(pvr_list_t, const void* data, size_t size) { return pvr_prim(data, size); }
void* pvr_vertbuf_tail(pvr_list_t) { return g_cur; }
void pvr_vertbuf_written(pvr_list_t, size_t amt) { g_cur += amt; }

// The renderer takes a finished scene; the game may then fill the other one. A second finish while the renderer
// still holds the first waits for it (the console's TA would equally wait for the ISP).
int pvr_scene_finish(void) {
    if (g_open_list >= 0) pvr_list_finish();
    Scene& s = g_scene[g_fill];
    s.bytes = size_t(g_cur - s.data);
    s.w = pvr_state.w; s.h = pvr_state.h;
    s.bg[0] = g_bg[0]; s.bg[1] = g_bg[1]; s.bg[2] = g_bg[2];
    s.pal_format = PVR_GET(PVR_PALETTE_CFG);
    s.pt_alpha_ref = PVR_GET(PVR_PT_ALPHA_REF) & 0xff;
    memcpy(s.palette, (const void*)&re4dc_pvr_regs[0x1000 / 4], sizeof s.palette);
    s.fog_color = PVR_GET(PVR_FOG_TABLE_COLOR);
    s.fog_density = PVR_GET(PVR_FOG_DENSITY);
    for (int i = 0; i < 128; ++i) s.fog_table[i] = re4dc_pvr_regs[(0x200 / 4) + i];
    s.frame = uint32_t(pvr_state.frame_count);
    ++k3ds_game_frame;
    if (k3ds_draw_far > 0.0f) {
        // v96: table fog from fog_start to the draw distance hides where the scenery stops.
        // density 131/128 * 2^-10 (~1/1000): w 1 m .. 256 m spans the table; f = 1 beyond the draw distance.
        s.fog_density = (131u << 8) | uint8_t(int8_t(-10));
        const float dens = ldexpf(131.0f / 128.0f, -10);
        for (int i = 0; i < 128; ++i) {
            auto f_at = [&](float idx) {
                const float w = exp2f(idx / 16.0f) / dens;
                float f = (w - k3ds_fog_start) / (k3ds_draw_far - k3ds_fog_start);
                return f < 0.0f ? 0.0f : f > 1.0f ? 1.0f : f;
            };
            const uint32_t hi = uint32_t(f_at(float(i)) * 255.0f + 0.5f), lo = uint32_t(f_at(float(i + 1)) * 255.0f + 0.5f);
            s.fog_table[i] = (hi << 8) | lo;
        }
    }
    {   // v95 draw distance: the depth (w) from which the table fog is complete (f >= 0.99 for every entry after
        // it): scenery wholly beyond it shows only the fog colour (native_static.cpp far_cull). 0: none.
        int full = -1;
        for (int i = 127; i >= 0; --i) {
            const uint32_t e = s.fog_table[i];
            if (((e >> 8) & 0xff) < 252 || (e & 0xff) < 252) break;
            full = i;
        }
        const uint32_t r = s.fog_density;
        const float dens = ldexpf(float((r >> 8) & 0xff) / 128.0f, int(int8_t(r & 0xff)));
        k3ds_fog_w_full = (full >= 0 && full < 127 && dens > 0.0f) ? exp2f(float(full) / 16.0f) / dens : 0.0f;
    }
    pvr_state.vtx_buf_used = s.bytes;
    if (s.bytes > pvr_state.vtx_buf_used_max) pvr_state.vtx_buf_used_max = s.bytes;
    // Wait until the renderer has taken the previous scene.
    const uint64_t wait_t0 = k3ds_us();
    struct WaitTime { uint64_t t0; ~WaitTime() { g_perf_wait_us += k3ds_us() - t0; } } wait_time{wait_t0};
    while (g_ready_index >= 0) {
        const int d = k3ds_irq_release_all();
        svcSleepThread(200000);
        k3ds_irq_reacquire(d);
    }
    LightLock_Lock(&g_scene_lock);
    g_ready_index = g_fill;
    g_fill ^= 1;
    // The renderer may still be converting the scene we are about to overwrite.
    LightLock_Unlock(&g_scene_lock);
    while (g_drawing == g_fill) {
        const int d = k3ds_irq_release_all();
        svcSleepThread(200000);
        k3ds_irq_reacquire(d);
    }
    g_cur = g_end = g_scene[g_fill].data;
    // KOS pvr_render_lists: the render starts, the TA bank is free again.
    pvr_state.lists_transferred = 0;
    pvr_state.ta_busy = 0;
    pvr_state.render_busy = 1;
    pvr_state.render_completed = 0;
    genwait_wake_all((void*)&pvr_state.ta_busy);
    pvr_state.reg_last_len = k3ds_us() * 1000ULL - pvr_state.reg_start_time;
    return 0;
}

// render.cpp: take the newest finished scene (or null) / say it is drawn.
Scene* k3ds_scene_take(void) {
    LightLock_Lock(&g_scene_lock);
    Scene* s = nullptr;
    if (g_ready_index >= 0) {
        g_drawing = g_ready_index;
        s = &g_scene[g_ready_index];
        g_ready_index = -1;
    }
    LightLock_Unlock(&g_scene_lock);
    return s;
}
void k3ds_scene_done(Scene*, uint64_t render_us) {
    g_perf_render_us += render_us;
    g_drawing = -1;
    ++g_frames_drawn;
    pvr_state.render_busy = g_ready_index >= 0;
    pvr_state.render_completed = 1;
    genwait_wake_all((void*)&pvr_state.render_busy);
    pvr_state.rnd_last_len = render_us * 1000ULL;
    ++pvr_state.frame_count;
    const uint64_t now = k3ds_us() * 1000ULL;
    pvr_state.frame_last_len = now - pvr_state.frame_last_time;
    pvr_state.frame_last_time = now;
}

int pvr_check_ready(void) { return g_ready_index < 0 ? 0 : -1; }
int pvr_wait_ready(void) {
    while (g_ready_index >= 0) {
        const int d = k3ds_irq_release_all();
        svcSleepThread(200000);
        k3ds_irq_reacquire(d);
    }
    return 0;
}
int pvr_wait_render_done(void) {
    while (g_ready_index >= 0 || g_drawing >= 0) {
        const int d = k3ds_irq_release_all();
        svcSleepThread(200000);
        k3ds_irq_reacquire(d);
    }
    return 0;
}
// The patched KOS present API (manual flip / async present): the renderer shows each frame as it finishes.
int pvr_set_manual_flip(bool) { return 0; }
int pvr_present_async(bool) { return 0; }
int pvr_present_pending(void) { return 0; }
int pvr_present_wait(void) { return 0; }
int pvr_resolve_frame(bool) { return 0; }
int pvr_set_vbuf_doublebuf(bool enabled) { pvr_state.vbuf_doublebuf = enabled; return 0; }
static bool g_presort;
void pvr_set_presort_mode(bool presort) { g_presort = presort; }
void pvr_begin_queued_render(void) {}
void pvr_sync_stats(int) {}
void pvr_sync_view(void) {}
void pvr_sync_reg_buffer(void) {}

// ------------------------------------------------------------------------------------------------ misc (KOS pvr_misc.c)
void pvr_set_bg_color(float r, float g, float b) {
    g_bg[0] = r; g_bg[1] = g; g_bg[2] = b;
    pvr_state.bg_color = (0xffu << 24) | (uint32_t(r * 255.0f) << 16) | (uint32_t(g * 255.0f) << 8) | uint32_t(b * 255.0f);
}
void pvr_set_shadow_scale(bool enable, float scale_value) {
    PVR_SET(PVR_CHEAP_SHADOW, (enable ? 0x100u : 0u) | (uint32_t(scale_value * 255.0f) & 0xff));
}
void pvr_set_zclip(float zc) { pvr_state.zclip = zc; }
int pvr_get_vbl_count(void) { return int(pvr_state.vbl_count); }
int pvr_get_stats(pvr_stats_t* stat) {
    if (!stat) return -1;
    stat->frame_last_time = pvr_state.frame_last_len / 1000000ULL;
    stat->reg_last_time = pvr_state.reg_last_len / 1000000ULL;
    stat->rnd_last_time = pvr_state.rnd_last_len / 1000000ULL;
    stat->buf_last_time = 0;
    stat->frame_rate = pvr_state.frame_last_len ? 1e9f / float(pvr_state.frame_last_len) : 0.0f;
    stat->vtx_buffer_used = pvr_state.vtx_buf_used;
    stat->vtx_buffer_used_max = pvr_state.vtx_buf_used_max;
    stat->frame_count = pvr_state.frame_count;
    stat->vbl_count = pvr_state.vbl_count;
    return 0;
}
int pvr_vertex_dma_enabled(void) { return 0; }
static pvr_ptr_t frame_buffer(bool back) {
    const int v = pvr_state.view_target ^ (back ? 1 : 0);
    return reinterpret_cast<pvr_ptr_t>(PVR_RAM_BASE + pvr_state.frame_buffers[v].frame);
}
pvr_ptr_t pvr_get_front_buffer(void) { return frame_buffer(false); }
pvr_ptr_t pvr_get_back_buffer(void) { return frame_buffer(true); }
int pvr_set_vertical_scale(float) { return 0; }
void pvr_blank_polyhdr(int) {}

// ------------------------------------------------------------------------------------------------ video
static vid_mode_t g_vid = {};
vid_mode_t* vid_mode = &g_vid;
void vid_set_mode(int dm, vid_pixel_mode_t pm) {
    g_vid.generic = dm;
    g_vid.width = (dm == DM_320x240 || dm == DM_320x240_VGA || dm == DM_320x240_NTSC) ? 320 : 640;
    g_vid.height = g_vid.width == 320 ? 240 : 480;
    g_vid.pm = pm;
    g_vid.fb_count = 1;
}
void vid_set_mode_ex(vid_mode_t* mode) { if (mode) { g_vid = *mode; } }
uint32_t vid_border_color(uint8_t r, uint8_t g, uint8_t b) { (void)r; (void)g; (void)b; return 0; }
void vid_set_start(uint32_t) {}
void vid_flip(int32_t) {}
void vid_clear(uint8_t, uint8_t, uint8_t) {}
void vid_empty(void) {}
void vid_waitvbl(void) { const uint32_t v = pvr_state.vbl_count; while (pvr_state.vbl_count == v) svcSleepThread(1000000); }
int8_t vid_check_cable(void) { return CT_VGA; }  // VGA: progressive 640x480
void vid_init(int, vid_pixel_mode_t) {}
void vid_shutdown(void) {}

}  // extern "C"
