// kos3ds: the rest of KOS the game touches: controller (maple), vertical blank and ASIC events, the sound chip
// (silent for now: its RAM is plain memory), the VMU (absent), the FTRV matrix (XMTRX), checksums.
#include <3ds.h>
#include <string.h>
#include <stdlib.h>
#include <malloc.h>
#include <dc/maple.h>
#include <dc/maple/controller.h>
#include <dc/maple/vmu.h>
#include <dc/vmu_fb.h>
#include <dc/vmufs.h>
#include <dc/vblank.h>
#include <dc/asic.h>
#include <dc/spu.h>
#include <dc/sound/sound.h>
#include <dc/sound/sfxmgr.h>
#include <dc/g2bus.h>
#include <dc/biosfont.h>
#include <dc/matrix.h>
#include <kos/thread.h>
#include <dc/pvr.h>
extern "C" {
#include "kos/pvr_internal.h"
}
#include "k3ds.h"

extern "C" void re4dc_log(const char* fmt, ...);

namespace {
// --------------------------------------------------------------------------------------------- controller
maple_device_t g_pad;
cont_state_t g_pad_state;

// --------------------------------------------------------------------------------------------- vblank / ASIC
struct Hnd { asic_evt_handler h; void* data; bool used; };
Hnd g_vbl[8];
asic_evt_handler_entry_t g_asic[0x400];

// --------------------------------------------------------------------------------------------- sound RAM
constexpr uint32_t kAicaRam = 2u << 20;
uint8_t* g_aica;
struct Block { uint32_t at, size; bool used; };
Block g_blocks[256];
int g_nblocks;
LightLock g_snd_lock = 1;           // unlocked: usable from static constructors, before main
uint64_t g_chn_used;
}  // namespace

extern "C" {

// --------------------------------------------------------------------------------------------- controller
void k3ds_input_poll(void) {
    hidScanInput();
    const u32 k = hidKeysHeld();
    uint32_t b = 0;
    if (k & KEY_A) b |= CONT_A;
    if (k & KEY_B) b |= CONT_B;
    if (k & KEY_X) b |= CONT_X;
    if (k & KEY_Y) b |= CONT_Y;
    if (k & KEY_START) b |= CONT_START;
    if (k & KEY_DUP) b |= CONT_DPAD_UP;
    if (k & KEY_DDOWN) b |= CONT_DPAD_DOWN;
    if (k & KEY_DLEFT) b |= CONT_DPAD_LEFT;
    if (k & KEY_DRIGHT) b |= CONT_DPAD_RIGHT;
    if (k & KEY_SELECT) b |= CONT_Z;
    g_pad_state.buttons = b;
    g_pad_state.ltrig = (k & (KEY_L | KEY_ZL)) ? 255 : 0;
    g_pad_state.rtrig = (k & (KEY_R | KEY_ZR)) ? 255 : 0;
    circlePosition cp;
    hidCircleRead(&cp);                               // +-156
    int x = cp.dx * 128 / 156, y = -cp.dy * 128 / 156;
    g_pad_state.joyx = x < -128 ? -128 : x > 127 ? 127 : x;
    g_pad_state.joyy = y < -128 ? -128 : y > 127 ? 127 : y;
    circlePosition cs;
    hidCstickRead(&cs);
    g_pad_state.joy2x = cs.dx * 128 / 156;
    g_pad_state.joy2y = -cs.dy * 128 / 156;
}

maple_device_t* maple_enum_type(int n, uint32_t func) {
    if (n == 0 && (func & MAPLE_FUNC_CONTROLLER)) {
        g_pad.valid = 1; g_pad.port = 0; g_pad.unit = 0;
        g_pad.info.functions = MAPLE_FUNC_CONTROLLER;
        g_pad.status = &g_pad_state;
        return &g_pad;
    }
    return nullptr;                                   // no VMU, no other devices
}
maple_device_t* maple_enum_dev(int p, int u) { return (p == 0 && u == 0) ? maple_enum_type(0, MAPLE_FUNC_CONTROLLER) : nullptr; }
maple_device_t* maple_enum_type_ex(int n, uint32_t func, uint32_t) { return maple_enum_type(n, func); }
void* maple_dev_status(maple_device_t* dev) { return dev ? dev->status : nullptr; }
int maple_dev_valid(int p, int u) { return p == 0 && u == 0; }
int cont_has_capabilities(const maple_device_t*, uint32_t) { return 1; }
int cont_is_type(const maple_device_t*, uint32_t type) { return type == CONT_TYPE_STANDARD_CONTROLLER; }
void __real_maple_frame_init(maple_frame_t*) {}
void maple_frame_init(maple_frame_t*) {}
int maple_frame_lock(maple_frame_t*) { return -1; }
void maple_frame_unlock(maple_frame_t*) {}
int maple_queue_frame(maple_frame_t*) { return -1; }
int maple_dev_lock(maple_device_t*) { return -1; }
void maple_dev_unlock(maple_device_t*) {}

// VMU: none connected.
int vmu_block_read(maple_device_t*, uint16_t, uint8_t*) { return -1; }
int vmu_block_write(maple_device_t*, uint16_t, const uint8_t*) { return -1; }
int vmu_draw_lcd(maple_device_t*, const void*) { return 0; }
int vmu_draw_lcd_rotated(maple_device_t*, const void*) { return 0; }
void vmufb_clear(vmufb_t* fb) { if (fb) memset(fb, 0, sizeof *fb); }
void vmufb_print_string_into(vmufb_t*, const vmufb_font_t*, unsigned int, unsigned int, unsigned int, unsigned int, unsigned int, const char*) {}
void vmufs_dir_fill_time(vmu_dir_t*) {}
int vmufs_dir_free(vmu_root_t*, vmu_dir_t*) { return 0; }
int vmufs_dir_read(maple_device_t*, vmu_root_t*, vmu_dir_t*) { return -1; }
int vmufs_dir_write(maple_device_t*, vmu_root_t*, vmu_dir_t*) { return -1; }
int vmufs_fat_free(vmu_root_t*, uint16_t*) { return 0; }
int vmufs_fat_read(maple_device_t*, vmu_root_t*, uint16_t*) { return -1; }
int vmufs_fat_write(maple_device_t*, vmu_root_t*, uint16_t*) { return -1; }
int vmufs_file_delete(vmu_root_t*, uint16_t*, vmu_dir_t*, const char*) { return -1; }
int vmufs_file_write(maple_device_t*, vmu_root_t*, uint16_t*, vmu_dir_t*, vmu_dir_t*, void*, int) { return -1; }
int vmufs_mutex_lock(void) { return 0; }
int vmufs_mutex_unlock(void) { return 0; }
int vmufs_root_read(maple_device_t*, vmu_root_t*) { return -1; }

// --------------------------------------------------------------------------------------------- vblank / ASIC
int vblank_handler_add(asic_evt_handler hnd, void* data) {
    for (int i = 0; i < 8; ++i)
        if (!g_vbl[i].used) { g_vbl[i] = { hnd, data, true }; return i + 1; }
    return -1;
}
int vblank_handler_remove(int handle) {
    if (handle >= 1 && handle <= 8) g_vbl[handle - 1].used = false;
    return 0;
}
asic_evt_handler_entry_t asic_evt_set_handler(uint16_t code, asic_evt_handler handler, void* data) {
    const asic_evt_handler_entry_t old = g_asic[code & 0x3ff];
    g_asic[code & 0x3ff] = { handler, data };
    return old;
}
void asic_evt_remove_handler(uint16_t code) { asic_evt_set_handler(code, nullptr, nullptr); }
void asic_evt_enable(uint16_t, uint8_t) {}
void asic_evt_disable(uint16_t, uint8_t) {}
void asic_evt_disable_all(void) {}

extern "C" void k3ds_stack_check(void);
extern "C" void k3ds_xmtrx_report(void);
extern "C" void k3ds_thread_report(void);
void k3ds_vblank_dispatch(void) {
    { static unsigned n; if ((++n & 3) == 0) k3ds_stack_check(); }
    k3ds_input_poll();
    k3ds_irq_lock_enter();
    ++pvr_state.vbl_count;
    for (auto& h : g_vbl)
        if (h.used && h.h) h.h(ASIC_EVT_PVR_VBLANK_BEGIN, h.data);
    const asic_evt_handler_entry_t& e = g_asic[ASIC_EVT_PVR_VBLANK_BEGIN];
    if (e.hdl) e.hdl(ASIC_EVT_PVR_VBLANK_BEGIN, e.data);
    k3ds_irq_lock_leave();
}

// --------------------------------------------------------------------------------------------- sound (silent)
static void snd_boot() {
    if (g_aica) return;
    g_aica = static_cast<uint8_t*>(calloc(1, kAicaRam));
    g_blocks[0] = { 0x11000, kAicaRam - 0x11000, false };      // above the driver, as KOS's snd_mem
    g_nblocks = 1;
}
extern "C" void k3ds_audio_init(void);
extern "C" void k3ds_aica_reg_write(uint32_t r, uint32_t value);
extern "C" int k3ds_aica_voice_on(int ch);
extern "C" void k3ds_aica_kos_start(int ch, uint32_t base, uint32_t type, uint32_t length, bool loop, uint32_t freq,
                                    uint32_t vol, uint32_t pan);
extern "C" void k3ds_aica_kos_stop(int ch);
extern "C" int k3ds_aica_kos_pos(int ch, uint32_t* pos);
uint8_t* k3ds_aica_ram(void) { return g_aica; }
int snd_init(void) {
    snd_boot();
    static bool audio;
    if (!audio) { audio = true; k3ds_audio_init(); }
    return 0;
}
void snd_shutdown(void) {}
int snd_mem_init(uint32_t) { snd_boot(); return 0; }
void snd_mem_shutdown(void) {}
uint32_t snd_mem_malloc(size_t size) {
    snd_boot();
    size = (size + 31) & ~size_t(31);
    LightLock_Lock(&g_snd_lock);
    for (int i = 0; i < g_nblocks; ++i) {
        Block& b = g_blocks[i];
        if (b.used || b.size < size) continue;
        if (b.size > size && g_nblocks < 256) {
            memmove(&g_blocks[i + 2], &g_blocks[i + 1], sizeof(Block) * size_t(g_nblocks - i - 1));
            g_blocks[i + 1] = { b.at + uint32_t(size), b.size - uint32_t(size), false };
            ++g_nblocks;
            b.size = uint32_t(size);
        }
        b.used = true;
        const uint32_t at = b.at;
        LightLock_Unlock(&g_snd_lock);
        return at;
    }
    LightLock_Unlock(&g_snd_lock);
    return 0;
}
void snd_mem_free(uint32_t addr) {
    LightLock_Lock(&g_snd_lock);
    for (int i = 0; i < g_nblocks; ++i)
        if (g_blocks[i].at == addr) {
            g_blocks[i].used = false;
            // merge with the next / previous free block
            if (i + 1 < g_nblocks && !g_blocks[i + 1].used) {
                g_blocks[i].size += g_blocks[i + 1].size;
                memmove(&g_blocks[i + 1], &g_blocks[i + 2], sizeof(Block) * size_t(g_nblocks - i - 2));
                --g_nblocks;
            }
            if (i > 0 && !g_blocks[i - 1].used) {
                g_blocks[i - 1].size += g_blocks[i].size;
                memmove(&g_blocks[i], &g_blocks[i + 1], sizeof(Block) * size_t(g_nblocks - i - 1));
                --g_nblocks;
            }
            break;
        }
    LightLock_Unlock(&g_snd_lock);
}
uint32_t snd_mem_available(void) {
    uint32_t best = 0;
    for (int i = 0; i < g_nblocks; ++i) if (!g_blocks[i].used && g_blocks[i].size > best) best = g_blocks[i].size;
    return best;
}
// The KOS AICA driver's channel commands (snd_stream: start / delayed start / sync key-on / stop), kept as a clock:
// a playing channel's position (aica_channel_t.pos at AICA_CHANNEL(n) in sound RAM) advances with real time at its
// frequency, so streams (movie audio) see their buffers consumed. No sound is produced yet.
namespace {
constexpr uint32_t kAicaChannels = 0x20000, kChanBytes = 64, kPosOff = 40;
struct AicaChan { bool on, pending, loop; uint32_t base, length, freq; uint64_t t0; };
AicaChan g_ch[64];
void chan_pos(int n) {
    AicaChan& c = g_ch[n];
    uint32_t pos = 0;
    if (c.on && k3ds_aica_kos_pos(n, &pos)) {
        if (!c.loop && pos + 1 >= c.length) c.on = false;
    } else if (c.on && c.length && c.freq) {
        const uint64_t done = (k3ds_us() - c.t0) * c.freq / 1000000u;
        pos = c.loop ? uint32_t(done % c.length) : uint32_t(done < c.length ? done : c.length - 1);
        if (!c.loop && done >= c.length) c.on = false;
    }
    memcpy(g_aica + kAicaChannels + n * kChanBytes + kPosOff, &pos, 4);
}
}  // namespace
int snd_sh4_to_aica(void* packet, uint32_t) {
    snd_boot();
    const uint32_t* w = static_cast<const uint32_t*>(packet);
    if (w[1] != 2) return 0;                                   // AICA_CMD_CHAN
    const uint32_t* ch = w + 8;                                // aica_channel_t after the 8-word aica_cmd_t
    const uint32_t op = ch[0] & 0xf, start = ch[0] & 0x00300000u;
    LightLock_Lock(&g_snd_lock);
    if (op == 1 && start == 0x00200000u) {                     // START_SYNC: key on every channel in the mask
        for (int n = 0; n < 64; ++n)
            if ((uint64_t(w[3]) >> n & 1) && g_ch[n].pending) {
                g_ch[n].on = true; g_ch[n].pending = false; g_ch[n].t0 = k3ds_us();
                const uint32_t* p = reinterpret_cast<const uint32_t*>(g_aica + kAicaChannels + n * kChanBytes);
                k3ds_aica_kos_start(n, p[1], p[2], p[3], p[4] != 0, p[7], p[8], p[9]);
            }
    } else if (op == 1 && w[3] < 64) {
        AicaChan& c = g_ch[w[3]];
        c.base = ch[1]; c.length = ch[3]; c.loop = ch[4] != 0; c.freq = ch[7];
        memcpy(g_aica + kAicaChannels + w[3] * kChanBytes, ch, kChanBytes);
        c.pending = start == 0x00100000u;
        c.on = !c.pending;
        c.t0 = k3ds_us();
        if (c.on) k3ds_aica_kos_start(int(w[3]), ch[1], ch[2], ch[3], ch[4] != 0, ch[7], ch[8], ch[9]);
        chan_pos(int(w[3]));
    } else if (op == 2 && w[3] < 64) {
        g_ch[w[3]].on = g_ch[w[3]].pending = false;
        k3ds_aica_kos_stop(int(w[3]));
    }
    LightLock_Unlock(&g_snd_lock);
    return 0;
}
void snd_sh4_to_aica_start(void) {}
void snd_sh4_to_aica_stop(void) {}
int snd_aica_to_sh4(void*) { return 0; }
void snd_poll_resp(void) {}
int snd_sfx_chn_alloc(void) {
    for (int i = 0; i < 64; ++i) if (!(g_chn_used >> i & 1)) { g_chn_used |= 1ULL << i; return i; }
    return -1;
}
void snd_sfx_chn_free(int chn) { if (chn >= 0 && chn < 64) g_chn_used &= ~(1ULL << chn); }
void snd_pcm16_split(uint32_t* data, uint32_t* left, uint32_t* right, size_t size) {
    const int16_t* s = reinterpret_cast<const int16_t*>(data);
    int16_t* l = reinterpret_cast<int16_t*>(left); int16_t* r = reinterpret_cast<int16_t*>(right);
    for (size_t i = 0; i < size / 4; ++i) { l[i] = s[2 * i]; r[i] = s[2 * i + 1]; }
}
void snd_pcm8_split(uint32_t* data, uint32_t* left, uint32_t* right, size_t size) {
    const uint8_t* s = reinterpret_cast<const uint8_t*>(data);
    uint8_t* l = reinterpret_cast<uint8_t*>(left); uint8_t* r = reinterpret_cast<uint8_t*>(right);
    for (size_t i = 0; i < size / 2; ++i) { l[i] = s[2 * i]; r[i] = s[2 * i + 1]; }
}
void snd_adpcm_split(uint32_t* data, uint32_t* left, uint32_t* right, size_t size) {
    const uint8_t* s = reinterpret_cast<const uint8_t*>(data);
    uint8_t* l = reinterpret_cast<uint8_t*>(left); uint8_t* r = reinterpret_cast<uint8_t*>(right);
    for (size_t i = 0; i < size / 2; ++i) {
        const uint8_t a = s[2 * i], b = s[2 * i + 1];
        l[i] = uint8_t((a & 0x0f) | (b << 4)); r[i] = uint8_t((a >> 4) | (b & 0xf0));
    }
}
void spu_memload(uintptr_t to, const void* from, size_t length) {
    snd_boot();
    to &= 0x1fffff;
    if (to + length <= kAicaRam) memcpy(g_aica + to, from, length);
}
void spu_memload_sq(uintptr_t to, const void* from, size_t length) { spu_memload(to, from, length); }
void spu_memread(void* to, uintptr_t from, size_t length) {
    snd_boot();
    from &= 0x1fffff;
    if (from + length <= kAicaRam) memcpy(to, g_aica + from, length); else memset(to, 0, length);
}
void spu_memset(uintptr_t to, uint32_t what, size_t length) {
    snd_boot();
    to &= 0x1fffff;
    uint32_t* p = reinterpret_cast<uint32_t*>(g_aica + to);
    if (to + length <= kAicaRam) for (size_t i = 0; i < length / 4; ++i) p[i] = what;
}
void spu_memset_sq(uintptr_t to, uint32_t what, size_t length) { spu_memset(to, what, length); }
int spu_dma_transfer(void* from, uintptr_t dest, size_t length, int, spu_dma_callback_t cb, void* cbdata) {
    spu_memload(dest, from, length);
    if (cb) cb(cbdata);
    return 0;
}
void spu_enable(void) {}
void spu_disable(void) {}
int spu_init(void) { snd_boot(); return 0; }
void g2_fifo_wait(void) {}
uint32_t g2_read_32(uintptr_t address) {
    if ((address & 0xff000000u) == 0xa0000000u || (address & 0xff000000u) == 0x00000000u) {
        snd_boot();
        const uintptr_t r = address & 0x00ffffffu;
        if (r >= 0x00700000u && r < 0x00702000u) {             // channel registers: KEYONB of a playing channel
            const int n = int((r - 0x00700000u) / 0x80);
            return ((r & 0x7f) == 0 && n < 64 && (g_ch[n].on || k3ds_aica_voice_on(n))) ? 0x4000u : 0;
        }
        if (r >= 0x00800000u + kAicaChannels && r < 0x00800000u + kAicaChannels + 64 * kChanBytes) {
            const int n = int((r - 0x00800000u - kAicaChannels) / kChanBytes);
            LightLock_Lock(&g_snd_lock);
            chan_pos(n);
            LightLock_Unlock(&g_snd_lock);
        }
        const uintptr_t a = address & 0x1fffff;
        if ((address & 0x00f00000u) < 0x00800000u + 0x200000u) {
            uint32_t v; memcpy(&v, g_aica + (a & (kAicaRam - 4)), 4); return v;
        }
    }
    return 0;
}
void g2_write_32(uintptr_t address, uint32_t value) {
    if ((address & 0xff000000u) == 0xa0000000u || (address & 0xff000000u) == 0x00000000u) {
        const uint32_t r = uint32_t(address) & 0x00ffffffu;
        if (r >= 0x00700000u && r < 0x00702000u) { k3ds_aica_reg_write(r, value); return; }
        if (r >= 0x00800000u && r < 0x00a00000u) { snd_boot(); memcpy(g_aica + (r & (kAicaRam - 4)), &value, 4); }
    }
}

// --------------------------------------------------------------------------------------------- misc
void bfont_draw_str_ex(void*, uint32_t, uint32_t, uint32_t, uint8_t, bool, const char*) {}
void bfont_draw_str(void*, uint32_t, bool, const char*) {}

uint32_t net_crc32le(const uint8_t* data, int size) {
    uint32_t rv = 0xFFFFFFFF;
    for (int i = 0; i < size; ++i) {
        rv ^= data[i];
        for (int k = 0; k < 8; ++k) rv = (0xEDB88320 & (-(rv & 1))) ^ (rv >> 1);
    }
    return ~rv;
}
uint32_t net_crc32be(const uint8_t* data, int size) {
    uint32_t rv = 0xFFFFFFFF;
    for (int i = 0; i < size; ++i) {
        rv ^= uint32_t(data[i]) << 24;
        for (int k = 0; k < 8; ++k) rv = (rv & 0x80000000u) ? (rv << 1) ^ 0x04C11DB7u : rv << 1;
    }
    return ~rv;
}
uint16_t net_crc16ccitt(const uint8_t* data, int size, uint16_t start) {
    uint16_t rv = start, tmp;
    while (size--) {
        tmp = uint16_t((rv >> 8) ^ *data++);
        tmp ^= tmp >> 4;
        rv = uint16_t((rv << 8) ^ (tmp << 12) ^ (tmp << 5) ^ tmp);
    }
    return rv;
}

// --------------------------------------------------------------------------------------------- XMTRX
// One software XMTRX shared by KOS's mat_* (include/override/dc/matrix.h), SH4ZAM's software back-end and the
// room renderer's host path (room/mesh_fastpath.hpp vp_host_xmtrx): 16 floats, column j = elements 4j..4j+3.
float vp_host_xmtrx[4][4];
// diagnostics: which KOS threads load and read the XMTRX (summary in the log every 10 s)
static unsigned g_xm_load[64], g_xm_read[64];
static inline unsigned xm_tid() { kthread_t* t = thd_current_3ds(); return t ? unsigned(t->tid) & 63 : 0; }
float* re4dc_xmtrx(void) { ++g_xm_read[xm_tid()]; return &vp_host_xmtrx[0][0]; }
void* shz_xmtrx_state_(void) { ++g_xm_read[xm_tid()]; return vp_host_xmtrx; }
void k3ds_xmtrx_report(void) {
    char b[400]; int n = snprintf(b, sizeof b, "XMTRX use (tid load/read):");
    for (int i = 0; i < 64; ++i)
        if (g_xm_load[i] || g_xm_read[i]) n += snprintf(b + n, sizeof b - n, " %d:%u/%u", i, g_xm_load[i], g_xm_read[i]);
    re4dc_log("%s\n", b);
    memset(g_xm_load, 0, sizeof g_xm_load); memset(g_xm_read, 0, sizeof g_xm_read);
}
void mat_load(const matrix_t* src) { ++g_xm_load[xm_tid()]; memcpy(vp_host_xmtrx, src, sizeof vp_host_xmtrx); }
void mat_store(matrix_t* out) { memcpy(out, vp_host_xmtrx, sizeof vp_host_xmtrx); }
void mat_identity(void) {
    memset(vp_host_xmtrx, 0, sizeof vp_host_xmtrx);
    for (int i = 0; i < 4; ++i) vp_host_xmtrx[i][i] = 1.0f;
}
void mat_apply(const matrix_t* src) {         // XMTRX = XMTRX x src
    const float (*b)[4] = reinterpret_cast<const float (*)[4]>(src);
    float r[4][4];
    for (int c = 0; c < 4; ++c)
        for (int row = 0; row < 4; ++row)
            r[c][row] = vp_host_xmtrx[0][row] * b[c][0] + vp_host_xmtrx[1][row] * b[c][1] +
                        vp_host_xmtrx[2][row] * b[c][2] + vp_host_xmtrx[3][row] * b[c][3];
    memcpy(vp_host_xmtrx, r, sizeof r);
}
void mat_transform(const vector_t* in, vector_t* out, int cnt, int skip) {
    const uint8_t* ip = reinterpret_cast<const uint8_t*>(in);
    uint8_t* op = reinterpret_cast<uint8_t*>(out);
    for (int i = 0; i < cnt; ++i) {
        const float* v = reinterpret_cast<const float*>(ip);
        float x = v[0], y = v[1], z = v[2], w = 1.0f;
        re4dc_ftrv(&x, &y, &z, &w);
        float* o = reinterpret_cast<float*>(op);
        const float iw = 1.0f / w;
        o[0] = x * iw; o[1] = y * iw; o[2] = iw;
        ip += skip; op += skip;
    }
}

// Weak stand-ins for symbols whose Dreamcast definitions are SH-4 only.
__attribute__((weak)) int re4dc_skel_scope;
__attribute__((weak)) unsigned re4dc_model_source_stamp(void) { return unsigned(k3ds_us()); }

}  // extern "C"
