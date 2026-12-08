/**
 * NV2A register combiners, evaluated per pixel for the software rasteriser.
 *
 * Every pixel the NV2A writes goes through its register combiners: up to
 * eight general stages and a final stage that mix the vertex colours, the
 * four texture results, two constants per stage and fog. D3D's fixed-function
 * texture stages compile to them too, so a title never draws without them.
 * The executor used to stand in with "texel * diffuse" from stage 0, which is
 * right for a menu quad and wrong for anything that mixes two textures --
 * Burnout 3 composites its whole 3D scene into the frame that way.
 *
 * The encoding (ICW/OCW bit layout, input mappings, output scale/bias, mux,
 * final combiner) follows xemu's pixel-shader generator
 * (hw/xbox/nv2a/pgraph/glsl/psh.c); the comments in nv2a_combiner.c say where
 * each rule comes from. Portable C, no graphics API.
 */
#ifndef XBOXRECOMP_NV2A_COMBINER_H
#define XBOXRECOMP_NV2A_COMBINER_H

#include <stdint.h>
#include <string.h>

typedef struct {
    uint32_t color_icw[8], alpha_icw[8];    /* SET_COMBINER_COLOR/ALPHA_ICW */
    uint32_t color_ocw[8], alpha_ocw[8];    /* SET_COMBINER_COLOR/ALPHA_OCW */
    uint32_t factor0[8], factor1[8];        /* SET_COMBINER_FACTOR0/1 (ARGB) */
    uint32_t final0, final1;                /* SET_COMBINER_SPECULAR_FOG_CW0/1 */
    uint32_t final_c0, final_c1;            /* SET_SPECULAR_FOG_FACTOR */
    uint32_t control;                       /* SET_COMBINER_CONTROL */
    uint32_t stage_program;                 /* SET_SHADER_STAGE_PROGRAM */
} Nv2aCombiner;

enum {
    NV2A_RC_R_ZERO = 0, NV2A_RC_R_C0 = 1, NV2A_RC_R_C1 = 2, NV2A_RC_R_FOG = 3,
    NV2A_RC_R_V0 = 4, NV2A_RC_R_V1 = 5, NV2A_RC_R_T0 = 8,
    NV2A_RC_R_R0 = 12, NV2A_RC_R_R1 = 13, NV2A_RC_R_SUM = 14, NV2A_RC_R_EF = 15
};

enum {
    NV2A_RC_FAST_GENERIC = 0,
    NV2A_RC_FAST_MOD_COPY = 1,
    NV2A_RC_FAST_WHACKED_4STAGE = 2
};

typedef struct {
    Nv2aCombiner rc;
    float c0[8][4], c1[8][4];
    float fc0[4], fc1[4];
    uint8_t active_stages[8];
    uint8_t n_active;
    uint8_t need_v0, need_v1, need_fog;
    uint8_t need_t_mask;
    uint8_t fast_kind;
    uint8_t mux_tex;
    uint8_t simple_final;
} Nv2aRcPrepared;

static inline void nv2a_rc_unpack_fast(uint32_t c, float o[4])
{
    const float k = 1.0f / 255.0f;
    o[0] = (float)((c >> 16) & 0xFF) * k;
    o[1] = (float)((c >>  8) & 0xFF) * k;
    o[2] = (float)( c        & 0xFF) * k;
    o[3] = (float)( c >> 24        ) * k;
}

static inline float nv2a_rc_clampf(float x, float lo, float hi)
{
    return x < lo ? lo : (x > hi ? hi : x);
}

static inline float nv2a_rc_map_in(float x, uint32_t byte)
{
    float p = x < 0.0f ? 0.0f : x;
    switch ((byte >> 5) & 7) {
    case 0:  return p;                               /* unsigned identity */
    case 1:  return 1.0f - nv2a_rc_clampf(x, 0.0f, 1.0f); /* unsigned invert */
    case 2:  return 2.0f * p - 1.0f;                 /* expand normal     */
    case 3:  return -2.0f * p + 1.0f;                /* expand negate     */
    case 4:  return p - 0.5f;                        /* half-bias normal  */
    case 5:  return -p + 0.5f;                       /* half-bias negate  */
    case 6:  return x;                               /* signed identity   */
    default: return -x;                              /* signed negate     */
    }
}

static inline float nv2a_rc_map_out(float x, uint32_t mapping)
{
    switch (mapping) {
    case 0x08: return x - 0.5f;
    case 0x10: return x * 2.0f;
    case 0x18: return (x - 0.5f) * 2.0f;
    case 0x20: return x * 4.0f;
    case 0x30: return x * 0.5f;
    default:   return x;
    }
}

static inline void nv2a_rc_read_rgb(float R[16][4], uint32_t byte, float v[3])
{
    const float *r = R[byte & 0xF];
    int i;
    for (i = 0; i < 3; i++)
        v[i] = nv2a_rc_map_in((byte & 0x10) ? r[3] : r[i], byte);
}

static inline float nv2a_rc_read_alpha(float R[16][4], uint32_t byte)
{
    const float *r = R[byte & 0xF];
    return nv2a_rc_map_in((byte & 0x10) ? r[3] : r[2], byte);
}

static inline int nv2a_rc_is_mod_copy(const Nv2aCombiner *rc)
{
    return rc->control == 1 && (rc->stage_program & 0x1F) == 1 &&
        ((rc->color_icw[0] == 0x04080000u || rc->color_icw[0] == 0x08040000u)
         || (rc->color_icw[0] == 0x08200000u)) &&
        (rc->alpha_icw[0] == 0x14180000u || rc->alpha_icw[0] == 0x18140000u
         || rc->alpha_icw[0] == 0x14200000u || rc->alpha_icw[0] == 0x00002014u) &&
        rc->color_ocw[0] == 0x00000C00u &&
        rc->alpha_ocw[0] == 0x00000C00u &&
        rc->final1 == 0x00001C80u &&
        (rc->final0 == 0x130C0300u || rc->final0 == 0x0000000Cu);
}

static inline void nv2a_rc_eval_mod_copy(const Nv2aCombiner *rc,
                                         const float v0[4], const float fog[4],
                                         const float t[4][4], float out[4])
{
    float r0[4];
    int copy_rgb = rc->color_icw[0] == 0x08200000u;
    int copy_alp = rc->alpha_icw[0] == 0x14200000u || rc->alpha_icw[0] == 0x00002014u;
    int i;
    for (i = 0; i < 3; i++) {
        float av = t[0][i];
        float bv = copy_rgb ? 1.0f : v0[i];
        float a = av < 0.0f ? 0.0f : av;
        float b = bv < 0.0f ? 0.0f : bv;
        r0[i] = nv2a_rc_clampf(a * b, -1.0f, 1.0f);
    }
    {
        float av = v0[3];
        float bv = copy_alp ? 1.0f : t[0][3];
        float a = av < 0.0f ? 0.0f : av;
        float b = bv < 0.0f ? 0.0f : bv;
        r0[3] = nv2a_rc_clampf(a * b, -1.0f, 1.0f);
    }
    if (rc->final0 == 0x130C0300u) {
        float a = fog[3] < 0.0f ? 0.0f : fog[3];
        for (i = 0; i < 3; i++) {
            float b = r0[i] < 0.0f ? 0.0f : r0[i];
            float c = fog[i] < 0.0f ? 0.0f : fog[i];
            out[i] = nv2a_rc_clampf(c * (1.0f - a) + b * a, 0.0f, 1.0f);
        }
    } else {
        for (i = 0; i < 3; i++)
            out[i] = nv2a_rc_clampf(r0[i], 0.0f, 1.0f);
    }
    out[3] = nv2a_rc_clampf(r0[3], 0.0f, 1.0f);
}

static inline void nv2a_rc_eval_prepared(const Nv2aRcPrepared *p,
                                         const float v0[4], const float v1[4],
                                         const float fog[4], const float t[4][4],
                                         float out[4])
{
    const Nv2aCombiner *rc = &p->rc;
    float R[16][4];
    uint32_t flags = rc->control >> 8;
    int i, idx;

    if (p->fast_kind == NV2A_RC_FAST_MOD_COPY) {
        nv2a_rc_eval_mod_copy(rc, v0, fog, t, out);
        return;
    }
    if (p->fast_kind == NV2A_RC_FAST_WHACKED_4STAGE) {
        float r0a = nv2a_rc_clampf(t[p->mux_tex][3], 0.0f, 1.0f);
        const float *mc = (r0a >= 0.5f) ? p->c0[1] : p->c1[1];
        for (i = 0; i < 3; i++) {
            float r1 = nv2a_rc_clampf(t[0][i] * mc[i], -1.0f, 1.0f);
            out[i] = nv2a_rc_clampf(v0[i] * r1, 0.0f, 1.0f);
        }
        out[3] = r0a;
        return;
    }

    for (i = 0; i < 4; i++) {
        R[0][i] = R[NV2A_RC_R_R0][i] = R[NV2A_RC_R_R1][i] = 0.0f;
        if (!p->simple_final)
            R[NV2A_RC_R_SUM][i] = R[NV2A_RC_R_EF][i] = 0.0f;
    }
    if (p->need_fog)
        memcpy(R[NV2A_RC_R_FOG], fog, 16);
    if (p->need_v0)
        memcpy(R[NV2A_RC_R_V0], v0, 16);
    if (p->need_v1)
        memcpy(R[NV2A_RC_R_V1], v1, 16);
    for (i = 0; i < 4; i++) {
        if (p->need_t_mask & (1u << i))
            memcpy(R[NV2A_RC_R_T0 + i], t[i], 16);
    }
    R[NV2A_RC_R_R0][3] = (rc->stage_program & 0x1F) ? t[0][3] : 1.0f;

    for (idx = 0; idx < p->n_active; idx++) {
        uint32_t s = p->active_stages[idx];
        uint32_t icw = rc->color_icw[s], ocw = rc->color_ocw[s];
        uint32_t aicw = rc->alpha_icw[s], aocw = rc->alpha_ocw[s];
        uint32_t fl = ocw >> 12, afl = aocw >> 12;
        int need_rgb = (ocw & 0x0FFF) != 0;
        int need_alp = (aocw & 0x0FFF) != 0;
        int mux_cd;

        memcpy(R[NV2A_RC_R_C0], p->c0[(flags & 0x010) ? s : 0], 16);
        memcpy(R[NV2A_RC_R_C1], p->c1[(flags & 0x100) ? s : 0], 16);
        mux_cd = (flags & 1) ? R[NV2A_RC_R_R0][3] >= 0.5f
                             : ((int)(R[NV2A_RC_R_R0][3] * 255.0f) & 1);

        if (need_rgb) {
            float A[3], B[3], C[3], D[3], ab[3], cd[3], ms[3];
            uint32_t d_ab = (ocw >> 4) & 0xF, d_cd = ocw & 0xF, d_ms = (ocw >> 8) & 0xF;
            nv2a_rc_read_rgb(R, icw >> 24, A); nv2a_rc_read_rgb(R, icw >> 16, B);
            nv2a_rc_read_rgb(R, icw >> 8, C);  nv2a_rc_read_rgb(R, icw, D);
            {
                float dab = (fl & 2) ? (A[0] * B[0] + A[1] * B[1] + A[2] * B[2]) : 0.0f;
                float dcd = (fl & 1) ? (C[0] * D[0] + C[1] * D[1] + C[2] * D[2]) : 0.0f;
                for (i = 0; i < 3; i++) {
                    float pab = (fl & 2) ? dab : A[i] * B[i];
                    float pcd = (fl & 1) ? dcd : C[i] * D[i];
                    if (d_ab) ab[i] = nv2a_rc_clampf(nv2a_rc_map_out(pab, fl & 0x38), -1.0f, 1.0f);
                    if (d_cd) cd[i] = nv2a_rc_clampf(nv2a_rc_map_out(pcd, fl & 0x38), -1.0f, 1.0f);
                    if (d_ms) {
                        float sum = (fl & 4) ? (mux_cd ? pcd : pab) : pab + pcd;
                        ms[i] = nv2a_rc_clampf(nv2a_rc_map_out(sum, fl & 0x38), -1.0f, 1.0f);
                    }
                }
            }
            if (d_ab) {
                float *d = R[d_ab];
                d[0] = ab[0]; d[1] = ab[1]; d[2] = ab[2];
                if (fl & 0x80) d[3] = ab[2];
            }
            if (d_cd) {
                float *d = R[d_cd];
                d[0] = cd[0]; d[1] = cd[1]; d[2] = cd[2];
                if (fl & 0x40) d[3] = cd[2];
            }
            if (d_ms) {
                float *d = R[d_ms];
                d[0] = ms[0]; d[1] = ms[1]; d[2] = ms[2];
            }
        }
        if (need_alp) {
            float aA = nv2a_rc_read_alpha(R, aicw >> 24), aB = nv2a_rc_read_alpha(R, aicw >> 16);
            float aC = nv2a_rc_read_alpha(R, aicw >> 8),  aD = nv2a_rc_read_alpha(R, aicw);
            float pab = aA * aB, pcd = aC * aD;
            uint32_t d_ab = (aocw >> 4) & 0xF, d_cd = aocw & 0xF, d_ms = (aocw >> 8) & 0xF;
            float aab = d_ab ? nv2a_rc_clampf(nv2a_rc_map_out(pab, afl & 0x38), -1.0f, 1.0f) : 0.0f;
            float acd = d_cd ? nv2a_rc_clampf(nv2a_rc_map_out(pcd, afl & 0x38), -1.0f, 1.0f) : 0.0f;
            float ams = d_ms ? nv2a_rc_clampf(nv2a_rc_map_out((afl & 4) ? (mux_cd ? pcd : pab) : pab + pcd,
                                                              afl & 0x38), -1.0f, 1.0f) : 0.0f;
            if (d_ab) R[d_ab][3] = aab;
            if (d_cd) R[d_cd][3] = acd;
            if (d_ms) R[d_ms][3] = ams;
        }
        R[NV2A_RC_R_ZERO][0] = R[NV2A_RC_R_ZERO][1] = R[NV2A_RC_R_ZERO][2] = R[NV2A_RC_R_ZERO][3] = 0.0f;
    }

    if (p->simple_final) {
        for (i = 0; i < 4; i++)
            out[i] = nv2a_rc_clampf(R[NV2A_RC_R_R0][i], 0.0f, 1.0f);
        return;
    }

    if (rc->final0 || rc->final1) {
        uint32_t f0 = rc->final0, f1 = rc->final1, fflags = f1 & 0xFF;
        float A[3], B[3], C[3], D[3], E[3], F[3];

        memcpy(R[NV2A_RC_R_C0], p->fc0, 16);
        memcpy(R[NV2A_RC_R_C1], p->fc1, 16);
        for (i = 0; i < 3; i++) {
            float a = (fflags & 0x40) ? 1.0f - R[NV2A_RC_R_V1][i] : R[NV2A_RC_R_V1][i];
            float b = (fflags & 0x20) ? 1.0f - R[NV2A_RC_R_R0][i] : R[NV2A_RC_R_R0][i];
            R[NV2A_RC_R_SUM][i] = (fflags & 0x80) ? nv2a_rc_clampf(a + b, 0.0f, 1.0f) : a + b;
        }
        R[NV2A_RC_R_SUM][3] = 0.0f;
        nv2a_rc_read_rgb(R, f1 >> 24, E);
        nv2a_rc_read_rgb(R, f1 >> 16, F);
        for (i = 0; i < 3; i++)
            R[NV2A_RC_R_EF][i] = E[i] * F[i];
        R[NV2A_RC_R_EF][3] = 0.0f;
        nv2a_rc_read_rgb(R, f0 >> 24, A); nv2a_rc_read_rgb(R, f0 >> 16, B);
        nv2a_rc_read_rgb(R, f0 >> 8, C);  nv2a_rc_read_rgb(R, f0, D);
        for (i = 0; i < 3; i++)
            out[i] = D[i] + C[i] * (1.0f - A[i]) + B[i] * A[i];
        out[3] = nv2a_rc_read_alpha(R, f1 >> 8);
    } else {
        for (i = 0; i < 4; i++)
            out[i] = R[NV2A_RC_R_R0][i];
    }
    for (i = 0; i < 4; i++)
        out[i] = nv2a_rc_clampf(out[i], 0.0f, 1.0f);
}

void nv2a_rc_prepare(const Nv2aCombiner *rc, Nv2aRcPrepared *p);

/* One pixel. Colours are r,g,b,a in [0,1]; `fog` is (fog colour, factor).
 * t[i] is what texture stage i produced. The result is clamped to [0,1]. */
void nv2a_rc_eval(const Nv2aCombiner *rc, const float v0[4],
                  const float v1[4], const float fog[4],
                  const float t[4][4], float out[4]);

/* D3DCOLOR (0xAARRGGBB) to r,g,b,a floats. */
void nv2a_rc_unpack(uint32_t argb, float out[4]);

#endif
