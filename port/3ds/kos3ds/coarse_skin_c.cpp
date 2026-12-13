// 3DS: coarse_skin_sh4.S (COARSE_SKIN_FTRV) in C. Same layouts; see the .S header for the contract.
#include "../../dreamcast/game/coarse_skin.h"

// m: 16 floats, column-major 4x4 (XMTRX). x: 3x4 row-major (Mtx), bottom row 0 0 0 1. out = m x x, 3x4 row-major.
static void mul_xmtrx_mtx(const float* m, const float* x, float out[12]) {
    for (int c = 0; c < 4; ++c) {
        const float v0 = x[0 * 4 + c], v1 = x[1 * 4 + c], v2 = x[2 * 4 + c], v3 = c == 3 ? 1.0f : 0.0f;
        for (int r = 0; r < 3; ++r)
            out[r * 4 + c] = m[r] * v0 + m[4 + r] * v1 + m[8 + r] * v2 + m[12 + r] * v3;
    }
}

extern "C" void re4dc_coarse_skin_bones(const float* inv, const CoarseBoneJob* jobs, unsigned n) {
    for (unsigned j = 0; j < n; ++j) {
        float a[12];
        mul_xmtrx_mtx(inv, jobs[j].P, a);             // A = inv x P (3x4)
        float am[16] = { a[0], a[4], a[8], 0.0f, a[1], a[5], a[9], 0.0f,
                         a[2], a[6], a[10], 0.0f, a[3], a[7], a[11], 1.0f };
        float t[12];
        mul_xmtrx_mtx(am, jobs[j].B, t);              // T = A x B
        float* o = jobs[j].T;                          // four columns of three floats
        for (int c = 0; c < 4; ++c)
            for (int r = 0; r < 3; ++r) o[c * 3 + r] = t[r * 4 + c];
    }
}

extern "C" void re4dc_coarse_skin_groups(const void* stream, unsigned groups, const float* T, float* out, unsigned) {
    const unsigned char* s = static_cast<const unsigned char*>(stream);
    const unsigned char* tb = reinterpret_cast<const unsigned char*>(T);
    unsigned char* ob = reinterpret_cast<unsigned char*>(out);
    for (unsigned g = 0; g < groups; ++g) {
        const CoarseGroupHeader* h = reinterpret_cast<const CoarseGroupHeader*>(s);
        s += sizeof(CoarseGroupHeader);
        const float* b[3];
        for (int k = 0; k < 3; ++k) b[k] = reinterpret_cast<const float*>(tb + h->offset[k]);
        const unsigned c = h->count > 3 ? 3 : h->count;
        for (unsigned i = 0; i < h->n; ++i) {
            const CoarseGroupEntry* e = reinterpret_cast<const CoarseGroupEntry*>(s);
            s += sizeof(CoarseGroupEntry);
            float* o = reinterpret_cast<float*>(ob + e->out);
            if (c == 1) {
                for (int k = 0; k < 12; ++k) o[k] = b[0][k];
            } else {
                for (int k = 0; k < 12; ++k) {
                    float v = 0.0f;
                    for (unsigned j = 0; j < c; ++j) v += e->w[j] * b[j][k];
                    o[k] = v;
                }
            }
        }
    }
}
