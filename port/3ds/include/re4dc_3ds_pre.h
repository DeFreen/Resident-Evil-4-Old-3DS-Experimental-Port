/* re4dc 3DS: pre-included in every translation unit (before the game's own prelude). */
#ifndef RE4DC_3DS_PRE_H
#define RE4DC_3DS_PRE_H
#define RE4DC_3DS 1
#ifdef __cplusplus
extern "C" {
#endif
float sqrtf(float);
static inline float re4dc_fsrra(float x) { return 1.0f / sqrtf(x); }
#ifdef __cplusplus
}
#endif
#endif
/* clang 18 lacks GCC 14's type-generic popcount (libstdc++ 16 atomic waits use it). */
#if defined(__clang__) && !__has_builtin(__builtin_popcountg)
#define __builtin_popcountg(x) __builtin_popcountll((unsigned long long)(x))
#endif
/* KOS's assert.h extension (newlib's has no assert_msg). */
#ifndef assert_msg
#define assert_msg(e, m) ((void)0)
#endif
/* GameCube (and Dreamcast) data pointers have bit 31 set (0x80000000+ / 0x8c000000+); the recovered code tells a
   relocated pointer from a file offset by that sign ((s32) p < 0). On the 3DS the heap and linear memory are at
   0x08000000-0x3fffffff: RE4_S32 / RE4_U32 give a pointer there the sign a console address would have. Integers
   convert exactly as the casts they replace. */
#ifdef __cplusplus
template <class T> static inline long re4_ptr_bits(T v) { return 0; }
template <class T> static inline signed long RE4_S32(T v) {
    if constexpr (__is_pointer(T)) {
        const unsigned long a = (unsigned long)(const void*)v;
        return a >= 0x08000000ul ? (signed long)(a | 0x80000000ul) : (signed long)a;
    } else {
        return (signed long)v;
    }
}
template <class T> static inline unsigned long RE4_U32(T v) {
    if constexpr (__is_pointer(T)) {
        const unsigned long a = (unsigned long)(const void*)v;
        return a >= 0x08000000ul ? (a | 0x80000000ul) : a;
    } else {
        return (unsigned long)v;
    }
}
#endif
/* PS1-style ordering tables (libgpu AddPrim/ClearOTagR): a link word with bit 31 set is a primitive, clear an
   ordering-table entry; console addresses carry bit 31 themselves. 3DS addresses are below 0x40000000, so a
   primitive link gets bit 31 added (RE4_OTTAG) and every link is decoded by clearing it (RE4_OTPTR). */
#define RE4_OTTAG(p) ((unsigned long)(p) | 0x80000000ul)
#define RE4_OTPTR(v) ((unsigned long)(v) & 0x7ffffffful)
/* Dreamcast main-RAM window (P1 0x8c000000..0x8cffffff) used by the platform pointer checks -> 3DS memory. */
#define RE4_RAM_LO 0x00100000u
#define RE4_RAM_END 0x40000000u
/* RE4_REL: a word that holds either a file offset or (once relocated) an address, typed as an integer or a pointer:
   an address in the 3DS heap / linear memory gets the sign a console address would have. */
#ifdef __cplusplus
template <class T> static inline signed long RE4_REL(T v) {
    unsigned long a;
    if constexpr (__is_pointer(T)) a = (unsigned long)(const void*)v; else a = (unsigned long)v;
    return (a >= 0x08000000ul && a < 0x40000000ul) ? (signed long)(a | 0x80000000ul) : (signed long)a;
}
#endif
/* Dreamcast hardware words read by diagnostics (PVR FB registers, GD-DMA status, BIOS syscall vectors): PVR
   registers come from the emulated register file, everything else reads 0 on the 3DS. */
#ifdef __cplusplus
extern "C" volatile unsigned long re4dc_pvr_regs[];
static inline unsigned long RE4DC_HW32(unsigned long a) {
    if ((a & 0x1fffe000ul) == 0x005f8000ul) return re4dc_pvr_regs[(a & 0x1fff) >> 2];
    return 0;
}
#endif
