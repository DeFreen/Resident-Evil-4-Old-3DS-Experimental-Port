// kos3ds: the 3DS program around the Dreamcast game. main() sets up the 3DS side, then runs the game's own main
// (src/game/main.cpp, renamed re4dc_game_main at link time) on this thread. Two helper threads run on the system
// core: the vertical blank (the game's VI clock and KOS vblank handlers, 60 Hz) and the presenter (draws each
// finished TA scene with citro3d). The bottom screen shows the log.
#include <3ds.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <malloc.h>
#include <unistd.h>
#include <dc/video.h>
#include <arch/irq.h>
#include <kos/dbgio.h>
#include <kos/dbglog.h>
#include <sys/iosupport.h>
#include <sys/stat.h>
#include "k3ds.h"
#include "sdfs.h"

extern "C" int re4dc_game_main(void);
extern "C" void __real_re4dc_log(const char* fmt, ...);

// The game runs on the main thread: give it the stack a KOS main thread has room for.
extern "C" { u32 __stacksize__ = 1024 * 1024; }

extern "C" { uintptr_t re4dc_3ds_mem_top; void k3ds_install_exc(void); void re4dc_log(const char*, ...); int k3ds_far_cull = 1, k3ds_anim_lod = 1; extern float k3ds_draw_far, k3ds_fog_start; }
// The game's arena takes all of the heap but a few KiB; the newlib heap (thread stacks, mapped files, the C
// library) then ran out in the village (heap_free 0 KiB) just before the console froze. Hold this much back.
static void* g_kos_reserve;
constexpr size_t kKosReserve = 2560u << 10;
extern "C" void k3ds_after_arena(void) {
    if (!g_kos_reserve) return;
    free(g_kos_reserve);
    g_kos_reserve = nullptr;
    re4dc_log("kos3ds: %u KiB of heap kept for KOS/newlib\n", unsigned(kKosReserve >> 10));
}

namespace {
SdFile* g_logf;
uint64_t g_log_pos;
char g_log_buf[8192];
size_t g_log_fill;
LightLock g_log_lock = 1;           // unlocked: usable from static constructors, before main
constexpr int kLines = 28;
char g_lines[kLines][52];
int g_line_head;
volatile bool g_console_dirty;
char g_status[52] = "re4dc 3DS";
char g_last[52];   // the newest log line, shown on the bottom screen by the watchdog (a photo of a freeze shows it)
volatile bool g_quit;
volatile bool g_boot_flush = false;   // true: every line reaches the SD card at once (each SD write costs milliseconds on the console)
volatile bool g_fatal;
char g_fatal_msg[128];

uint64_t flush_until;   // every log line reaches the SD card until then (a sub screen is opening)
void log_line(const char* s) {
    LightLock_Lock(&g_log_lock);
    if (g_logf) {
        const size_t n = strlen(s);
        if (g_log_fill + n > sizeof g_log_buf) { sd_write_at(g_logf, g_log_pos, g_log_buf, g_log_fill); g_log_pos += g_log_fill; g_log_fill = 0; }
        if (n <= sizeof g_log_buf) { memcpy(g_log_buf + g_log_fill, s, n); g_log_fill += n; }
        if ((g_boot_flush || k3ds_us() < flush_until) && g_log_fill) { sd_write_at(g_logf, g_log_pos, g_log_buf, g_log_fill); g_log_pos += g_log_fill; g_log_fill = 0; }
    }
    // split into console lines
    const char* p = s;
    while (*p) {
        const char* nl = strchr(p, '\n');
        const size_t n = nl ? size_t(nl - p) : strlen(p);
        if (n || nl) {
            char* L = g_lines[g_line_head];
            snprintf(L, sizeof g_lines[0], "%.*s", int(n < 50 ? n : 50), p);
            if (n) memcpy(g_last, L, sizeof g_last);
            g_line_head = (g_line_head + 1) % kLines;
        }
        p += n + (nl ? 1 : 0);
        if (!nl) break;
    }
    g_console_dirty = true;
    LightLock_Unlock(&g_log_lock);
}

extern "C" void k3ds_sd_stats(unsigned*, unsigned*, unsigned*, unsigned*);
volatile unsigned g_fault[4]; volatile bool g_faulted;   // drawn by the watchdog (row 28)
extern "C" void k3ds_con_fault(unsigned pc, unsigned lr, unsigned far, int type) {
    g_fault[0] = pc; g_fault[1] = lr; g_fault[2] = far; g_fault[3] = unsigned(type); g_faulted = true;
}
void flush_log() {
    LightLock_Lock(&g_log_lock);
    if (g_logf && g_log_fill) { sd_write_at(g_logf, g_log_pos, g_log_buf, g_log_fill); g_log_pos += g_log_fill; g_log_fill = 0; }
    LightLock_Unlock(&g_log_lock);
}

const devoptab_t* g_console_dev;      // libctru's console (saved before stdout is pointed at the log)
__thread bool t_in_log;               // inside __wrap_re4dc_log: the game's own echo to stdout is a duplicate

void con_print(const char* fmt, ...) {
    char b[160];
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (g_console_dev && g_console_dev->write_r && n > 0) g_console_dev->write_r(_REENT, nullptr, b, size_t(n < 159 ? n : 159));
}

void draw_console() {
    if (!g_console_dirty) return;
    // copy the lines out first: the console write must not run under the log lock
    static char lines[kLines][52];
    static char status[52];
    LightLock_Lock(&g_log_lock);
    g_console_dirty = false;
    for (int i = 0; i < kLines; ++i) memcpy(lines[i], g_lines[(g_line_head + i) % kLines], sizeof lines[i]);
    snprintf(status, sizeof status, "%s", g_fatal ? "re4dc 3DS: PARADO (veja o log)" : g_status);
    LightLock_Unlock(&g_log_lock);
    con_print("\x1b[1;1H\x1b[2J");
    con_print("\x1b[1;1H%-40.40s", status);
    for (int i = 0; i < kLines; ++i) con_print("\x1b[%d;1H%-40.40s", i + 2, lines[i]);
}

// ------------------------------------------------------------------------------------------- helper threads
extern "C" void k3ds_set_runfast(void);
extern "C" volatile uint32_t k3ds_stage_us[5];
extern "C" volatile uint32_t k3ds_mix_ticks;
extern "C" void k3ds_gm_stats(unsigned*, unsigned*, unsigned*, unsigned*);
// v88: idle meter. The lowest priority thread on the application core: the time it gets to run is the CPU nobody
// else wanted (0 = the core is saturated; a lot = the frame rate is held by waiting, not by computing).
volatile uint64_t g_idle_ticks;
void idle_thread(void*) {
    uint64_t last = svcGetSystemTick();
    while (!g_quit) {
        const uint64_t now = svcGetSystemTick();
        const uint64_t d = now - last;
        if (d < SYSCLOCK_ARM11 / 20000) g_idle_ticks += d;   // < 50 us since the last pass: we were running
        last = now;
    }
}
void vblank_thread(void*) {
    k3ds_set_runfast();
    // A steady 60 Hz from the system tick (not the GSP event: Azahar can leave it asleep while a homebrew boots).
    const uint64_t period = SYSCLOCK_ARM11 / 60;
    uint64_t next = svcGetSystemTick() + period;
    while (!g_quit) {
        const int64_t wait = int64_t(next - svcGetSystemTick());
        if (wait > 0) svcSleepThread(wait * 1000000000LL / SYSCLOCK_ARM11);
        next += period;
        if (int64_t(svcGetSystemTick() - next) > int64_t(period) * 4) next = svcGetSystemTick() + period;  // fell behind
        { const uint64_t v0 = k3ds_us(); k3ds_vblank_dispatch(); k3ds_stage_us[4] += uint32_t(k3ds_us() - v0); }
    }
}

// Hang watch on its own high-priority thread (the vblank thread can block on the irq lock a stuck thread holds):
// no scene finished for 5 s -> every thread's state, once per stall.
extern "C" void k3ds_thread_report(void);
extern "C" volatile unsigned k3ds_audio_stage;
extern "C" int k3ds_thread_table(char* b, int cap);
extern "C" int k3ds_io_files(char* b, int cap);
extern "C" uint32_t k3ds_frame_count(void);
extern "C" void __wrap_re4dc_log(const char* fmt, ...);
extern "C" void k3ds_io_stats(uint32_t* reads, uint32_t* bytes, uint32_t* us);
extern "C" void k3ds_perf_take(uint32_t* wait_us, uint32_t* render_us);
extern "C" volatile uint32_t k3ds_log_lines, k3ds_log_dropped;
extern "C" volatile int k3ds_render_stage, k3ds_render_detail;
extern "C" volatile int k3ds_render_stage;
extern "C" volatile int k3ds_render_detail;
extern "C" volatile void* k3ds_main_fn;
extern "C" volatile void* k3ds_main_site;
void watchdog_thread(void*) {
    struct Sample { const void* fn; const void* site; uint32_t n; };
    static Sample samples[64];
    uint32_t last = 0; unsigned still = 0; bool reported = false;
    uint64_t perf_t = k3ds_us(); uint32_t perf_f = k3ds_frame_count();
    // watch.txt: the PERF line and the thread table every 4 s, written without the log's lock
    SdFile* wf = sd_open("/3ds/re4dc-3ds/watch.txt", SD_WRITE | SD_CREATE | SD_TRUNC);
    sd_reserve(wf, 1u << 20);
    uint64_t wpos = 0;
    static char wbuf[4096];
    while (!g_quit) {
        for (int k = 0; k < 10; ++k) {   // 25 ms apart: where the main thread is (profiling builds)
            svcSleepThread(25000000LL);
            const void* fn = const_cast<const void*>(k3ds_main_fn);
            const void* site = const_cast<const void*>(k3ds_main_site);
            if (!fn) continue;
            int at = -1, low = 0;
            for (int i = 0; i < 64; ++i) {
                if (samples[i].fn == fn && samples[i].site == site) { at = i; break; }
                if (samples[i].n < samples[low].n) low = i;
            }
            if (at < 0) { at = low; samples[at] = { fn, site, 0 }; }
            ++samples[at].n;
        }
        unsigned sdrm = 0, sdwm = 0, sdrn = 0, sdwn = 0;
        k3ds_sd_stats(&sdrm, &sdwm, &sdrn, &sdwn);
        {   // a live status line on the bottom screen (row 30): a frozen console keeps the last one for a photo
            static unsigned tick;
            if (g_console_dev && g_console_dev->write_r && (++tick & 3) == 0) {
                char b[64];
                const int n = snprintf(b, sizeof b, "\x1b[30;1Ht%u f%u r%d/%d l%u h%u r%u/%u w%u/%u ", unsigned(k3ds_us() / 1000000ULL),
                                       unsigned(k3ds_frame_count()), int(k3ds_render_stage), int(k3ds_render_detail),
                                       unsigned(linearSpaceFree() >> 10), unsigned((re4dc_3ds_mem_top - uintptr_t(sbrk(0))) >> 10), sdrm, sdrn, sdwm, sdwn);
                g_console_dev->write_r(_REENT, nullptr, b, size_t(n < 63 ? n : 63));
                if (g_faulted) {
                    char b3[64];
                    const int n3 = snprintf(b3, sizeof b3, "\x1b[28;1HFALHA t%u pc%08x lr%08x a%08x", g_fault[3], g_fault[0], g_fault[1], g_fault[2]);
                    g_console_dev->write_r(_REENT, nullptr, b3, size_t(n3 < 63 ? n3 : 63));
                }
                char b2[64];
                const int n2 = snprintf(b2, sizeof b2, "\x1b[29;1H%-39.39s", g_last);
                g_console_dev->write_r(_REENT, nullptr, b2, size_t(n2 < 63 ? n2 : 63));
                gfxFlushBuffers();
            }
        }
        if (k3ds_us() - perf_t >= 4000000ULL) {   // every 4 s: where the time goes (console tuning)
            const uint64_t now = k3ds_us();
            const uint32_t f = k3ds_frame_count(), frames = f - perf_f;
            const double secs = double(now - perf_t) / 1e6;
            uint32_t reads, bytes, io_us, wait_us, render_us;
            k3ds_io_stats(&reads, &bytes, &io_us);
            k3ds_perf_take(&wait_us, &render_us);
            if (wf) {
                int n = snprintf(wbuf, sizeof wbuf, "t=%.1f s fps=%.1f render_ms=%.1f io %u reads %u ms render_stage=%d/%d linear_free=%u KiB heap_free=%u KiB\n",
                                 double(now) / 1e6, frames / secs, frames ? render_us / 1000.0 / frames : 0.0, reads,
                                 io_us / 1000, int(k3ds_render_stage), int(k3ds_render_detail), unsigned(linearSpaceFree() >> 10),
                                 unsigned(mallinfo().fordblks >> 10));
                {
                    uint32_t st[5];
                    for (int i = 0; i < 5; ++i) { st[i] = k3ds_stage_us[i]; k3ds_stage_us[i] = 0; }
                    const double fr = frames ? double(frames) : 1.0;
                    n += snprintf(wbuf + n, sizeof wbuf - n, "stages ms/frame: parse %.1f fog %.1f tex %.1f gpu %.1f; vblank %.0f ms/s; mixer %.0f ms/s; IDLE core0 %.0f ms/s%s",
                                  st[0] / 1000.0 / fr, st[1] / 1000.0 / fr, st[2] / 1000.0 / fr, st[3] / 1000.0 / fr,
                                  st[4] / 1000.0 / secs, double(k3ds_mix_ticks) * 1000.0 / SYSCLOCK_ARM11 / secs, double(g_idle_ticks) * 1000.0 / SYSCLOCK_ARM11 / secs, "");
                    g_idle_ticks = 0;
                    unsigned gd, gb, gf, gk;
                    k3ds_gm_stats(&gd, &gb, &gf, &gk);
                    n += snprintf(wbuf + n, sizeof wbuf - n, "; GPU meshlets %u/frame, %u built, %u failed, %u KiB\n",
                                  frames ? gd / frames : gd, gb, gf, gk);
                    k3ds_mix_ticks = 0;
                }
                n += k3ds_thread_table(wbuf + n, int(sizeof wbuf) - n);
                n += k3ds_io_files(wbuf + n, int(sizeof wbuf) - n);
                for (int r = 0; r < 20 && n < int(sizeof wbuf) - 80; ++r) {   // the main thread's top samples
                    int best = -1;
                    for (int i = 0; i < 64; ++i) if (samples[i].n && (best < 0 || samples[i].n > samples[best].n)) best = i;
                    if (best < 0) break;
                    n += snprintf(wbuf + n, sizeof wbuf - size_t(n), " main %3lu fn %08lx from %08lx\n", (unsigned long)samples[best].n,
                                  (unsigned long)uintptr_t(samples[best].fn), (unsigned long)uintptr_t(samples[best].site));
                    samples[best].n = 0;
                }
                memset(samples, 0, sizeof samples);
                if (sd_write_at(wf, wpos, wbuf, size_t(n)) > 0) wpos += uint64_t(n);
            }
            __wrap_re4dc_log("PERF fps=%.1f render_ms=%.1f game_wait_ms=%.1f io: %u reads %u KiB %u ms log: %u lines %u dropped render_stage=%d/%d\n",
                             frames / secs, frames ? render_us / 1000.0 / frames : 0.0, frames ? wait_us / 1000.0 / frames : 0.0,
                             reads, bytes >> 10, io_us / 1000, unsigned(k3ds_log_lines), unsigned(k3ds_log_dropped),
                             int(k3ds_render_stage), int(k3ds_render_detail));
            flush_log();   // from here, not only from the presenter: the presenter may be the one stuck
            k3ds_log_lines = k3ds_log_dropped = 0;
            perf_t = now; perf_f = f;
        }
        const uint32_t f = k3ds_frame_count();
        if (f != last) { last = f; still = 0; reported = false; continue; }
        if (++still >= 120 && !reported) { reported = true; k3ds_thread_report(); flush_log(); }
    }
}

extern "C" void k3ds_set_runfast(void);
void presenter_thread(void*) {
    k3ds_set_runfast();
    k3ds_render_init();
    uint64_t next_console = 0;
    while (!g_quit) {
        const int drawn = k3ds_render_pending();
        if (drawn && k3ds_us() > 20000000ULL) g_boot_flush = false;   // after boot the log is written in 8 KiB blocks
        const uint64_t now = k3ds_us();
        if (now >= next_console) {
            // The bottom screen's log console costs CPU on every redraw; once the game is drawing it stays as it is
            // (a fatal message still shows).
            static unsigned drawn_total;
            drawn_total += drawn ? 1u : 0u;
            if ((drawn_total < 60 && now < 20000000ULL) || g_fatal) { draw_console(); gfxFlushBuffers(); }
            // the log is flushed by the watchdog thread: an SD stall here would block the render completions
            next_console = now + 2000000;   // the log reaches the SD card every 2 s (each write waits on the card)
        }
        if (!drawn) svcSleepThread(1000000);
    }
}
}  // namespace

extern "C" {

void re4dc_3ds_printf(const char* fmt, ...) {
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    log_line(line);
}
void re4dc_3ds_status(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_status, sizeof g_status, fmt, ap);
    va_end(ap);
    g_console_dirty = true;
}

// Every game log line also reaches the SD card and the bottom screen (link: --wrap=re4dc_log).
volatile uint32_t k3ds_log_lines, k3ds_log_dropped;
void __wrap_re4dc_log(const char* fmt, ...) {
    // The game logs some lines every frame: at most 3 lines per format per second reach the log (each costs two
    // formats, a copy and the console on a 268 MHz CPU).
    {
        static const char* keys[64]; static uint32_t counts[64]; static uint64_t window;
        const uint64_t now = k3ds_us();
        if (now - window > 1000000ULL) { window = now; memset(counts, 0, sizeof counts); }
        const unsigned b = (uintptr_t(fmt) >> 2) & 63;
        if (keys[b] != fmt) { keys[b] = fmt; counts[b] = 0; }
        if (++counts[b] > 3 && k3ds_us() >= flush_until) { ++k3ds_log_dropped; return; }
        ++k3ds_log_lines;
    }
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    log_line(line);
    // Lines that may be the last words, and every line for 20 s after a sub screen starts opening (it has hung there).
    // The first room frame has stopped the console for good: every line from the room's texture preload on
    // goes to the SD card at once for 20 s, so the log ends at the last thing that happened.
    if (strstr(line, "MISSING") || strstr(line, "HANG") || strstr(line, "no RAM") ) flush_log();
    // (the game's own log ring, mem.cpp, is not used on the 3DS: a second format per line for nothing)
}

void k3ds_log_flush(void) { flush_log(); }
void re4dc_3ds_fatal(const char* what) {
    snprintf(g_fatal_msg, sizeof g_fatal_msg, "%s", what ? what : "?");
    g_fatal = true;
    re4dc_3ds_printf("FATAL: %s\n", g_fatal_msg);
    flush_log();
    k3ds_irq_release_all();
    for (;;) svcSleepThread(100000000LL);
}

// The game's halt (fault.cpp re4dc_halt) without the console's crash screen (link: --wrap=re4dc_halt).
void __wrap_re4dc_halt(const char* file, int line) {
    char m[128];
    snprintf(m, sizeof m, "halt %s:%d", file ? file : "?", line);
    re4dc_3ds_fatal(m);
}

// KOS's debug console: printf / stdout of the game.
static dbgio_handler_t* g_dbg_handlers[4];
int dbgio_add_handler(dbgio_handler_t* h) {
    for (auto& x : g_dbg_handlers) if (!x) { x = h; return 0; }
    return -1;
}
int dbgio_dev_select(const char*) { return -1; }   // stdout stays ours (newlib -> log)
int dbgio_write_str(const char* s) { log_line(s); return int(strlen(s)); }
int dbgio_printf(const char* fmt, ...) {
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    log_line(line);
    return 0;
}
int dbglog_level = 7;
void dbglog_set_level(int level) { dbglog_level = level; }

void arch_exit(void) {
    re4dc_3ds_printf("arch_exit\n");
    flush_log();
    g_quit = true;
    svcSleepThread(200000000LL);
    gfxExit();
    exit(0);
}
void arch_reboot(void) { arch_exit(); }
void arch_icache_sync_range(uintptr_t, size_t) {}
void arch_icache_inval_range(uintptr_t, size_t) {}
int hardware_sys_mode(int* region) { if (region) *region = 1; return 0; }   // NTSC-U console, region Americas

}  // extern "C"

// newlib's stdout / stderr (printf from the game) -> the log
static ssize_t con_write(struct _reent*, void*, const char* ptr, size_t len) {
    if (t_in_log) return ssize_t(len);
    char buf[257];
    size_t done = 0;
    while (done < len) {
        const size_t n = len - done < 256 ? len - done : 256;
        memcpy(buf, ptr + done, n); buf[n] = 0;
        log_line(buf);
        done += n;
    }
    return ssize_t(len);
}
static devoptab_t make_con() { devoptab_t d; memset(&d, 0, sizeof d); d.name = "con"; d.write_r = con_write; return d; }
static const devoptab_t g_con = make_con();

// The log opens before the game's static constructors run (libctru mounts the SD card before them).
__attribute__((constructor(101))) static void early_log() {
    sd_mkdir("/3ds/re4dc-3ds");
    g_logf = sd_open("/3ds/re4dc-3ds/re4dc-3ds.log", SD_WRITE | SD_CREATE | SD_TRUNC);
    log_line("re4dc 3DS: static constructors\n");
}

int main(int, char**) {
    gfxInitDefault();
    consoleInit(GFX_BOTTOM, nullptr);
    osSetSpeedupEnable(true);
    if (!g_logf) g_logf = sd_open("/3ds/re4dc-3ds/re4dc-3ds.log", SD_WRITE | SD_CREATE | SD_TRUNC);
    sd_reserve(g_logf, 4u << 20);   // the log's tail is zero bytes up to 4 MiB
    g_console_dev = devoptab_list[STD_OUT];
    devoptab_list[STD_OUT] = &g_con;
    devoptab_list[STD_ERR] = &g_con;
    setvbuf(stdout, nullptr, _IONBF, 0);
    re4dc_3ds_printf("re4dc 3DS (%s %s)\n", __DATE__, __TIME__);
    {
        // KOS _arch_mem_top: the top of the newlib heap (the game sizes its arena from the break up to here).
        extern char* fake_heap_end;
        re4dc_3ds_mem_top = uintptr_t(fake_heap_end);
        struct mallinfo mi = mallinfo();
        re4dc_3ds_printf("heap: break %p top %p (%lu KiB), linear free %lu KiB\n", sbrk(0), (void*)re4dc_3ds_mem_top,
                         (unsigned long)((re4dc_3ds_mem_top - uintptr_t(sbrk(0))) >> 10), (unsigned long)(linearSpaceFree() >> 10));
        (void)mi;
    }
    k3ds_threads_init();
    k3ds_pvr_boot();
    vid_set_mode(DM_640x480, PM_RGB565);
    if (k3ds_disc_open() != 0) {
        re4dc_3ds_printf("disco: coloque o disco GDEMU em\n  sdmc:/3ds/re4dc-3ds/disc/ (disc.gdi + tracks)\n");
        re4dc_3ds_fatal("disc image not found");
    }
    // helper threads on the system core (the game keeps the application core)
    // v84: in play the presenter on the system core ran 50x slower than in the cutscenes (every stage alike, the
    // vblank thread too): that core is taken by the system in play. The presenter now shares the application core,
    // above the game's threads; sdmc:/3ds/re4dc-3ds/core1.txt puts it back on core 1.
    bool core1 = false;
    if (SdFile* f = sd_open("/3ds/re4dc-3ds/core1.txt", SD_READ)) { core1 = true; sd_close(f); }
    APT_SetAppCpuTimeLimit(core1 ? 80 : 30);
    {   // v93: static scenery on the GPU unless sdmc:/3ds/re4dc-3ds/gpu_off.txt exists
        extern int k3ds_gpu_scenery;
        if (SdFile* f = sd_open("/3ds/re4dc-3ds/gpu_off.txt", SD_READ)) { k3ds_gpu_scenery = 0; sd_close(f); }
        re4dc_3ds_printf("GPU scenery %s\n", k3ds_gpu_scenery ? "on" : "off (gpu_off.txt)");
        if (SdFile* f = sd_open("/3ds/re4dc-3ds/nocull.txt", SD_READ)) { k3ds_far_cull = 0; sd_close(f); }
        // v96: distancia.txt = draw distance in metres (0 = the game's own fog and distance); default 7 m
        if (SdFile* f = sd_open("/3ds/re4dc-3ds/distancia.txt", SD_READ)) {
            char b[16] = {};
            sd_read_at(f, 0, b, sizeof b - 1);
            sd_close(f);
            const float m = float(atof(b));
            k3ds_draw_far = m > 0.0f ? m * 1000.0f : 0.0f;
            k3ds_fog_start = k3ds_draw_far * 0.43f;
        }
        re4dc_3ds_printf("draw distance %.1f m\n", double(k3ds_draw_far / 1000.0f));
        if (SdFile* f = sd_open("/3ds/re4dc-3ds/noanimlod.txt", SD_READ)) { k3ds_anim_lod = 0; sd_close(f); }
        re4dc_3ds_printf("draw distance %s, animation LOD %s\n", k3ds_far_cull ? "on" : "off", k3ds_anim_lod ? "on" : "off");
    }
    Thread vb = threadCreate(vblank_thread, nullptr, 16 * 1024, 0x18, 1, true);
    Thread pr = threadCreate(presenter_thread, nullptr, 64 * 1024, core1 ? 0x28 : 0x2a, core1 ? 1 : 0, true);
    re4dc_3ds_printf("presenter on core %d\n", core1 ? 1 : 0);
    threadCreate(idle_thread, nullptr, 4 * 1024, 0x3f, 0, true);
    threadCreate(watchdog_thread, nullptr, 16 * 1024, 0x19, 0, true);
    if (!vb || !pr) {
        re4dc_3ds_printf("core 1 unavailable: helper threads on core 0\n");
        if (!vb) vb = threadCreate(vblank_thread, nullptr, 16 * 1024, 0x18, 0, true);
        if (!pr) pr = threadCreate(presenter_thread, nullptr, 64 * 1024, 0x2f, 0, true);
    }
    svcSetThreadPriority(CUR_THREAD_HANDLE, 0x30);
    k3ds_install_exc();
    re4dc_3ds_status("re4dc 3DS: jogo rodando");
    g_kos_reserve = malloc(kKosReserve);   // freed once the game has its arena: newlib heap headroom (v81)
    const int rv = re4dc_game_main();
    re4dc_3ds_printf("game main returned %d\n", rv);
    arch_exit();
    return rv;
}

// libctru's default __appInit also mounts sdmc: through its devoptab, whose path conversion faults in this build on
// a real console (utf16_to_utf8 from the argv chdir). SD access goes through FS:USER directly (sdfs.cpp).
extern "C" void __appInit(void) {
    srvInit();
    aptInit();
    hidInit();
    fsInit();
}
extern "C" void __appExit(void) {
    fsExit();
    hidExit();
    aptExit();
    srvExit();
}

// -fstack-protector-strong (build.py): a function whose frame was overwritten reports itself and halts.
extern "C" {
unsigned long __stack_chk_guard = 0x5ac4f00du;
__attribute__((noreturn)) void __stack_chk_fail(void) {
    void* ra = __builtin_return_address(0);
    u32 kid = 0; svcGetThreadId(&kid, CUR_THREAD_HANDLE);
    __wrap_re4dc_log("STACK SMASH: frame of the function calling __stack_chk_fail at %p was overwritten (3DS thread %lu)\n", ra,
              (unsigned long)kid);
    {
        unsigned long sp;
        __asm__ volatile("mov %0, sp" : "=r"(sp));
        Thread t = threadGetCurrent();
        __wrap_re4dc_log("STACK SMASH: sp~%08lx thread block %p\n", sp, (void*)t);
        const unsigned long* w = (const unsigned long*)(sp & ~15ul);
        for (int r = 0; r < 96; ++r)
            __wrap_re4dc_log("  %08lx: %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx\n", (unsigned long)(w + r * 8),
                             w[r*8], w[r*8+1], w[r*8+2], w[r*8+3], w[r*8+4], w[r*8+5], w[r*8+6], w[r*8+7]);
    }
    __wrap_re4dc_halt("stack smash", 0);
    for (;;) svcSleepThread(1000000000LL);
}
}
