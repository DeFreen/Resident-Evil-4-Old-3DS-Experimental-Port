/* 3DS replacement for KOS dc/fmath_base.h: the SH4 FSCA/FSRRA/FIPR helpers in C. */
#ifndef __DC_FMATH_BASE_H
#define __DC_FMATH_BASE_H
#include <sys/cdefs.h>
#include <math.h>
#include <stdint.h>
__BEGIN_DECLS
#define F_PI 3.1415926f
/* FSCA works on a 16-bit angle (0x10000 = one turn); keep that quantization. */
static inline float re4dc_fsca_angle(int a) { return (float)(a & 0xffff) * (6.28318530718f / 65536.0f); }
#define __fsin(x)   (sinf(re4dc_fsca_angle((int)((x) * 10430.37835f))))
#define __fcos(x)   (cosf(re4dc_fsca_angle((int)((x) * 10430.37835f))))
#define __ftan(x)   (tanf(re4dc_fsca_angle((int)((x) * 10430.37835f))))
#define __fisin(x)  (sinf(re4dc_fsca_angle((int)(x))))
#define __ficos(x)  (cosf(re4dc_fsca_angle((int)(x))))
#define __fitan(x)  (tanf(re4dc_fsca_angle((int)(x))))
#define __fsincos(r, s, c)  do { float __a = re4dc_fsca_angle((int)((r) * 182.04444443f)); (s) = sinf(__a); (c) = cosf(__a); } while (0)
#define __fsincosr(r, s, c) do { float __a = re4dc_fsca_angle((int)((r) * 10430.37835f)); (s) = sinf(__a); (c) = cosf(__a); } while (0)
#define __fsqrt(x)  (sqrtf(x))
#define __frsqrt(x) (1.0f / sqrtf(x))
#define __fipr(x, y, z, w, a, b, c, d) ((x) * (a) + (y) * (b) + (z) * (c) + (w) * (d))
#define __fipr_magnitude_sqr(x, y, z, w) ((x) * (x) + (y) * (y) + (z) * (z) + (w) * (w))
__END_DECLS
#endif
