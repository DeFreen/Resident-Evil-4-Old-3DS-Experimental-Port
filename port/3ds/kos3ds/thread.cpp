// kos3ds: KOS threads, mutexes, semaphores, genwait, the "interrupts off" lock and the uptime timer on libctru.
//
// KOS is a preemptive single-CPU kernel; the 3DS kernel does not time-slice threads of equal priority, so every
// KOS wait here ends in a real sleep (svcSleepThread) and thd_pass() sleeps briefly instead of yielding: a busy
// thread can never starve the others forever.
#include <3ds.h>
#include <kos/thread.h>
#include <kos/mutex.h>
#include <kos/sem.h>
#include <kos/genwait.h>
#include <arch/irq.h>
#include <arch/timer.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "k3ds.h"

extern "C" void re4dc_log(const char* fmt, ...);

namespace {
// ----------------------------------------------------------------------------------------------- uptime
uint64_t g_tick0;

// ----------------------------------------------------------------------------------------------- irq lock
RecursiveLock g_irq = { 1, 0, 0 };   // unlocked: static constructors take it before main
__thread int t_irq_depth;           // levels of irq_disable() this thread holds
__thread int t_inside_int;          // inside a vblank / timer callback

// ----------------------------------------------------------------------------------------------- threads
constexpr int kMaxThreads = 32;
struct Slot { kthread_t k; Thread t; void* (*routine)(void*); void* param; bool used, detached, done; volatile bool killed; LightEvent gate; uint32_t* canary; size_t stack; bool overflow_logged; uintptr_t stk_lo, stk_hi; uint32_t* guard[2]; bool guard_logged; };
Slot g_slots[kMaxThreads];
LightLock g_slots_lock = 1;           // unlocked: usable from static constructors, before main
kthread_t g_main_k;                 // the game's main thread (the 3DS thread that runs main)
LightEvent g_main_gate;
__thread kthread_t* t_self;
__thread uintptr_t t_stk_lo, t_stk_hi;   // this thread's stack (SP check, build.py RE4DC_SPCHECK)
tid_t g_next_tid = 2;

// KOS priority (lower = more urgent, PRIO_DEFAULT 10) -> 3DS (0x18 .. 0x3F, lower = more urgent).
// The game thread runs at 0x30; KOS threads above the default keep ahead of it by one step per level up to 4.
s32 to3ds(prio_t p) {
    int d = int(p) - int(PRIO_DEFAULT);
    if (d < -4) d = -4;
    if (d > 8) d = 8;
    return 0x30 + d;
}

LightEvent* gate_of(kthread_t* k);
void wait_gate(kthread_t* k);

// CPU exceptions (data / prefetch abort, undefined instruction): log the registers, then park the thread. The
// emulator otherwise stops the whole system silently on a guest fault.
extern "C" void k3ds_log_flush(void);
extern "C" void k3ds_con_fault(unsigned pc, unsigned lr, unsigned far, int type);
extern "C" void k3ds_install_exc(void);
alignas(8) uint8_t g_exc_stack[0x4000];
volatile int g_exc_busy;
void exc_handler(ERRF_ExceptionInfo* e, CpuRegisters* r) {
    if (__atomic_exchange_n(&g_exc_busy, 1, __ATOMIC_ACQUIRE)) for (;;) svcSleepThread(1000000000LL);
    re4dc_log("EXCEPTION type %d in tid %d pc %08lx lr %08lx sp %08lx far %08lx fsr %08lx cpsr %08lx\n", int(e->type),
              t_self ? int(t_self->tid) : -1, (unsigned long)r->pc, (unsigned long)r->lr, (unsigned long)r->sp,
              (unsigned long)e->far, (unsigned long)e->fsr, (unsigned long)r->cpsr);
    re4dc_log("EXCEPTION r0-r6 %08lx %08lx %08lx %08lx %08lx %08lx %08lx\n", (unsigned long)r->r[0], (unsigned long)r->r[1],
              (unsigned long)r->r[2], (unsigned long)r->r[3], (unsigned long)r->r[4], (unsigned long)r->r[5], (unsigned long)r->r[6]);
    re4dc_log("EXCEPTION r7-r12 %08lx %08lx %08lx %08lx %08lx %08lx\n", (unsigned long)r->r[7], (unsigned long)r->r[8],
              (unsigned long)r->r[9], (unsigned long)r->r[10], (unsigned long)r->r[11], (unsigned long)r->r[12]);
    const uint32_t* sp = reinterpret_cast<const uint32_t*>(r->sp & ~3u);
    if (r->sp >= 0x08000000u && r->sp < 0x10000000u)
        for (int i = 0; i < 32; i += 8)
            re4dc_log("EXCEPTION stack+%02x %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx\n", i * 4,
                      (unsigned long)sp[i], (unsigned long)sp[i + 1], (unsigned long)sp[i + 2], (unsigned long)sp[i + 3],
                      (unsigned long)sp[i + 4], (unsigned long)sp[i + 5], (unsigned long)sp[i + 6], (unsigned long)sp[i + 7]);
    k3ds_log_flush();
    k3ds_con_fault(unsigned(r->pc), unsigned(r->lr), unsigned(e->far), int(e->type));
    for (;;) svcSleepThread(1000000000LL);
}
// Installed on every thread (v80): the console froze with no Luma crash screen; a fault now shows on the bottom screen.
void install_exc() { threadOnException(exc_handler, g_exc_stack + sizeof g_exc_stack, WRITE_DATA_TO_HANDLER_STACK); }

extern "C" void k3ds_install_exc(void) { install_exc(); }

// VFP "RunFast": flush denormals to zero, default NaN. Without it the ARM11 hands every denormal / NaN operation
// to the kernel's software support code (thousands of cycles each); the game's maths, written for the SH-4 (which
// runs with denormals off), produces them all the time. Azahar's CPU emulation has no such cost, the console has.
void k3ds_runfast(void) {
    uint32_t f;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(f));
    f |= (1u << 24) | (1u << 25);        // FZ, DN
    f &= ~(0x1fu << 8) & ~(1u << 15);    // no trapped exceptions
    __asm__ volatile("vmsr fpscr, %0" :: "r"(f));
}
void entry(void* arg) {
    k3ds_runfast();
    install_exc();
    Slot* s = static_cast<Slot*>(arg);
    t_self = &s->k;
    {   // stack canary 2 KiB above the bottom of this thread's stack (checked from the vblank thread)
        uintptr_t sp;
        __asm__ volatile("mov %0, sp" : "=r"(sp));
        uint32_t* c = reinterpret_cast<uint32_t*>((sp - s->stack + 2048) & ~uintptr_t(15));
        for (int i = 0; i < 64; ++i) c[i] = 0x5AC4D00Du ^ uint32_t(i);
        s->canary = c;
        t_stk_lo = sp - s->stack + 256;
        t_stk_hi = (uintptr_t)&t_irq_depth;
        s->stk_lo = sp - s->stack;
        s->stk_hi = t_stk_hi + 64;
        u32 kid = 0;
        svcGetThreadId(&kid, CUR_THREAD_HANDLE);
        re4dc_log("kos3ds: thread %d '%s' stack %08lx-%08lx (%u KiB) 3DS thread id %lu block %p tls t_self@%p "
                  "t_irq_depth@%p\n", int(s->k.tid), s->k.label, (unsigned long)(sp - s->stack), (unsigned long)sp,
                  unsigned(s->stack >> 10), (unsigned long)kid, (void*)s->t, (void*)&t_self, (void*)&t_irq_depth);
    }
    // KOS park semantics: a thread put in STATE_WAIT (os.cpp parkOther, "created suspended") before it first ran
    // does not start until thd_add_to_runnable. The creator holds the irq lock across create + park.
    k3ds_irq_reacquire(1);
    wait_gate(&s->k);
    k3ds_irq_release_all();
    s->k.rv = s->routine(s->param);
    s->done = true;
    s->k.state = STATE_FINISHED;
}

// Hang diagnostics: where each thread last went to sleep (the game-side caller of the wait).
volatile uintptr_t g_wait_ra[64];
volatile uint32_t g_wait_cnt[64];   // waits entered per thread: a RUNNING thread whose count stands still is spinning
// Run time per thread (v85 profiling): from the return of a wait to the next wait, wall clock.
extern "C" uint64_t k3ds_us(void);
volatile uint32_t g_run_us[64];
volatile uint64_t g_resume_us[64];
static inline void acct_wait(void) {
    if (!t_self) return;
    const unsigned t = unsigned(t_self->tid) & 63;
    const uint64_t r = g_resume_us[t];
    if (r) { g_run_us[t] += uint32_t(k3ds_us() - r); g_resume_us[t] = 0; }
}
static inline void acct_resume(void) { if (t_self) g_resume_us[unsigned(t_self->tid) & 63] = k3ds_us(); }
#define release_for_wait() (t_self ? (void)(acct_wait(), g_wait_ra[unsigned(t_self->tid) & 63] = uintptr_t(__builtin_return_address(0)), ++g_wait_cnt[unsigned(t_self->tid) & 63]) : (void)0, k3ds_irq_release_all())
}  // namespace

namespace {
Slot* slot_of(kthread_t* k) {
    for (auto& x : g_slots)
        if (&x.k == k) return &x;
    return nullptr;
}
void die_if_killed(void) {
    if (!t_self || t_self == &g_main_k) return;
    Slot* s = slot_of(t_self);
    if (!s || !s->killed) return;
    while (t_irq_depth > 0) { --t_irq_depth; RecursiveLock_Unlock(&g_irq); }
    re4dc_log("kos3ds: thread %d ended after thd_destroy\n", int(s->k.tid));
    s->done = true;
    threadExit(0);
}
LightEvent* gate_of(kthread_t* k) {
    if (k == &g_main_k) return &g_main_gate;
    Slot* s = slot_of(k);
    return s ? &s->gate : nullptr;
}
// Caller holds the irq lock; returns with it held and k no longer in STATE_WAIT (now RUNNING).
void wait_gate(kthread_t* k) {
    LightEvent* ev = gate_of(k);
    while (k->state == STATE_WAIT) {
        const int d = release_for_wait();
        if (ev) LightEvent_WaitTimeout(ev, 2000000LL);   // 2 ms re-check: never hang on a lost signal
        else svcSleepThread(100000);
        k3ds_irq_reacquire(d);
    }
    if (k->state == STATE_READY) k->state = STATE_RUNNING;
    die_if_killed();
}
}  // namespace

extern "C" {

// -------------------------------------------------------------------------------------------- uptime
uint64_t k3ds_us(void) {
    const uint64_t t = svcGetSystemTick() - g_tick0;
    return t * 1000000ULL / SYSCLOCK_ARM11;
}
timer_val_t __dreamcast_get_ticks(void) {
    const uint64_t t = svcGetSystemTick() - g_tick0;
    const uint64_t ns = t * 1000000000ULL / SYSCLOCK_ARM11;
    timer_val_t v;
    v.secs = uint32_t(ns / 1000000000ULL);
    v.ticks = uint32_t((ns % 1000000000ULL) / 80U);   // TMU2: 80 ns per tick
    return v;
}

// -------------------------------------------------------------------------------------------- irq
int re4dc_inside_int(void) { return t_inside_int; }
volatile uintptr_t g_irq_ra; volatile int g_irq_tid;   // hang diagnostics: who took the irq lock last, from where
// "Interrupts off" on the Dreamcast also means "not preempted". Here the lock's holder could lose the CPU to any
// busier thread while the audio driver, the vblank handler and the game all queue behind the lock (the console
// showed the audio driver waiting 9.5 s for one step). The holder runs at kIrqPrio until it lets go.
constexpr s32 kIrqPrio = 0x1a;
__thread s32 t_irq_saved_prio;
// No lock against the time-slice thread: it leaves priorities above 0x30 alone, so at worst it requeues a thread
// just before its boost and the boost is lost for that one hold. (A lock here deadlocked the console at the title.)
// Off: every irq_disable / restore pair cost three priority syscalls, thousands of times a frame (the room start no
// longer got through on the console). kIrqBoost = true brings it back.
constexpr bool kIrqBoost = false;
static inline void irq_boost() {
    if (!kIrqBoost) return;
    s32 p = 0;
    svcGetThreadPriority(&p, CUR_THREAD_HANDLE);
    t_irq_saved_prio = p;
    if (p > kIrqPrio) svcSetThreadPriority(CUR_THREAD_HANDLE, kIrqPrio);
}
static inline void irq_unboost() {
    if (!kIrqBoost) return;
    const s32 p = t_irq_saved_prio;
    if (p > kIrqPrio) svcSetThreadPriority(CUR_THREAD_HANDLE, p);
}
irq_mask_t re4dc_irq_disable(void) {
    RecursiveLock_Lock(&g_irq);
    if (!t_irq_depth) irq_boost();
    if (!t_irq_depth) { g_irq_ra = uintptr_t(__builtin_return_address(0)); g_irq_tid = t_self ? t_self->tid : -1; }
    return irq_mask_t(t_irq_depth++ ? 0xf0 : 0);
}
void re4dc_irq_restore(irq_mask_t) {
    if (t_irq_depth > 0) { const bool last = !--t_irq_depth; RecursiveLock_Unlock(&g_irq); if (last) irq_unboost(); }
}
void re4dc_irq_enable(void) {
    const bool held = t_irq_depth > 0;
    while (t_irq_depth > 0) { --t_irq_depth; RecursiveLock_Unlock(&g_irq); }
    if (held) irq_unboost();
}
int k3ds_irq_release_all(void) {
    const int d = t_irq_depth;
    re4dc_irq_enable();
    return d;
}
void k3ds_irq_reacquire(int depth) {
    while (t_irq_depth < depth) { RecursiveLock_Lock(&g_irq); if (!t_irq_depth) irq_boost(); ++t_irq_depth; }
    acct_resume();
    die_if_killed();
}
void k3ds_irq_lock_enter(void) {
    RecursiveLock_Lock(&g_irq);
    if (!t_irq_depth) { g_irq_ra = uintptr_t(__builtin_return_address(0)); g_irq_tid = -2; }
    ++t_irq_depth; t_inside_int = 1;
}
void k3ds_irq_lock_leave(void) { t_inside_int = 0; --t_irq_depth; RecursiveLock_Unlock(&g_irq); }

irq_context_t* arch_irq_get_context(void) {
    static irq_context_t ctx;
    return &ctx;
}
int arch_irq_set_handler(irq_t, irq_hdl_t, void*) { return 0; }

// -------------------------------------------------------------------------------------------- time slices
// KOS preempts threads of equal priority every few milliseconds; the 3DS kernel never does, so a game task that
// computes (or spins on a flag) without sleeping keeps every other task of its priority off the CPU for good. On the
// console the room start stopped for ever that way. Every 4 ms this thread sets each KOS thread's priority to the
// value it already has (through one step lower): it goes back in at the end of its priority's queue, so the next
// one in line runs.
// The starting point turns each tick, so no thread is always first.
namespace {
void slice_thread(void*) {
    unsigned turn = 0;
    for (;;) {
        svcSleepThread(4000000LL);
        ++turn;
        for (int k = 0; k < kMaxThreads; ++k) {
            Slot& x = g_slots[(turn + unsigned(k)) % unsigned(kMaxThreads)];
            if (!x.used || x.done || !x.t) continue;
            const Handle h = threadGetHandle(x.t);
            s32 p = 0;
            if (R_FAILED(svcGetThreadPriority(&p, h)) || p < 0x30 || p >= 0x3f) continue;
            svcSetThreadPriority(h, p + 1);   // out of its queue (this thread runs above both meanwhile)...
            svcSetThreadPriority(h, p);       // ...and back in at the end
        }
    }
}
}  // namespace

// -------------------------------------------------------------------------------------------- threads
void k3ds_threads_init(void) {
    k3ds_runfast();
    // The time-slice thread (v57) is off for the same reason: two priority syscalls per thread every 4 ms; the room
    // start went through on the console without it (slowly) and no longer does with it.
    if (false) threadCreate(slice_thread, nullptr, 8 * 1024, 0x18, 0, true);
    g_tick0 = svcGetSystemTick();
    memset(&g_main_k, 0, sizeof g_main_k);
    g_main_k.tid = 1;
    g_main_k.prio = PRIO_DEFAULT;
    g_main_k.real_prio = PRIO_DEFAULT;
    g_main_k.state = STATE_RUNNING;
    strcpy(g_main_k.label, "[kernel]");
    LightEvent_Init(&g_main_gate, RESET_ONESHOT);
    t_self = &g_main_k;
}

void k3ds_set_runfast(void) { k3ds_runfast(); }
kthread_t* thd_current_3ds(void) { return t_self ? t_self : &g_main_k; }

kthread_t* thd_create_ex(const kthread_attr_t* __restrict attr, void* (*routine)(void*), void* param) {
    LightLock_Lock(&g_slots_lock);
    Slot* s = nullptr;
    for (auto& x : g_slots)
        if (!x.used) { s = &x; break; }
        else if (x.done && x.detached && x.t) { threadJoin(x.t, U64_MAX); threadFree(x.t); x.t = nullptr; x.used = false; s = &x; break; }
    if (!s) { LightLock_Unlock(&g_slots_lock); re4dc_log("kos3ds: thd_create_ex: no thread slot\n"); return nullptr; }
    memset(&s->k, 0, sizeof s->k);
    s->used = true; s->done = false; s->killed = false;
    s->detached = attr && attr->create_detached;
    s->routine = routine; s->param = param;
    s->k.tid = g_next_tid++;
    s->k.prio = attr && attr->prio ? attr->prio : PRIO_DEFAULT;
    s->k.real_prio = s->k.prio;
    s->k.state = STATE_READY;
    LightEvent_Init(&s->gate, RESET_ONESHOT);
    s->k.stack_size = attr && attr->stack_size ? attr->stack_size : 64 * 1024;
    snprintf(s->k.label, sizeof s->k.label, "%s", attr && attr->label ? attr->label : "[thread]");
    // ARM code and the native renderers use more stack than the console build's 12 KiB task stacks: 128 KiB minimum.
    size_t stack = s->k.stack_size < 128 * 1024 ? 128 * 1024 : s->k.stack_size;
    s->stack = stack;
    s->canary = nullptr;
    s->overflow_logged = false;
    // Debug: 16 KiB guard blocks allocated around the thread block (the heap hands them out in order), filled with
    // a pattern that k3ds_stack_check verifies: a write past either end of the thread's memory shows up there.
    constexpr size_t kGuard = 0;   // debug: 16 * 1024 puts guard blocks around each thread
    for (int g = 0; g < 2; ++g) if (s->guard[g]) { free(s->guard[g]); s->guard[g] = nullptr; }
    s->guard_logged = false;
    s->guard[0] = kGuard ? static_cast<uint32_t*>(malloc(kGuard)) : nullptr;
    s->t = threadCreate(entry, s, stack, to3ds(s->k.prio), 0, false);
    s->guard[1] = kGuard ? static_cast<uint32_t*>(malloc(kGuard)) : nullptr;
    for (int g = 0; g < 2; ++g)
        if (s->guard[g]) for (size_t i = 0; i < kGuard / 4; ++i) s->guard[g][i] = 0x6A7D0000u ^ uint32_t(i);

    LightLock_Unlock(&g_slots_lock);
    if (!s->t) {
        re4dc_log("kos3ds: threadCreate failed (%s, %u bytes)\n", s->k.label, unsigned(stack));
        s->used = false;
        return nullptr;
    }
    re4dc_log("kos3ds: thread %d '%s' prio %d -> 3DS 0x%lx\n", int(s->k.tid), s->k.label, int(s->k.prio),
              (unsigned long)to3ds(s->k.prio));
    return &s->k;
}
kthread_t* thd_create(bool detach, void* (*routine)(void*), void* param) {
    kthread_attr_t a = {};
    a.create_detached = detach;
    return thd_create_ex(&a, routine, param);
}


int thd_join(kthread_t* thd, void** value_ptr) {
    Slot* s = slot_of(thd);
    if (!s || !s->t) return -1;
    const int d = release_for_wait();
    threadJoin(s->t, U64_MAX);
    k3ds_irq_reacquire(d);
    if (value_ptr) *value_ptr = s->k.rv;
    LightLock_Lock(&g_slots_lock);
    threadFree(s->t); s->t = nullptr; s->used = false;
    LightLock_Unlock(&g_slots_lock);
    return 0;
}
int thd_detach(kthread_t* thd) {
    Slot* s = slot_of(thd);
    if (s) s->detached = true;
    return 0;
}
// KOS removes the thread at once. A 3DS thread cannot be stopped from outside: it is marked, never runs game code
// again past its current wait (every wait returns through k3ds_irq_reacquire / wait_gate, which end it), and its
// slot is recycled once it has exited.
int thd_destroy(kthread_t* thd) {
    Slot* s = slot_of(thd);
    if (!s || thd == t_self) return -1;
    s->killed = true;
    s->detached = true;
    re4dc_log("kos3ds: thd_destroy(%d '%s') state %d\n", int(thd->tid), thd->label, int(thd->state));
    thd->state = STATE_FINISHED;
    LightEvent_Signal(&s->gate);
    return 0;
}
// Called from the vblank thread: reports a thread whose stack reached its canary (once per thread).
void k3ds_stack_check(void) {
    for (auto& x : g_slots) {
        if (x.used && !x.guard_logged)
            for (int g = 0; g < 2; ++g) {
                uint32_t* w = x.guard[g];
                if (!w) continue;
                for (size_t i = 0; i < 16 * 1024 / 4; ++i)
                    if (w[i] != (0x6A7D0000u ^ uint32_t(i))) {
                        x.guard_logged = true;
                        re4dc_log("GUARD HIT: thread %d guard %s (%p) word %u at %p = %08lx; next %08lx %08lx %08lx %08lx "
                                  "%08lx %08lx %08lx\n", int(x.k.tid), g ? "after" : "before", (void*)w, unsigned(i),
                                  (void*)&w[i], (unsigned long)w[i], (unsigned long)w[i + 1], (unsigned long)w[i + 2],
                                  (unsigned long)w[i + 3], (unsigned long)w[i + 4], (unsigned long)w[i + 5],
                                  (unsigned long)w[i + 6], (unsigned long)w[i + 7]);
                        break;
                    }
            }
        if (!x.used || x.done || !x.canary || x.overflow_logged) continue;
        for (int i = 0; i < 64; ++i)
            if (x.canary[i] != (0x5AC4D00Du ^ uint32_t(i))) {
                x.overflow_logged = true;
                re4dc_log("kos3ds: STACK OVERFLOW thread %d '%s' (%u KiB stack)\n", int(x.k.tid), x.k.label,
                          unsigned(x.stack >> 10));
                break;
            }
    }
}
void thd_exit(void* rv) {
    if (t_self && t_self != &g_main_k) {
        Slot* s = slot_of(t_self);
        if (s) { s->k.rv = rv; s->done = true; s->k.state = STATE_FINISHED; }
    }
    k3ds_irq_release_all();
    threadExit(0);
    for (;;) {}
}
void thd_pass(void) {
    const int d = release_for_wait();
    svcSleepThread(100000);            // 0.1 ms: equal priorities are not time-sliced on the 3DS
    k3ds_irq_reacquire(d);
}
void thd_sleep(unsigned ms) {
    const int d = release_for_wait();
    svcSleepThread(int64_t(ms ? ms : 1) * 1000000LL);
    k3ds_irq_reacquire(d);
}
int thd_set_prio(kthread_t* thd, prio_t prio) {
    if (!thd) return -1;
    thd->prio = thd->real_prio = prio;
    Slot* s = slot_of(thd);
    if (s && s->t) svcSetThreadPriority(threadGetHandle(s->t), to3ds(prio));
    return 0;
}
prio_t thd_get_prio(const kthread_t* thd) { return thd ? thd->prio : PRIO_DEFAULT; }
tid_t thd_get_id(const kthread_t* thd) { return thd ? thd->tid : 0; }
kthread_t* thd_by_tid(tid_t tid) {
    if (tid == 1) return &g_main_k;
    for (auto& x : g_slots)
        if (x.used && x.k.tid == tid) return &x.k;
    return nullptr;
}
int thd_each(int (*cb)(kthread_t* thd, void* user_data), void* data) {
    if (cb(&g_main_k, data)) return 0;
    for (auto& x : g_slots)
        if (x.used && cb(&x.k, data)) break;
    return 0;
}
const char* thd_get_label(const kthread_t* thd) { return thd ? thd->label : ""; }
void thd_set_label(kthread_t* thd, const char* label) { if (thd) snprintf(thd->label, sizeof thd->label, "%s", label); }

// The scheduler internals: only the crash screen and the disc watchdog reach for them.
// os.cpp parks threads with these (KOS run queue semantics): STATE_WAIT = parked until thd_add_to_runnable.
void thd_add_to_runnable(kthread_t* k, bool) {
    if (!k) return;
    if (k->state == STATE_WAIT) k->state = STATE_READY;
    if (LightEvent* ev = gate_of(k)) LightEvent_Signal(ev);
}
int thd_remove_from_runnable(kthread_t*) { return 0; }
int thd_block_now(irq_context_t*) {
    kthread_t* self = thd_current_3ds();
    if (self->state != STATE_WAIT) { thd_pass(); return 0; }
    wait_gate(self);
    return 0;
}
void thd_schedule(bool) { thd_pass(); }
kthread_t* thd_get_current(void) { return thd_current_3ds(); }

// -------------------------------------------------------------------------------------------- mutex
int mutex_init(mutex_t* m, unsigned int mtype) { m->type = mtype; m->holder = nullptr; m->count = 0; return 0; }
int mutex_destroy(mutex_t* m) { m->type = MUTEX_TYPE_DESTROYED; return 0; }
int mutex_is_locked(const mutex_t* m) { return m->count != 0; }

static bool try_take(mutex_t* m, kthread_t* self) {
    kthread_t* expected = nullptr;
    if (__atomic_compare_exchange_n(&m->holder, &expected, self, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        m->count = 1;
        return true;
    }
    if (expected == self && m->type == MUTEX_TYPE_RECURSIVE) { ++m->count; return true; }
    return false;
}
int mutex_trylock(mutex_t* m) {
    if (try_take(m, thd_current_3ds())) return 0;
    errno = EAGAIN;
    return -1;
}
int mutex_lock_timed(mutex_t* m, unsigned int timeout) {
    kthread_t* self = thd_current_3ds();
    if (try_take(m, self)) return 0;
    if (m->holder == self && m->type == MUTEX_TYPE_ERRORCHECK) { errno = EDEADLK; return -1; }
    const uint64_t end = timeout ? k3ds_us() + uint64_t(timeout) * 1000ULL : ~0ULL;
    const int d = release_for_wait();
    int rv = 0;
    while (!try_take(m, self)) {
        if (k3ds_us() >= end) { errno = ETIMEDOUT; rv = -1; break; }
        svcSleepThread(50000);
    }
    k3ds_irq_reacquire(d);
    return rv;
}
int mutex_lock_irqsafe(mutex_t* m) { return mutex_lock_timed(m, 0); }
int mutex_unlock(mutex_t* m) {
    if (m->count > 1) { --m->count; return 0; }
    m->count = 0;
    __atomic_store_n(&m->holder, (kthread_t*)nullptr, __ATOMIC_RELEASE);
    return 0;
}
int mutex_unlock_as_thread(mutex_t* m, kthread_t*) { return mutex_unlock(m); }

// -------------------------------------------------------------------------------------------- semaphores
int sem_init(semaphore_t* sm, int count) { sm->initialized = 1; sm->count = count; return 0; }
int sem_destroy(semaphore_t* sm) { sm->initialized = 0; return 0; }
int sem_count(const semaphore_t* sm) { return sm->count; }
int sem_trywait(semaphore_t* sm) {
    int c = __atomic_load_n(&sm->count, __ATOMIC_ACQUIRE);
    while (c > 0)
        if (__atomic_compare_exchange_n(&sm->count, &c, c - 1, false, __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE)) return 0;
    errno = EAGAIN;
    return -1;
}
int sem_wait_timed(semaphore_t* sm, unsigned int timeout) {
    if (sem_trywait(sm) == 0) return 0;
    const uint64_t end = timeout ? k3ds_us() + uint64_t(timeout) * 1000ULL : ~0ULL;
    const int d = release_for_wait();
    int rv = 0;
    while (sem_trywait(sm) != 0) {
        if (k3ds_us() >= end) { errno = ETIMEDOUT; rv = -1; break; }
        svcSleepThread(50000);
    }
    k3ds_irq_reacquire(d);
    return rv;
}
int sem_wait_irqsafe(semaphore_t* sm) { return sem_trywait(sm) == 0 ? 0 : sem_wait_timed(sm, 0); }
int sem_signal(semaphore_t* sm) { __atomic_add_fetch(&sm->count, 1, __ATOMIC_RELEASE); return 0; }

// -------------------------------------------------------------------------------------------- genwait
// Sleep on an address until woken: a generation counter per hash bucket, polled.
static volatile uint32_t g_gen[64];
static inline unsigned bucket(const void* o) { return (uintptr_t(o) >> 3) & 63U; }
int genwait_wait(void* obj, const char* msg, unsigned int timeout) {
    if (t_self) { t_self->wait_obj = obj; t_self->wait_msg = msg; }
    const unsigned b = bucket(obj);
    const uint32_t g = g_gen[b];
    const uint64_t end = timeout ? k3ds_us() + uint64_t(timeout) * 1000ULL : ~0ULL;
    const int d = release_for_wait();
    int rv = 0;
    while (g_gen[b] == g) {
        if (k3ds_us() >= end) { errno = EAGAIN; rv = -1; break; }
        svcSleepThread(50000);
    }
    k3ds_irq_reacquire(d);
    if (t_self) { t_self->wait_obj = nullptr; t_self->wait_msg = nullptr; }
    return rv;
}
// Hang report: every live thread's state and last wait.
void k3ds_thread_report(void) {
    re4dc_log("HANG threads (state, last wait caller, genwait); irq lock last taken by tid %d from %08lx (held %s)\n",
              g_irq_tid, (unsigned long)g_irq_ra, g_irq.counter ? "yes" : "no");
    const unsigned mt = unsigned(g_main_k.tid) & 63;
    re4dc_log("HANG  main tid %d state %d ra %08lx\n", int(g_main_k.tid), int(g_main_k.state), (unsigned long)g_wait_ra[mt]);
    for (auto& x : g_slots) {
        if (!x.used || x.done) continue;
        const unsigned t = unsigned(x.k.tid) & 63;
        re4dc_log("HANG  tid %d '%s' state %d ra %08lx wait %p %s\n", int(x.k.tid), x.k.label, int(x.k.state),
                  (unsigned long)g_wait_ra[t], x.k.wait_obj, x.k.wait_msg ? x.k.wait_msg : "");
    }
}
// The same table as text, for the watchdog's own file (no log lock: a starved holder cannot stop it).
extern "C" unsigned k3ds_mix_busy_ms(void);
extern "C" volatile unsigned k3ds_audio_stage;
int k3ds_thread_table(char* b, int cap) {
    int n = snprintf(b, size_t(cap), "irq lock: tid %d from %08lx held %s; mixer inside mix() for %u ms; audio stage %x\n", g_irq_tid,
                     (unsigned long)g_irq_ra, g_irq.counter ? "yes" : "no", k3ds_mix_busy_ms(), k3ds_audio_stage);
    auto line = [&](int tid, const char* label, int state, s32 prio) {
        if (n >= cap - 1) return;
        const unsigned t = unsigned(tid) & 63;
        const unsigned run = g_run_us[t] / 1000u; g_run_us[t] = 0;
        n += snprintf(b + n, size_t(cap - n), " tid %2d %-14.14s st %d pr %02lx waits %8lu ra %08lx run %5u ms\n", tid, label, state,
                      (unsigned long)prio, (unsigned long)g_wait_cnt[t], (unsigned long)g_wait_ra[t], run);
    };
    s32 mp = 0;
    svcGetThreadPriority(&mp, CUR_THREAD_HANDLE);
    line(int(g_main_k.tid), "[main]", int(g_main_k.state), -1);
    for (auto& x : g_slots) {
        if (!x.used || x.done || !x.t) continue;
        s32 p = -1;
        svcGetThreadPriority(&p, threadGetHandle(x.t));
        line(int(x.k.tid), x.k.label, int(x.k.state), p);
    }
    (void)mp;
    return n < cap ? n : cap - 1;
}
int genwait_wake_cnt(const void* obj, int, int) { __atomic_add_fetch(&g_gen[bucket(obj)], 1, __ATOMIC_RELEASE); return 1; }
void genwait_wake_all(const void* obj) { __atomic_add_fetch(&g_gen[bucket(obj)], 1, __ATOMIC_RELEASE); }
void genwait_wake_one(const void* obj) { __atomic_add_fetch(&g_gen[bucket(obj)], 1, __ATOMIC_RELEASE); }
int genwait_wake_thd(const void* obj, kthread_t*, int) { genwait_wake_all(obj); return 0; }

}  // extern "C"

// -finstrument-functions (build.py RE4DC_SPCHECK=1, game code only): the first function entered with the stack
// pointer outside its thread's stack is logged with its caller.
extern "C" {
static __thread bool t_in_hook;
// Profiling build (build.py RE4DC_SPCHECK=1: the game code calls this on every function entry): the main thread's
// most recent function and its call site, sampled by the watchdog (launcher.cpp) into watch.txt.
volatile void* k3ds_main_fn;
volatile void* k3ds_main_site;
// v86 profile: a shadow call stack per thread; the function running now (any game thread: one runs at a time on the
// application core) and its caller are published for the watchdog's 25 ms samples.
static __thread void* t_pstk[192];
static __thread int t_pdep;
__attribute__((no_instrument_function)) void __cyg_profile_func_enter(void* fn, void* site) {
    const int d = t_pdep++;
    if (d < 192) t_pstk[d] = fn;
    k3ds_main_fn = fn;
    k3ds_main_site = d > 0 && d <= 192 ? t_pstk[d - 1] : site;
}
__attribute__((no_instrument_function)) void __cyg_profile_func_exit(void*, void*) {
    const int d = --t_pdep;
    if (d >= 1 && d <= 192) { k3ds_main_fn = t_pstk[d - 1]; k3ds_main_site = d >= 2 ? t_pstk[d - 2] : nullptr; }
}
}

