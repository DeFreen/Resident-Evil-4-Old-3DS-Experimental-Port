/* 3DS replacement for KOS dc/matrix.h: XMTRX in software, shared with SH4ZAM's software back-end. */
#ifndef __DC_MATRIX_H
#define __DC_MATRIX_H
#include <sys/cdefs.h>
#include <dc/vector.h>
__BEGIN_DECLS
/* 16 floats, column j = elements 4j..4j+3 (FTRV: out[i] = sum_j X[i + 4j] * v[j]). */
float* re4dc_xmtrx(void);
void mat_store(matrix_t *out);
void mat_load(const matrix_t *src);
void mat_identity(void);
void mat_apply(const matrix_t *src);
void mat_multiply(matrix_t *dst, const matrix_t *src);
void mat_transform(const vector_t *invecs, vector_t *outvecs, int veccnt, int vecskip);
void mat_transform_sq(void *input, void *output, int veccnt);
static inline void re4dc_ftrv(float* x, float* y, float* z, float* w) {
    const float* m = re4dc_xmtrx();
    float a = *x, b = *y, c = *z, d = *w;
    *x = m[0] * a + m[4] * b + m[8]  * c + m[12] * d;
    *y = m[1] * a + m[5] * b + m[9]  * c + m[13] * d;
    *z = m[2] * a + m[6] * b + m[10] * c + m[14] * d;
    *w = m[3] * a + m[7] * b + m[11] * c + m[15] * d;
}
#define mat_trans_single(x, y, z) { float __w = 1.0f; re4dc_ftrv(&(x), &(y), &(z), &__w); \
    float __i = 1.0f / __w; (x) *= __i; (y) *= __i; (z) = __i; }
#define mat_trans_single4(x, y, z, w) { re4dc_ftrv(&(x), &(y), &(z), &(w)); \
    float __i = 1.0f / (w); (x) *= __i; (y) *= __i; (z) *= __i; (w) = __i; }
#define mat_trans_single3(x, y, z) { float __w = 1.0f; re4dc_ftrv(&(x), &(y), &(z), &__w); \
    float __i = 1.0f / __w; (x) *= __i; (y) *= __i; (z) *= __i; }
#define mat_trans_nodiv(x, y, z, w) { re4dc_ftrv(&(x), &(y), &(z), &(w)); }
#define mat_trans_single3_nodiv(x, y, z) { float __w = 1.0f; re4dc_ftrv(&(x), &(y), &(z), &__w); }
#define mat_trans_single3_nomod(x, y, z, x2, y2, z2) { float __x = (x), __y = (y), __z = (z), __w = 1.0f; \
    re4dc_ftrv(&__x, &__y, &__z, &__w); float __i = 1.0f / __w; (x2) = __x * __i; (y2) = __y * __i; (z2) = __z * __i; }
#define mat_trans_single3_nodiv_nomod(x, y, z, x2, y2, z2) { float __x = (x), __y = (y), __z = (z), __w = 1.0f; \
    re4dc_ftrv(&__x, &__y, &__z, &__w); (x2) = __x; (y2) = __y; (z2) = __z; }
#define mat_trans_single3_nodivw(x, y, z, w) { (w) = 1.0f; re4dc_ftrv(&(x), &(y), &(z), &(w)); }
#define mat_trans_single3_nodiv_div(x, y, z, xd, yd, zd) { float __w = 1.0f; re4dc_ftrv(&(x), &(y), &(z), &__w); \
    float __i = 1.0f / __w; (xd) = (x) * __i; (yd) = (y) * __i; (zd) = (z) * __i; }
#define mat_trans_normal3(x, y, z) { float __w = 0.0f; re4dc_ftrv(&(x), &(y), &(z), &__w); }
#define mat_trans_normal3_nomod(x, y, z, x2, y2, z2) { float __x = (x), __y = (y), __z = (z), __w = 0.0f; \
    re4dc_ftrv(&__x, &__y, &__z, &__w); (x2) = __x; (y2) = __y; (z2) = __z; }
__END_DECLS
#endif
