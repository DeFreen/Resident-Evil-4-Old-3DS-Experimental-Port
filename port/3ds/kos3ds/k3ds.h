// re4dc 3DS platform layer ("kos3ds"): the KallistiOS services the Dreamcast port calls, on libctru.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// launcher.cpp
void re4dc_3ds_fatal(const char* what) __attribute__((noreturn));
void re4dc_3ds_printf(const char* fmt, ...);        // bottom-screen console + log file
void re4dc_3ds_status(const char* fmt, ...);        // one-line status (bottom screen header)
extern uintptr_t re4dc_3ds_mem_top;                 // KOS _arch_mem_top: the top of the newlib heap

// thread.cpp
void k3ds_threads_init(void);                       // the calling thread becomes KOS's main thread
void k3ds_irq_lock_enter(void);                     // vblank dispatch: run "inside an interrupt"
void k3ds_irq_lock_leave(void);
int k3ds_irq_release_all(void);                     // a blocking wait: give up the irq lock ...
void k3ds_irq_reacquire(int depth);                 // ... and take it back
void k3ds_vblank_dispatch(void);                    // presenter: one vertical blank
uint64_t k3ds_us(void);                             // microseconds since boot

// disc.cpp
int k3ds_disc_open(void);                           // mounts the GD-ROM image (sdmc:/re4dc/disc/disc.gdi)
int k3ds_disc_read(uint32_t lba, uint32_t count, void* dst);   // 2048-byte sectors, absolute LBAs

// pvr.cpp / render.cpp
void k3ds_pvr_boot(void);
void k3ds_render_init(void);
int k3ds_render_pending(void);                      // presenter: draw the newest finished scene, 1 if drawn
extern uint8_t* re4dc_pvr_vram;                     // emulated 8 MiB texture memory (PVR_RAM_BASE)
extern volatile uint32_t re4dc_pvr_regs[0x2000 / 4];

// maple.cpp
void k3ds_input_poll(void);

#ifdef __cplusplus
}
#endif
