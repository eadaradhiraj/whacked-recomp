/**
 * NV2A vertex program interpreter. See nv2a_vsh_interp.h for why it exists.
 *
 * Encoding. An instruction is four dwords; dword 0 is unused. Fields, as
 * (dword, lowest bit, width):
 *
 *   ILU op        1 25 3      MAC op        1 21 4
 *   const index   1 13 8      input index   1  9 4   (shared by A, B, C)
 *   A negate      1  8 1      A swizzle     1  0 8   (x y z w, 2 bits each,
 *   A temp        2 28 4      A mux         2 26 2    x highest)
 *   B negate      2 25 1      B swizzle     2 17 8
 *   B temp        2 13 4      B mux         2 11 2
 *   C negate      2 10 1      C swizzle     2  2 8
 *   C temp        2 0 2 (high) : 3 30 2 (low)          C mux 3 28 2
 *   MAC temp mask 3 24 4      temp dest     3 20 4
 *   ILU temp mask 3 16 4      out mask      3 12 4
 *   out to o[]    3 11 1      out address   3  3 8   (0: to c[])
 *   out from ILU  3  2 1      a0.x relative 3  1 1   final 3 0 1
 *
 * Masks are x=8 y=4 z=2 w=1. A source mux of 1 reads a temp, 2 an input,
 * 3 a constant. Temp 12 is oPos. When an instruction carries both a MAC and
 * an ILU op, the ILU's temp write goes to R1 whatever the temp field says,
 * and both units read their sources before either writes.
 *
 * The layout is checked against real programs rather than taken on trust:
 * RECOMP_VSH_DUMP disassembles each program the title uploads, and an Xbox
 * D3D program is recognisable -- DP4s against the matrix constants, ending in
 * the runtime's screen-space epilogue (RCC of R12.w, then a MAD into oPos).
 */
#include "nv2a_vsh_interp.h"

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
#ifdef __SSE4_1__
#include <immintrin.h>
#endif

#if defined(_MSC_VER)
#  define VSH_FORCEINLINE static __forceinline
#elif defined(__GNUC__) || defined(__clang__)
#  define VSH_FORCEINLINE static inline __attribute__((always_inline))
#else
#  define VSH_FORCEINLINE static inline
#endif

static uint32_t s_program[NV2A_VSH_SLOTS][4];
static float    s_const[NV2A_VSH_CONSTANTS][4];
static uint32_t s_load_slot, s_load_word, s_start_slot;
static uint32_t s_const_load, s_const_word;
static uint32_t s_cxt_write;
static int      s_const_trace = -1;      /* RECOMP_VSH_DUMP: constant traffic */
/* Changes whenever the program memory or the start slot does, so the decoded
 * copy below knows when to decode again. */
static uint32_t s_program_revision;

static int vsh_dump_enabled(void)
{
    if (s_const_trace < 0)
        s_const_trace = getenv("RECOMP_VSH_DUMP") != NULL;
    return s_const_trace;
}

static uint32_t field(const uint32_t *ins, int dw, int lo, int width)
{
    return (ins[dw] >> lo) & ((1u << width) - 1u);
}

/* ---- uploads ------------------------------------------------------------ */

void nv2a_vsh_set_load_slot(uint32_t slot)
{
    s_load_slot = slot;
    s_load_word = 0;
}

void nv2a_vsh_program_word(uint32_t word)
{
    if (s_load_slot < NV2A_VSH_SLOTS) {
        if (s_program[s_load_slot][s_load_word] != word) {
            s_program[s_load_slot][s_load_word] = word;
            s_program_revision++;
        }
    }
    if (++s_load_word == 4) {
        s_load_word = 0;
        s_load_slot++;
    }
}

void nv2a_vsh_set_start_slot(uint32_t slot)
{
    if (s_start_slot != slot) {
        s_start_slot = slot;
        s_program_revision++;
    }
}
void nv2a_vsh_set_cxt_write(uint32_t enable) { s_cxt_write = enable; }

void nv2a_vsh_set_constant_load(uint32_t index)
{
    s_const_load = index;
    s_const_word = 0;
    if (vsh_dump_enabled())
        fprintf(stderr, "  [VSH] constant load -> c[%u]\n", index);
}

void nv2a_vsh_constant_word(uint32_t word)
{
    if (s_const_load < NV2A_VSH_CONSTANTS)
        memcpy(&s_const[s_const_load][s_const_word], &word, 4);
    else if (vsh_dump_enabled()) {
        static int warned;
        if (warned++ < 8)
            fprintf(stderr, "  [VSH] constant write DROPPED (c[%u] >= %u)\n",
                    s_const_load, NV2A_VSH_CONSTANTS);
    }
    if (vsh_dump_enabled() && s_const_word == 3 && s_const_load >= 64) {
        static int shown;
        if (shown++ < 96)
            fprintf(stderr, "  [VSH] c[%u] = %.6g %.6g %.6g %.6g\n",
                    s_const_load, s_const[s_const_load][0],
                    s_const[s_const_load][1], s_const[s_const_load][2],
                    s_const[s_const_load][3]);
    }
    if (++s_const_word == 4) {
        s_const_word = 0;
        s_const_load++;
    }
}

void nv2a_vsh_set_constant(uint32_t index, const float v[4])
{
    if (index < NV2A_VSH_CONSTANTS)
        memcpy(s_const[index], v, sizeof s_const[index]);
}

void nv2a_vsh_set_instruction(uint32_t slot, const uint32_t words[4])
{
    if (slot < NV2A_VSH_SLOTS && memcmp(s_program[slot], words, sizeof s_program[slot]) != 0) {
        memcpy(s_program[slot], words, sizeof s_program[slot]);
        s_program_revision++;
    }
}

/* ---- disassembly (RECOMP_VSH_DUMP) --------------------------------------- */

static const char *const k_mac[16] = {
    "nop", "mov", "mul", "add", "mad", "dp3", "dph", "dp4",
    "dst", "min", "max", "slt", "sge", "arl", "mac14", "mac15"
};
static const char *const k_ilu[8] = {
    "nop", "mov", "rcp", "rcc", "rsq", "exp", "log", "lit"
};

static void dis_src(char *b, size_t n, const uint32_t *ins, int which)
{
    static const char sw[] = "xyzw";
    uint32_t neg, swz, mux, reg;

    if (which == 0) {
        neg = field(ins, 1, 8, 1); swz = field(ins, 1, 0, 8);
        mux = field(ins, 2, 26, 2); reg = field(ins, 2, 28, 4);
    } else if (which == 1) {
        neg = field(ins, 2, 25, 1); swz = field(ins, 2, 17, 8);
        mux = field(ins, 2, 11, 2); reg = field(ins, 2, 13, 4);
    } else {
        neg = field(ins, 2, 10, 1); swz = field(ins, 2, 2, 8);
        mux = field(ins, 3, 28, 2);
        reg = (field(ins, 2, 0, 2) << 2) | field(ins, 3, 30, 2);
    }
    if (mux == 1)
        snprintf(b, n, "%sR%u", neg ? "-" : "", reg);
    else if (mux == 2)
        snprintf(b, n, "%sv%u", neg ? "-" : "", field(ins, 1, 9, 4));
    else
        snprintf(b, n, "%sc[%s%u]", neg ? "-" : "",
                 field(ins, 3, 1, 1) ? "a0.x+" : "", field(ins, 1, 13, 8));
    {
        size_t l = strlen(b);
        if (l + 6 < n)
            snprintf(b + l, n - l, ".%c%c%c%c", sw[(swz >> 6) & 3],
                     sw[(swz >> 4) & 3], sw[(swz >> 2) & 3], sw[swz & 3]);
    }
}

static void dump_program(uint32_t start)
{
    uint32_t s;
    fprintf(stderr, "  [VSH] program at slot %u:\n", start);
    for (s = start; s < NV2A_VSH_SLOTS; s++) {
        const uint32_t *ins = s_program[s];
        char a[40], bb[40], c[40];
        dis_src(a, sizeof a, ins, 0);
        dis_src(bb, sizeof bb, ins, 1);
        dis_src(c, sizeof c, ins, 2);
        fprintf(stderr, "  [VSH] %3u %-4s %-4s A=%s B=%s C=%s  R%u mac%X ilu%X"
                " out%s%u m%X%s%s\n", s,
                k_mac[field(ins, 1, 21, 4)], k_ilu[field(ins, 1, 25, 3)],
                a, bb, c, field(ins, 3, 20, 4), field(ins, 3, 24, 4),
                field(ins, 3, 16, 4), field(ins, 3, 11, 1) ? "o" : "c",
                field(ins, 3, 3, 8), field(ins, 3, 12, 4),
                field(ins, 3, 2, 1) ? " ilu" : " mac",
                field(ins, 3, 0, 1) ? " FINAL" : "");
        if (field(ins, 3, 0, 1))
            break;
    }
    fflush(stderr);
}

const float *nv2a_vsh_constant(uint32_t index)
{
    return s_const[index < NV2A_VSH_CONSTANTS ? index : 0];
}

void nv2a_vsh_constant_component(uint32_t index, uint32_t comp, uint32_t word)
{
    if (index < NV2A_VSH_CONSTANTS && comp < 4)
        memcpy(&s_const[index][comp], &word, 4);
}

/* ---- execution ----------------------------------------------------------- */

typedef struct { float v[4]; } vec4;

static vec4 read_src(const uint32_t *ins, int which,
                     const float in[NV2A_VSH_INPUTS][4],
                     const vec4 *temp, const vec4 *opos, int a0)
{
    uint32_t neg, swz, mux, reg;
    const float *s;
    vec4 r;

    if (which == 0) {
        neg = field(ins, 1, 8, 1); swz = field(ins, 1, 0, 8);
        mux = field(ins, 2, 26, 2); reg = field(ins, 2, 28, 4);
    } else if (which == 1) {
        neg = field(ins, 2, 25, 1); swz = field(ins, 2, 17, 8);
        mux = field(ins, 2, 11, 2); reg = field(ins, 2, 13, 4);
    } else {
        neg = field(ins, 2, 10, 1); swz = field(ins, 2, 2, 8);
        mux = field(ins, 3, 28, 2);
        reg = (field(ins, 2, 0, 2) << 2) | field(ins, 3, 30, 2);
    }

    if (mux == 1)
        s = (reg == 12) ? opos->v : (reg < 12 ? temp[reg].v : temp[0].v);
    else if (mux == 2)
        s = in[field(ins, 1, 9, 4)];
    else {
        int ci = (int)field(ins, 1, 13, 8);
        if (field(ins, 3, 1, 1))
            ci += a0;
        if (ci < 0 || ci >= NV2A_VSH_CONSTANTS)
            ci = 0;
        s = s_const[ci];
    }
    r.v[0] = s[(swz >> 6) & 3];
    r.v[1] = s[(swz >> 4) & 3];
    r.v[2] = s[(swz >> 2) & 3];
    r.v[3] = s[swz & 3];
    if (neg) {
        r.v[0] = -r.v[0]; r.v[1] = -r.v[1];
        r.v[2] = -r.v[2]; r.v[3] = -r.v[3];
    }
    return r;
}

VSH_FORCEINLINE void write_masked(float *dst, const vec4 *src, uint32_t mask)
{
    if (mask & 8) dst[0] = src->v[0];
    if (mask & 4) dst[1] = src->v[1];
    if (mask & 2) dst[2] = src->v[2];
    if (mask & 1) dst[3] = src->v[3];
}

VSH_FORCEINLINE vec4 splat(float f)
{
    vec4 r;
    r.v[0] = r.v[1] = r.v[2] = r.v[3] = f;
    return r;
}

VSH_FORCEINLINE vec4 run_mac(uint32_t op, vec4 a, vec4 b, vec4 c, int *a0)
{
    vec4 r = a;
    int i;

    switch (op) {
    case 1: break;                                            /* mov */
    case 2: for (i = 0; i < 4; i++) r.v[i] = a.v[i] * b.v[i]; break;
    case 3: for (i = 0; i < 4; i++) r.v[i] = a.v[i] + c.v[i]; break;
    case 4: for (i = 0; i < 4; i++) r.v[i] = a.v[i] * b.v[i] + c.v[i]; break;
    case 5: r = splat(a.v[0]*b.v[0] + a.v[1]*b.v[1] + a.v[2]*b.v[2]); break;
    case 6: r = splat(a.v[0]*b.v[0] + a.v[1]*b.v[1] + a.v[2]*b.v[2]
                      + b.v[3]); break;                        /* dph */
    case 7: r = splat(a.v[0]*b.v[0] + a.v[1]*b.v[1] + a.v[2]*b.v[2]
                      + a.v[3]*b.v[3]); break;
    case 8: r.v[0] = 1.0f; r.v[1] = a.v[1] * b.v[1];            /* dst */
            r.v[2] = a.v[2]; r.v[3] = b.v[3]; break;
    case 9: for (i = 0; i < 4; i++) r.v[i] = a.v[i] < b.v[i] ? a.v[i] : b.v[i]; break;
    case 10: for (i = 0; i < 4; i++) r.v[i] = a.v[i] >= b.v[i] ? a.v[i] : b.v[i]; break;
    case 11: for (i = 0; i < 4; i++) r.v[i] = a.v[i] < b.v[i] ? 1.0f : 0.0f; break;
    case 12: for (i = 0; i < 4; i++) r.v[i] = a.v[i] >= b.v[i] ? 1.0f : 0.0f; break;
    case 13: *a0 = (int)floorf(a.v[0] + 0.001f); break;         /* arl */
    default: break;
    }
    return r;
}

float nv2a_vsh_rcc(float x)
{
    float f = 1.0f / x;

    if (fabsf(f) < 5.42101e-20f) f = f < 0 ? -5.42101e-20f : 5.42101e-20f;
    if (fabsf(f) > 1.884467e19f) f = f < 0 ? -1.884467e19f : 1.884467e19f;
    return f;
}

VSH_FORCEINLINE vec4 run_ilu(uint32_t op, vec4 c)
{
    float x = c.v[0];
    vec4 r = c;

    switch (op) {
    case 1: break;                                            /* mov */
    case 2: r = splat(x == 0.0f ? INFINITY : 1.0f / x); break;  /* rcp */
    case 3: r = splat(nv2a_vsh_rcc(x)); break;                /* rcc */
    case 4: r = splat(1.0f / sqrtf(fabsf(x))); break;           /* rsq */
    case 5: {                                                  /* exp */
        float fl = floorf(x);
        r.v[0] = exp2f(fl); r.v[1] = x - fl; r.v[2] = exp2f(x); r.v[3] = 1.0f;
        break;
    }
    case 6: {                                                  /* log */
        float ax = fabsf(x);
        if (ax == 0.0f) {
            r.v[0] = r.v[2] = -INFINITY; r.v[1] = 1.0f;
        } else {
            float e = floorf(log2f(ax));
            r.v[0] = e; r.v[1] = ax / exp2f(e); r.v[2] = log2f(ax);
        }
        r.v[3] = 1.0f;
        break;
    }
    case 7: {                                                  /* lit */
        float nl = c.v[0] > 0.0f ? c.v[0] : 0.0f;
        float nh = c.v[1] > 0.0f ? c.v[1] : 0.0f;
        float p = c.v[3] < -127.9961f ? -127.9961f
                : (c.v[3] > 127.9961f ? 127.9961f : c.v[3]);
        r.v[0] = 1.0f; r.v[1] = nl;
        r.v[2] = c.v[0] > 0.0f ? powf(nh, p) : 0.0f; r.v[3] = 1.0f;
        break;
    }
    default: break;
    }
    return r;
}

static void vsh_finish(Nv2aVshOutput *out, const vec4 *opos,
                       float outregs[13][4])
{
    memcpy(out->pos, opos->v, sizeof out->pos);
    /* The NV2A clamps the colour outputs to 0..1 before they are
     * interpolated, as the fixed-function path already does here.
     * Lighting programs push them well above 1 (SSX 3's riders), and
     * unclamped every lit model came out washed out. */
    for (int k = 0; k < 4; k++) {
        float c0 = outregs[3][k], c1 = outregs[4][k];
        out->d0[k] = c0 > 1.0f ? 1.0f : (c0 >= 0.0f ? c0 : 0.0f);
        out->d1[k] = c1 > 1.0f ? 1.0f : (c1 >= 0.0f ? c1 : 0.0f);
    }
    memcpy(out->fog, outregs[5], sizeof out->fog);
    memcpy(out->tex[0], outregs[9], sizeof out->tex[0]);
    memcpy(out->tex[1], outregs[10], sizeof out->tex[1]);
    memcpy(out->tex[2], outregs[11], sizeof out->tex[2]);
    memcpy(out->tex[3], outregs[12], sizeof out->tex[3]);
}

static void vsh_init_regs(vec4 temp[12], vec4 *opos, float outregs[13][4])
{
    memset(temp, 0, 12 * sizeof *temp);
    memset(opos, 0, sizeof *opos);
    opos->v[3] = 1.0f;      /* a program may write x and y alone, then divide by w */
    memset(outregs, 0, 13 * sizeof *outregs);
    outregs[3][3] = outregs[4][3] = 1.0f;      /* colours default opaque */
    /* Unwritten texture coordinates are (0,0,0,1), as xemu initialises them:
     * a projective stage divides by q, and q = 0 would put every texel of an
     * unwritten stage at infinity. */
    outregs[9][3] = outregs[10][3] = outregs[11][3] = outregs[12][3] = 1.0f;
}

/* ---- the same execution from decoded instructions ------------------------ *
 *
 * vsh_run_fields below pulls every field of every instruction out of the
 * packed words with field() -- about thirty shifts and masks an instruction --
 * and does it again for every vertex, although the program only changes when
 * the title uploads one. Here the program is decoded once per revision, from
 * the start slot to its FINAL instruction, into plain structs, and each vertex
 * runs from those with the same read, write and output rules and the same
 * run_mac/run_ilu arithmetic, so the results are identical.
 *
 * RECOMP_VSH_DECODED=0 runs the field() loop instead. RECOMP_VSH_CHECK=1 runs
 * both on every vertex and reports any output that differs. RECOMP_VSH_DUMP
 * uses the field() loop, which owns the disassembly. */
/* What decoding settles ahead of time, beyond the fields themselves:
 *  - which sources the instruction's ops read (MOV reads A; ADD reads A and
 *    C; the ILU reads C; ...). The field() loop reads all three for every
 *    instruction; reads have no side effects, so skipping the unused ones
 *    changes nothing.
 *  - a constant read without a0 is a fixed row of c[]; its pointer is kept.
 *  - the swizzle .xyzw is a plain copy.
 * Temps and oPos share one array here, oPos at index 12, so a temp source or
 * destination is one index (the field() loop maps 13..15 to R0 on reads and
 * drops them on writes; so does this). */
enum { DEC_TEMP = 1, DEC_INPUT = 2, DEC_CONST = 3 };

typedef struct {
    const float *cptr;        /* DEC_CONST without a0: the row */
#ifdef __SSE4_1__
    __m128i perm_idx;
#endif
    uint8_t mux, idx, neg, rel, ident;
    uint8_t sw[4];
    uint8_t c;
} DecSrc;

typedef struct {
    uint8_t mac, ilu, mac_mask, ilu_mask, mac_dst, ilu_dst, omask, oaddr;
    uint8_t to_o, to_o_idx, from_ilu, final, reads; /* reads: bit k = source k */
    DecSrc  src[3];
} DecIns;

#define DEC_NO_DST 0xFF

typedef void (*VshJitFn)(const float *in8, const float (*consts)[4],
                         float *regs, int32_t *a0);

typedef struct {
    DecIns   ins[NV2A_VSH_SLOTS];
    uint32_t count;
    int      has_final;
    int      writes_c;
    uint16_t in_mask;
    uint16_t out_mask;
    uint64_t hash;
    uint32_t raw[NV2A_VSH_SLOTS][4];
    uint32_t stamp;
    VshJitFn jit_fn;
    int      jit_tried;
} DecProgEntry;

static VshJitFn vsh_jit_compile(const DecProgEntry *e);

#define DEC_CACHE_SLOTS 32
static DecProgEntry s_dec_cache[DEC_CACHE_SLOTS];
static uint32_t     s_dec_cache_stamp;
static DecProgEntry *s_dec_cur = &s_dec_cache[0];
static uint32_t s_dec_rev;
static int      s_dec_valid;
#define s_dec           (s_dec_cur->ins)
#define s_dec_count     (s_dec_cur->count)
#define s_dec_has_final (s_dec_cur->has_final)
#define s_dec_writes_c  (s_dec_cur->writes_c)
#define s_dec_in_mask   (s_dec_cur->in_mask)
#define s_dec_out_mask  (s_dec_cur->out_mask)

static void dec_src(const uint32_t *ins, int which, DecSrc *d)
{
    uint32_t swz, reg;

    if (which == 0) {
        d->neg = (uint8_t)field(ins, 1, 8, 1); swz = field(ins, 1, 0, 8);
        d->mux = (uint8_t)field(ins, 2, 26, 2); reg = field(ins, 2, 28, 4);
    } else if (which == 1) {
        d->neg = (uint8_t)field(ins, 2, 25, 1); swz = field(ins, 2, 17, 8);
        d->mux = (uint8_t)field(ins, 2, 11, 2); reg = field(ins, 2, 13, 4);
    } else {
        d->neg = (uint8_t)field(ins, 2, 10, 1); swz = field(ins, 2, 2, 8);
        d->mux = (uint8_t)field(ins, 3, 28, 2);
        reg = (field(ins, 2, 0, 2) << 2) | field(ins, 3, 30, 2);
    }
    d->sw[0] = (uint8_t)((swz >> 6) & 3);
    d->sw[1] = (uint8_t)((swz >> 4) & 3);
    d->sw[2] = (uint8_t)((swz >> 2) & 3);
    d->sw[3] = (uint8_t)(swz & 3);
#ifdef __SSE4_1__
    d->perm_idx = _mm_setr_epi32(d->sw[0], d->sw[1], d->sw[2], d->sw[3]);
#endif
    d->ident = swz == 0x1B;
    d->c = (uint8_t)field(ins, 1, 13, 8);
    d->rel = (uint8_t)field(ins, 3, 1, 1);
    d->cptr = NULL;
    if (d->mux == DEC_TEMP) {
        d->idx = (uint8_t)(reg <= 12 ? reg : 0);  /* 12 is oPos; 13..15 read R0 */
    } else if (d->mux == DEC_INPUT) {
        d->idx = (uint8_t)field(ins, 1, 9, 4);
    } else {
        d->mux = DEC_CONST;                       /* mux 0 reads c[] too */
        d->idx = 0;
        if (!d->rel)
            d->cptr = s_const[d->c < NV2A_VSH_CONSTANTS ? d->c : 0];
    }
}

/* The sources run_mac and run_ilu read for an op pair. */
static uint8_t dec_reads(uint32_t mac, uint32_t ilu)
{
    uint8_t r = 0;

    if (mac)
        r |= 1;                                   /* every MAC op reads A */
    if (mac == 2 || (mac >= 4 && mac <= 12))
        r |= 2;                                   /* MUL, MAD, DP*, DST, MIN.. SGE */
    if (mac == 3 || mac == 4 || ilu)
        r |= 4;                                   /* ADD, MAD, every ILU op */
    return r;
}

static void dec_program(void)
{
    uint32_t s, n = 0;
    uint64_t h = 14695981039346656037ull ^ (uint64_t)s_start_slot;
    int i, empty = -1, oldest = 0;

    for (s = s_start_slot; s < NV2A_VSH_SLOTS; s++) {
        const uint32_t *ins = s_program[s];
        h ^= ((uint64_t)ins[0] << 32) | ins[1];
        h *= 1099511628211ull;
        h ^= ((uint64_t)ins[2] << 32) | ins[3];
        h *= 1099511628211ull;
        n++;
        if (field(ins, 3, 0, 1))
            break;
    }

    s_dec_cache_stamp++;
    for (i = 0; i < DEC_CACHE_SLOTS; i++) {
        DecProgEntry *e = &s_dec_cache[i];
        if (e->stamp && e->count == n && e->hash == h
            && memcmp(e->raw, &s_program[s_start_slot], n * 16u) == 0) {
            e->stamp = s_dec_cache_stamp;
            s_dec_cur = e;
            s_dec_rev = s_program_revision;
            s_dec_valid = 1;
            return;
        }
        if (!e->stamp && empty < 0) empty = i;
        if (e->stamp < s_dec_cache[oldest].stamp) oldest = i;
    }

    s_dec_cur = &s_dec_cache[empty >= 0 ? empty : oldest];
    memcpy(s_dec_cur->raw, &s_program[s_start_slot], n * 16u);
    s_dec_cur->hash = h;
    s_dec_cur->stamp = s_dec_cache_stamp;
    s_dec_cur->jit_fn = NULL;
    s_dec_cur->jit_tried = 0;

    n = 0;
    s_dec_in_mask = 0;
    s_dec_out_mask = 0;
    s_dec_has_final = 0;
    s_dec_writes_c = 0;
    for (s = s_start_slot; s < NV2A_VSH_SLOTS; s++) {
        const uint32_t *ins = s_program[s];
        DecIns *d = &s_dec[n++];
        uint32_t tdst = field(ins, 3, 20, 4), it;
        int k;

        d->mac = (uint8_t)field(ins, 1, 21, 4);
        d->ilu = (uint8_t)field(ins, 1, 25, 3);
        d->mac_mask = (uint8_t)field(ins, 3, 24, 4);
        d->ilu_mask = (uint8_t)field(ins, 3, 16, 4);
        /* Paired with any MAC op, the ILU writes R1; see vsh_run_fields. */
        it = d->mac ? 1u : tdst;
        d->mac_dst = (uint8_t)(tdst <= 12 ? tdst : DEC_NO_DST);
        d->ilu_dst = (uint8_t)(it <= 12 ? it : DEC_NO_DST);
        if (!d->mac || d->mac == 13)              /* ARL writes only a0 */
            d->mac_mask = 0;
        if (!d->ilu)
            d->ilu_mask = 0;
        d->omask = (uint8_t)field(ins, 3, 12, 4);
        d->oaddr = (uint8_t)field(ins, 3, 3, 8);
        d->to_o = (uint8_t)field(ins, 3, 11, 1);
        d->to_o_idx = DEC_NO_DST;
        if (d->to_o) {
            if (d->oaddr == 0) d->to_o_idx = 12;
            else if (d->oaddr == 3) d->to_o_idx = 13;
            else if (d->oaddr == 4) d->to_o_idx = 14;
            else if (d->oaddr == 5) d->to_o_idx = 15;
            else if (d->oaddr >= 9 && d->oaddr <= 12) d->to_o_idx = (uint8_t)(16u + d->oaddr - 9u);
        }
        d->from_ilu = (uint8_t)field(ins, 3, 2, 1);
        d->final = (uint8_t)field(ins, 3, 0, 1);
        d->reads = dec_reads(d->mac, d->ilu);
        for (k = 0; k < 3; k++) {
            dec_src(ins, k, &d->src[k]);
            if ((d->reads & (1u << k)) && d->src[k].mux == DEC_INPUT)
                s_dec_in_mask |= (uint16_t)(1u << d->src[k].idx);
        }
        if (d->omask && !d->to_o)
            s_dec_writes_c = 1;
        if (d->omask && d->to_o && d->oaddr < 13)
            s_dec_out_mask |= (uint16_t)(1u << d->oaddr);
        if (d->final) {
            s_dec_has_final = 1;
            break;
        }
    }
    s_dec_count = n;
    s_dec_rev = s_program_revision;
    s_dec_valid = 1;
    if (s_dec_has_final && !(s_cxt_write && s_dec_writes_c) && !s_dec_cur->jit_tried) {
        s_dec_cur->jit_tried = 1;
        s_dec_cur->jit_fn = vsh_jit_compile(s_dec_cur);
    }
}

#ifdef __SSE4_1__

VSH_FORCEINLINE __m128 dec_read_sse(const DecSrc *d,
                                    const float in[NV2A_VSH_INPUTS][4],
                                    const __m128 *regs, int a0)
{
    __m128 v;

    if (d->cptr) {
        v = _mm_loadu_ps(d->cptr);
    } else if (d->mux == DEC_TEMP) {
        v = regs[d->idx];
    } else if (d->mux == DEC_INPUT) {
        v = _mm_loadu_ps(in[d->idx]);
    } else {
        int ci = (int)d->c + a0;
        if ((unsigned)ci >= NV2A_VSH_CONSTANTS)
            ci = 0;
        v = _mm_loadu_ps(s_const[ci]);
    }
    if (!d->ident) {
#ifdef __AVX__
        v = _mm_permutevar_ps(v, d->perm_idx);
#else
        float t[4] __attribute__((aligned(16)));
        _mm_store_ps(t, v);
        v = _mm_setr_ps(t[d->sw[0]], t[d->sw[1]], t[d->sw[2]], t[d->sw[3]]);
#endif
    }
    if (d->neg)
        v = _mm_xor_ps(v, _mm_set1_ps(-0.0f));
    return v;
}

VSH_FORCEINLINE void write_masked_sse(__m128 *dst, __m128 src, uint32_t mask)
{
    static const uint32_t k_m[16][4] __attribute__((aligned(16))) = {
        {0,0,0,0},                         {0,0,0,0xFFFFFFFFu},
        {0,0,0xFFFFFFFFu,0},               {0,0,0xFFFFFFFFu,0xFFFFFFFFu},
        {0,0xFFFFFFFFu,0,0},               {0,0xFFFFFFFFu,0,0xFFFFFFFFu},
        {0,0xFFFFFFFFu,0xFFFFFFFFu,0},     {0,0xFFFFFFFFu,0xFFFFFFFFu,0xFFFFFFFFu},
        {0xFFFFFFFFu,0,0,0},               {0xFFFFFFFFu,0,0,0xFFFFFFFFu},
        {0xFFFFFFFFu,0,0xFFFFFFFFu,0},     {0xFFFFFFFFu,0,0xFFFFFFFFu,0xFFFFFFFFu},
        {0xFFFFFFFFu,0xFFFFFFFFu,0,0},     {0xFFFFFFFFu,0xFFFFFFFFu,0,0xFFFFFFFFu},
        {0xFFFFFFFFu,0xFFFFFFFFu,0xFFFFFFFFu,0}, {0xFFFFFFFFu,0xFFFFFFFFu,0xFFFFFFFFu,0xFFFFFFFFu}
    };
    if (mask == 0xFu)
        *dst = src;
    else
        *dst = _mm_blendv_ps(*dst, src,
                             _mm_castsi128_ps(_mm_load_si128((const __m128i *)k_m[mask])));
}

VSH_FORCEINLINE __m128 run_mac_sse(uint32_t op, __m128 a, __m128 b, __m128 c, int *a0)
{
    switch (op) {
    case 1:  return a;
    case 2:  return _mm_mul_ps(a, b);
    case 3:  return _mm_add_ps(a, c);
    case 4:
#ifdef __FMA__
             return _mm_fmadd_ps(a, b, c);
#else
             return _mm_add_ps(_mm_mul_ps(a, b), c);
#endif
    case 5:  return _mm_dp_ps(a, b, 0x7F);
    case 6:  return _mm_add_ps(_mm_dp_ps(a, b, 0x7F), _mm_shuffle_ps(b, b, 0xFF));
    case 7:  return _mm_dp_ps(a, b, 0xFF);
    case 8: {
        __m128 ab = _mm_mul_ps(a, b);
        __m128 t0 = _mm_blend_ps(_mm_set1_ps(1.0f), ab, 0x2);
        __m128 t1 = _mm_blend_ps(t0, a, 0x4);
        return _mm_blend_ps(t1, b, 0x8);
    }
    case 9:  return _mm_blendv_ps(b, a, _mm_cmplt_ps(a, b));
    case 10: return _mm_blendv_ps(b, a, _mm_cmpge_ps(a, b));
    case 11: return _mm_and_ps(_mm_cmplt_ps(a, b), _mm_set1_ps(1.0f));
    case 12: return _mm_and_ps(_mm_cmpge_ps(a, b), _mm_set1_ps(1.0f));
    case 13: *a0 = (int)floorf(_mm_cvtss_f32(a) + 0.001f); return a;
    default: return a;
    }
}

VSH_FORCEINLINE __m128 run_ilu_sse(uint32_t op, __m128 c)
{
    switch (op) {
    case 1: return c;
    case 2: {
        float x = _mm_cvtss_f32(c);
        return _mm_set1_ps(x == 0.0f ? INFINITY : 1.0f / x);
    }
    case 3: return _mm_set1_ps(nv2a_vsh_rcc(_mm_cvtss_f32(c)));
    case 4: return _mm_set1_ps(1.0f / sqrtf(fabsf(_mm_cvtss_f32(c))));
    default: {
        vec4 vc, vr;
        _mm_storeu_ps(vc.v, c);
        vr = run_ilu(op, vc);
        return _mm_loadu_ps(vr.v);
    }
    }
}

static int vsh_run_decoded(const float in[NV2A_VSH_INPUTS][4], Nv2aVshOutput *out)
{
    __m128 regs[20]; /* 0..11=R, 12=oPos, 13=d0, 14=d1, 15=fog, 16..19=tex0..3 */
    const __m128 z = _mm_setzero_ps();
    const __m128 w1 = _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f);
    int a0 = 0;
    uint32_t i;

    if (!s_dec_valid || s_dec_rev != s_program_revision)
        dec_program();
    for (i = 0; i < 12; i++) regs[i] = z;
    regs[12] = w1;
    regs[13] = w1;
    regs[14] = w1;
    regs[15] = z;
    regs[16] = w1;
    regs[17] = w1;
    regs[18] = w1;
    regs[19] = w1;

    for (i = 0; i < s_dec_count; i++) {
        const DecIns *d = &s_dec[i];
        __m128 a = z, b = z, c = z;
        __m128 mres = z, ires = z;

        if (d->reads & 1) a = dec_read_sse(&d->src[0], in, regs, a0);
        if (d->reads & 2) b = dec_read_sse(&d->src[1], in, regs, a0);
        if (d->reads & 4) c = dec_read_sse(&d->src[2], in, regs, a0);
        if (d->mac)
            mres = run_mac_sse(d->mac, a, b, c, &a0);
        if (d->ilu)
            ires = run_ilu_sse(d->ilu, c);
        if (d->mac_mask && d->mac_dst != DEC_NO_DST)
            write_masked_sse(&regs[d->mac_dst], mres, d->mac_mask);
        if (d->ilu_mask && d->ilu_dst != DEC_NO_DST)
            write_masked_sse(&regs[d->ilu_dst], ires, d->ilu_mask);
        if (d->omask) {
            __m128 src = d->from_ilu ? ires : mres;
            if (!d->to_o) {
                if (s_cxt_write && d->oaddr < NV2A_VSH_CONSTANTS) {
                    __m128 cv = _mm_loadu_ps(s_const[d->oaddr]);
                    write_masked_sse(&cv, src, d->omask);
                    _mm_storeu_ps(s_const[d->oaddr], cv);
                }
            } else if (d->to_o_idx != DEC_NO_DST) {
                write_masked_sse(&regs[d->to_o_idx], src, d->omask);
            }
        }
        if (d->final) {
            const __m128 one = _mm_set1_ps(1.0f);
            _mm_storeu_ps(out->pos, regs[12]);
            _mm_storeu_ps(out->d0, (s_dec_out_mask & (1u << 3))
                ? _mm_min_ps(_mm_max_ps(regs[13], z), one) : w1);
            _mm_storeu_ps(out->d1, (s_dec_out_mask & (1u << 4))
                ? _mm_min_ps(_mm_max_ps(regs[14], z), one) : w1);
            _mm_storeu_ps(out->fog, regs[15]);
            _mm_storeu_ps(out->tex[0], regs[16]);
            _mm_storeu_ps(out->tex[1], regs[17]);
            _mm_storeu_ps(out->tex[2], regs[18]);
            _mm_storeu_ps(out->tex[3], regs[19]);
            return 1;
        }
    }
    return 0;
}

#else

VSH_FORCEINLINE vec4 dec_read(const DecSrc *d, const float in[NV2A_VSH_INPUTS][4],
                            const vec4 *regs, int a0)
{
    const float *s;
    vec4 r;

    if (d->mux == DEC_TEMP)
        s = regs[d->idx].v;
    else if (d->mux == DEC_INPUT)
        s = in[d->idx];
    else if (d->cptr)
        s = d->cptr;
    else {
        int ci = (int)d->c + a0;
        if (ci < 0 || ci >= NV2A_VSH_CONSTANTS)
            ci = 0;
        s = s_const[ci];
    }
    if (d->ident) {
        memcpy(r.v, s, sizeof r.v);
    } else {
        r.v[0] = s[d->sw[0]];
        r.v[1] = s[d->sw[1]];
        r.v[2] = s[d->sw[2]];
        r.v[3] = s[d->sw[3]];
    }
    if (d->neg) {
        r.v[0] = -r.v[0]; r.v[1] = -r.v[1];
        r.v[2] = -r.v[2]; r.v[3] = -r.v[3];
    }
    return r;
}

static int vsh_run_decoded(const float in[NV2A_VSH_INPUTS][4], Nv2aVshOutput *out)
{
    vec4 regs[13];                                /* R0..R11, then oPos */
    int a0 = 0;
    uint32_t i;

    if (!s_dec_valid || s_dec_rev != s_program_revision)
        dec_program();
    memset(regs, 0, sizeof regs);
    regs[12].v[3] = 1.0f;
    memset(out, 0, sizeof *out);
    out->d0[3] = out->d1[3] = 1.0f;
    out->tex[0][3] = out->tex[1][3] = out->tex[2][3] = out->tex[3][3] = 1.0f;

    for (i = 0; i < s_dec_count; i++) {
        const DecIns *d = &s_dec[i];
        vec4 a = {{0, 0, 0, 0}}, b = a, c = a;
        vec4 mres = {{0, 0, 0, 0}}, ires = {{0, 0, 0, 0}};

        if (d->reads & 1) a = dec_read(&d->src[0], in, regs, a0);
        if (d->reads & 2) b = dec_read(&d->src[1], in, regs, a0);
        if (d->reads & 4) c = dec_read(&d->src[2], in, regs, a0);
        if (d->mac)
            mres = run_mac(d->mac, a, b, c, &a0);
        if (d->ilu)
            ires = run_ilu(d->ilu, c);
        if (d->mac_mask && d->mac_dst != DEC_NO_DST)
            write_masked(regs[d->mac_dst].v, &mres, d->mac_mask);
        if (d->ilu_mask && d->ilu_dst != DEC_NO_DST)
            write_masked(regs[d->ilu_dst].v, &ires, d->ilu_mask);
        if (d->omask) {
            const vec4 *src = d->from_ilu ? &ires : &mres;
            if (!d->to_o) {                               /* to c[] */
                if (s_cxt_write && d->oaddr < NV2A_VSH_CONSTANTS)
                    write_masked(s_const[d->oaddr], src, d->omask);
            } else if (d->oaddr == 0) {
                write_masked(regs[12].v, src, d->omask);
            } else if (d->oaddr == 3) {
                write_masked(out->d0, src, d->omask);
            } else if (d->oaddr == 4) {
                write_masked(out->d1, src, d->omask);
            } else if (d->oaddr == 5) {
                write_masked(out->fog, src, d->omask);
            } else if (d->oaddr >= 9 && d->oaddr <= 12) {
                write_masked(out->tex[d->oaddr - 9], src, d->omask);
            }
        }
        if (d->final) {
            memcpy(out->pos, regs[12].v, sizeof out->pos);
            if (s_dec_out_mask & (1u << 3)) {
                for (int k = 0; k < 4; k++) {
                    float c0 = out->d0[k];
                    out->d0[k] = c0 > 1.0f ? 1.0f : (c0 >= 0.0f ? c0 : 0.0f);
                }
            }
            if (s_dec_out_mask & (1u << 4)) {
                for (int k = 0; k < 4; k++) {
                    float c1 = out->d1[k];
                    out->d1[k] = c1 > 1.0f ? 1.0f : (c1 >= 0.0f ? c1 : 0.0f);
                }
            }
            return 1;
        }
    }
    return 0;
}

#endif

static int vsh_run_fields(const float in[NV2A_VSH_INPUTS][4], Nv2aVshOutput *out);

static int vsh_exec_mode(void)
{
    static int mode = -1;            /* 0 fields, 1 decoded, 2 both, compared */

    if (mode < 0) {
        const char *d = getenv("RECOMP_VSH_DECODED");
        const char *c = getenv("RECOMP_VSH_CHECK");
        mode = (d && d[0] == '0') ? 0 : 1;
        if (c && c[0] == '1')
            mode = 2;
        if (getenv("RECOMP_VSH_DUMP"))
            mode = 0;
    }
    return mode;
}

uint16_t nv2a_vsh_input_mask(void)
{
    if (vsh_exec_mode() != 1)
        return 0xFFFFu;
    if (!s_dec_valid || s_dec_rev != s_program_revision)
        dec_program();
    return s_dec_in_mask;
}

int nv2a_vsh_prepare(void)
{
    if (vsh_exec_mode() != 1)
        return 0;
    if (!s_dec_valid || s_dec_rev != s_program_revision)
        dec_program();
    return s_dec_has_final;
}

int nv2a_vsh_is_pure(void)
{
    return vsh_exec_mode() == 1 && !(s_cxt_write && s_dec_writes_c);
}

#ifdef __AVX2__

typedef struct {
    __m256 c[4];
} VshVec8;

VSH_FORCEINLINE void dec_read_soa8(const DecSrc *d,
                                   const float in8[NV2A_VSH_INPUTS][4][8],
                                   const VshVec8 *regs, const int32_t a0[8],
                                   int a0_same, VshVec8 *out)
{
    if (d->cptr) {
        out->c[0] = _mm256_broadcast_ss(&d->cptr[d->sw[0]]);
        out->c[1] = _mm256_broadcast_ss(&d->cptr[d->sw[1]]);
        out->c[2] = _mm256_broadcast_ss(&d->cptr[d->sw[2]]);
        out->c[3] = _mm256_broadcast_ss(&d->cptr[d->sw[3]]);
    } else if (d->mux == DEC_TEMP) {
        const __m256 *s = regs[d->idx].c;
        out->c[0] = s[d->sw[0]];
        out->c[1] = s[d->sw[1]];
        out->c[2] = s[d->sw[2]];
        out->c[3] = s[d->sw[3]];
    } else if (d->mux == DEC_INPUT) {
        out->c[0] = _mm256_loadu_ps(in8[d->idx][d->sw[0]]);
        out->c[1] = _mm256_loadu_ps(in8[d->idx][d->sw[1]]);
        out->c[2] = _mm256_loadu_ps(in8[d->idx][d->sw[2]]);
        out->c[3] = _mm256_loadu_ps(in8[d->idx][d->sw[3]]);
    } else if (a0_same) {
        int ci = (int)d->c + a0[0];
        const float *p = s_const[(unsigned)ci < NV2A_VSH_CONSTANTS ? (unsigned)ci : 0u];
        out->c[0] = _mm256_broadcast_ss(&p[d->sw[0]]);
        out->c[1] = _mm256_broadcast_ss(&p[d->sw[1]]);
        out->c[2] = _mm256_broadcast_ss(&p[d->sw[2]]);
        out->c[3] = _mm256_broadcast_ss(&p[d->sw[3]]);
    } else {
        float tv[4][8] __attribute__((aligned(32)));
        uint32_t k;
        for (k = 0; k < 8; k++) {
            int ci = (int)d->c + a0[k];
            const float *p = s_const[(unsigned)ci < NV2A_VSH_CONSTANTS ? (unsigned)ci : 0u];
            tv[0][k] = p[d->sw[0]];
            tv[1][k] = p[d->sw[1]];
            tv[2][k] = p[d->sw[2]];
            tv[3][k] = p[d->sw[3]];
        }
        out->c[0] = _mm256_load_ps(tv[0]);
        out->c[1] = _mm256_load_ps(tv[1]);
        out->c[2] = _mm256_load_ps(tv[2]);
        out->c[3] = _mm256_load_ps(tv[3]);
    }
    if (d->neg) {
        const __m256 neg = _mm256_set1_ps(-0.0f);
        out->c[0] = _mm256_xor_ps(out->c[0], neg);
        out->c[1] = _mm256_xor_ps(out->c[1], neg);
        out->c[2] = _mm256_xor_ps(out->c[2], neg);
        out->c[3] = _mm256_xor_ps(out->c[3], neg);
    }
}

VSH_FORCEINLINE void write_masked_soa8(VshVec8 *dst, const VshVec8 *src, uint32_t mask)
{
    if (mask & 8u) dst->c[0] = src->c[0];
    if (mask & 4u) dst->c[1] = src->c[1];
    if (mask & 2u) dst->c[2] = src->c[2];
    if (mask & 1u) dst->c[3] = src->c[3];
}

VSH_FORCEINLINE void run_mac_soa8(uint32_t op, const VshVec8 *a, const VshVec8 *b,
                                  const VshVec8 *c, int32_t a0[8], int *a0_same, VshVec8 *r)
{
    switch (op) {
    case 1:
        *r = *a;
        break;
    case 2:
        r->c[0] = _mm256_mul_ps(a->c[0], b->c[0]);
        r->c[1] = _mm256_mul_ps(a->c[1], b->c[1]);
        r->c[2] = _mm256_mul_ps(a->c[2], b->c[2]);
        r->c[3] = _mm256_mul_ps(a->c[3], b->c[3]);
        break;
    case 3:
        r->c[0] = _mm256_add_ps(a->c[0], c->c[0]);
        r->c[1] = _mm256_add_ps(a->c[1], c->c[1]);
        r->c[2] = _mm256_add_ps(a->c[2], c->c[2]);
        r->c[3] = _mm256_add_ps(a->c[3], c->c[3]);
        break;
    case 4:
#ifdef __FMA__
        r->c[0] = _mm256_fmadd_ps(a->c[0], b->c[0], c->c[0]);
        r->c[1] = _mm256_fmadd_ps(a->c[1], b->c[1], c->c[1]);
        r->c[2] = _mm256_fmadd_ps(a->c[2], b->c[2], c->c[2]);
        r->c[3] = _mm256_fmadd_ps(a->c[3], b->c[3], c->c[3]);
#else
        r->c[0] = _mm256_add_ps(_mm256_mul_ps(a->c[0], b->c[0]), c->c[0]);
        r->c[1] = _mm256_add_ps(_mm256_mul_ps(a->c[1], b->c[1]), c->c[1]);
        r->c[2] = _mm256_add_ps(_mm256_mul_ps(a->c[2], b->c[2]), c->c[2]);
        r->c[3] = _mm256_add_ps(_mm256_mul_ps(a->c[3], b->c[3]), c->c[3]);
#endif
        break;
    case 5: {
        __m256 t = _mm256_mul_ps(a->c[0], b->c[0]);
#ifdef __FMA__
        t = _mm256_fmadd_ps(a->c[1], b->c[1], t);
        t = _mm256_fmadd_ps(a->c[2], b->c[2], t);
#else
        t = _mm256_add_ps(t, _mm256_mul_ps(a->c[1], b->c[1]));
        t = _mm256_add_ps(t, _mm256_mul_ps(a->c[2], b->c[2]));
#endif
        r->c[0] = r->c[1] = r->c[2] = r->c[3] = t;
        break;
    }
    case 6: {
        __m256 t = _mm256_mul_ps(a->c[0], b->c[0]);
#ifdef __FMA__
        t = _mm256_fmadd_ps(a->c[1], b->c[1], t);
        t = _mm256_fmadd_ps(a->c[2], b->c[2], t);
#else
        t = _mm256_add_ps(t, _mm256_mul_ps(a->c[1], b->c[1]));
        t = _mm256_add_ps(t, _mm256_mul_ps(a->c[2], b->c[2]));
#endif
        t = _mm256_add_ps(t, b->c[3]);
        r->c[0] = r->c[1] = r->c[2] = r->c[3] = t;
        break;
    }
    case 7: {
        __m256 t0 = _mm256_mul_ps(a->c[0], b->c[0]);
        __m256 t1 = _mm256_mul_ps(a->c[2], b->c[2]);
#ifdef __FMA__
        t0 = _mm256_fmadd_ps(a->c[1], b->c[1], t0);
        t1 = _mm256_fmadd_ps(a->c[3], b->c[3], t1);
#else
        t0 = _mm256_add_ps(t0, _mm256_mul_ps(a->c[1], b->c[1]));
        t1 = _mm256_add_ps(t1, _mm256_mul_ps(a->c[3], b->c[3]));
#endif
        __m256 t = _mm256_add_ps(t0, t1);
        r->c[0] = r->c[1] = r->c[2] = r->c[3] = t;
        break;
    }
    case 8:
        r->c[0] = _mm256_set1_ps(1.0f);
        r->c[1] = _mm256_mul_ps(a->c[1], b->c[1]);
        r->c[2] = a->c[2];
        r->c[3] = b->c[3];
        break;
    case 9:
        for (int k = 0; k < 4; k++)
            r->c[k] = _mm256_blendv_ps(b->c[k], a->c[k],
                                       _mm256_cmp_ps(a->c[k], b->c[k], _CMP_LT_OQ));
        break;
    case 10:
        for (int k = 0; k < 4; k++)
            r->c[k] = _mm256_blendv_ps(b->c[k], a->c[k],
                                       _mm256_cmp_ps(a->c[k], b->c[k], _CMP_GE_OQ));
        break;
    case 11: {
        const __m256 one = _mm256_set1_ps(1.0f);
        for (int k = 0; k < 4; k++)
            r->c[k] = _mm256_and_ps(_mm256_cmp_ps(a->c[k], b->c[k], _CMP_LT_OQ), one);
        break;
    }
    case 12: {
        const __m256 one = _mm256_set1_ps(1.0f);
        for (int k = 0; k < 4; k++)
            r->c[k] = _mm256_and_ps(_mm256_cmp_ps(a->c[k], b->c[k], _CMP_GE_OQ), one);
        break;
    }
    case 13: {
        __m256 vf = _mm256_floor_ps(_mm256_add_ps(a->c[0], _mm256_set1_ps(0.001f)));
        __m256i vi = _mm256_cvttps_epi32(vf);
        _mm256_storeu_si256((__m256i *)a0, vi);
        *a0_same = (_mm256_movemask_epi8(
            _mm256_cmpeq_epi32(vi, _mm256_set1_epi32(a0[0]))) == -1);
        *r = *a;
        break;
    }
    default:
        *r = *a;
        break;
    }
}

VSH_FORCEINLINE void run_ilu_soa8(uint32_t op, const VshVec8 *c, VshVec8 *r)
{
    const __m256 one = _mm256_set1_ps(1.0f);
    switch (op) {
    case 1:
        *r = *c;
        break;
    case 2: {
        __m256 x = c->c[0];
        __m256 z = _mm256_setzero_ps();
        __m256 f = _mm256_blendv_ps(_mm256_div_ps(one, x),
                                    _mm256_set1_ps(INFINITY),
                                    _mm256_cmp_ps(x, z, _CMP_EQ_OQ));
        r->c[0] = r->c[1] = r->c[2] = r->c[3] = f;
        break;
    }
    case 3: {
        __m256 f = _mm256_div_ps(one, c->c[0]);
        const __m256 lo = _mm256_set1_ps(5.42101e-20f);
        const __m256 hi = _mm256_set1_ps(1.884467e19f);
        const __m256 smask = _mm256_set1_ps(-0.0f);
        __m256 sgn = _mm256_and_ps(f, smask);
        __m256 af = _mm256_andnot_ps(smask, f);
        __m256 ord = _mm256_cmp_ps(f, f, _CMP_ORD_Q);
        af = _mm256_min_ps(_mm256_max_ps(af, lo), hi);
        f = _mm256_blendv_ps(f, _mm256_or_ps(af, sgn), ord);
        r->c[0] = r->c[1] = r->c[2] = r->c[3] = f;
        break;
    }
    case 4: {
        __m256 ax = _mm256_andnot_ps(_mm256_set1_ps(-0.0f), c->c[0]);
        __m256 f = _mm256_div_ps(one, _mm256_sqrt_ps(ax));
        r->c[0] = r->c[1] = r->c[2] = r->c[3] = f;
        break;
    }
    default: {
        float tc[4][8] __attribute__((aligned(32)));
        float tr[4][8] __attribute__((aligned(32)));
        int k;
        for (k = 0; k < 4; k++)
            _mm256_store_ps(tc[k], c->c[k]);
        for (k = 0; k < 8; k++) {
            vec4 vc = {{tc[0][k], tc[1][k], tc[2][k], tc[3][k]}}, vr;
            vr = run_ilu(op, vc);
            tr[0][k] = vr.v[0]; tr[1][k] = vr.v[1];
            tr[2][k] = vr.v[2]; tr[3][k] = vr.v[3];
        }
        for (k = 0; k < 4; k++)
            r->c[k] = _mm256_load_ps(tr[k]);
        break;
    }
    }
}

VSH_FORCEINLINE void store_soa8_vec4(Nv2aVshOutput *out, size_t off, uint32_t valid_n,
                                     const VshVec8 *v)
{
    if (valid_n == 8) {
        __m256 t0 = _mm256_unpacklo_ps(v->c[0], v->c[1]);
        __m256 t1 = _mm256_unpackhi_ps(v->c[0], v->c[1]);
        __m256 t2 = _mm256_unpacklo_ps(v->c[2], v->c[3]);
        __m256 t3 = _mm256_unpackhi_ps(v->c[2], v->c[3]);
        __m256 r0 = _mm256_shuffle_ps(t0, t2, _MM_SHUFFLE(1, 0, 1, 0));
        __m256 r1 = _mm256_shuffle_ps(t0, t2, _MM_SHUFFLE(3, 2, 3, 2));
        __m256 r2 = _mm256_shuffle_ps(t1, t3, _MM_SHUFFLE(1, 0, 1, 0));
        __m256 r3 = _mm256_shuffle_ps(t1, t3, _MM_SHUFFLE(3, 2, 3, 2));
        _mm_storeu_ps((float *)((char *)&out[0] + off), _mm256_castps256_ps128(r0));
        _mm_storeu_ps((float *)((char *)&out[1] + off), _mm256_castps256_ps128(r1));
        _mm_storeu_ps((float *)((char *)&out[2] + off), _mm256_castps256_ps128(r2));
        _mm_storeu_ps((float *)((char *)&out[3] + off), _mm256_castps256_ps128(r3));
        _mm_storeu_ps((float *)((char *)&out[4] + off), _mm256_extractf128_ps(r0, 1));
        _mm_storeu_ps((float *)((char *)&out[5] + off), _mm256_extractf128_ps(r1, 1));
        _mm_storeu_ps((float *)((char *)&out[6] + off), _mm256_extractf128_ps(r2, 1));
        _mm_storeu_ps((float *)((char *)&out[7] + off), _mm256_extractf128_ps(r3, 1));
    } else {
        float buf[4][8] __attribute__((aligned(32)));
        uint32_t k;
        _mm256_store_ps(buf[0], v->c[0]);
        _mm256_store_ps(buf[1], v->c[1]);
        _mm256_store_ps(buf[2], v->c[2]);
        _mm256_store_ps(buf[3], v->c[3]);
        for (k = 0; k < valid_n; k++) {
            float *dst = (float *)((char *)&out[k] + off);
            dst[0] = buf[0][k]; dst[1] = buf[1][k];
            dst[2] = buf[2][k]; dst[3] = buf[3][k];
        }
    }
}

#if defined(__AVX2__) && defined(__FMA__) && defined(_WIN64)

static const float k_vsh_jit_lit[8] __attribute__((aligned(32))) = {
    -0.0f, 1.0f, 0.001f, 0.0f, 5.42101e-20f, 1.884467e19f, INFINITY, 0.0f
};

#define JIT_SLAB_BYTES (1024u * 1024u)
static uint8_t *s_jit_slab;
static uint32_t s_jit_used;

typedef struct {
    uint8_t *p;
    uint8_t *end;
    int      ok;
} JitBuf;

static void jit_u8(JitBuf *j, uint8_t v)
{
    if (j->p < j->end) *j->p++ = v;
    else j->ok = 0;
}

static void jit_u32(JitBuf *j, uint32_t v)
{
    if (j->p + 4 <= j->end) { memcpy(j->p, &v, 4); j->p += 4; }
    else j->ok = 0;
}

static void jit_u64(JitBuf *j, uint64_t v)
{
    if (j->p + 8 <= j->end) { memcpy(j->p, &v, 8); j->p += 8; }
    else j->ok = 0;
}

static void jit_vex(JitBuf *j, int w, int r, int x, int b, int m, int l, int pp,
                    int vvvv, uint8_t op)
{
    uint32_t vvvv_enc = (vvvv == 15) ? 15u : ((uint32_t)(~vvvv) & 0xFu);
    jit_u8(j, 0xC4);
    jit_u8(j, (uint8_t)(((!(r & 8)) << 7) | ((!(x & 8)) << 6)
                        | ((!(b & 8)) << 5) | (m & 0x1F)));
    jit_u8(j, (uint8_t)(((w & 1) << 7) | (vvvv_enc << 3)
                        | ((l & 1) << 2) | (pp & 3)));
    jit_u8(j, op);
}

static void jit_modrm_disp(JitBuf *j, int reg, int base, int32_t disp)
{
    int rm = base & 7;
    if (disp == 0 && rm != 5) {
        jit_u8(j, (uint8_t)(((reg & 7) << 3) | rm));
        if (rm == 4) jit_u8(j, 0x24);
    } else if (disp >= -128 && disp <= 127) {
        jit_u8(j, (uint8_t)(0x40 | ((reg & 7) << 3) | rm));
        if (rm == 4) jit_u8(j, 0x24);
        jit_u8(j, (uint8_t)(int8_t)disp);
    } else {
        jit_u8(j, (uint8_t)(0x80 | ((reg & 7) << 3) | rm));
        if (rm == 4) jit_u8(j, 0x24);
        jit_u32(j, (uint32_t)disp);
    }
}

static void jit_modrm_sib_disp(JitBuf *j, int reg, int base, int idx, int scale, int32_t disp)
{
    int mod = (disp == 0) ? 0 : (disp >= -128 && disp <= 127 ? 1 : 2);
    jit_u8(j, (uint8_t)((mod << 6) | ((reg & 7) << 3) | 4));
    jit_u8(j, (uint8_t)(((scale & 3) << 6) | ((idx & 7) << 3) | (base & 7)));
    if (mod == 1) jit_u8(j, (uint8_t)(int8_t)disp);
    else if (mod == 2) jit_u32(j, (uint32_t)disp);
}

static void jit_vreg(JitBuf *j, int m, int l, int pp, int dst, int src1, int src2, uint8_t op)
{
    jit_vex(j, 0, dst, 0, src2, m, l, pp, src1, op);
    jit_u8(j, (uint8_t)(0xC0 | ((dst & 7) << 3) | (src2 & 7)));
}

static void jit_vmem_ld(JitBuf *j, int m, int pp, int dst, int base, int32_t disp, uint8_t op)
{
    jit_vex(j, 0, dst, 0, base, m, 1, pp, 15, op);
    jit_modrm_disp(j, dst, base, disp);
}

static void jit_vmem_st(JitBuf *j, int m, int pp, int src, int base, int32_t disp, uint8_t op)
{
    jit_vex(j, 0, src, 0, base, m, 1, pp, 15, op);
    jit_modrm_disp(j, src, base, disp);
}

static void jit_emit_load_comp(JitBuf *j, const DecSrc *d, int comp, int ymm_dst)
{
    uint32_t sw = d->sw[comp];
    if (d->mux == DEC_TEMP) {
        jit_vmem_ld(j, 1, 0, ymm_dst, 8, (int32_t)(d->idx * 128u + sw * 32u), 0x28);
    } else if (d->mux == DEC_INPUT) {
        jit_vmem_ld(j, 1, 0, ymm_dst, 1, (int32_t)(d->idx * 128u + sw * 32u), 0x28);
    } else if (d->cptr) {
        jit_vmem_ld(j, 2, 1, ymm_dst, 2, (int32_t)(d->c * 16u + sw * 4u), 0x18);
    } else {
        /* c[d->c + a0[k]]: fast broadcast when r11b != 0 (a0_same), loop fallback otherwise. */
        uint8_t *jz_slow, *j_done, *loop_top, *jae_fast, *jae_slow;
        /* test r11b, r11b */
        jit_u8(j, 0x45); jit_u8(j, 0x84); jit_u8(j, 0xDB);
        jit_u8(j, 0x74); jz_slow = j->p; jit_u8(j, 0);

        /* Fast: movsxd (%r9), %rax */
        jit_u8(j, 0x49); jit_u8(j, 0x63); jit_u8(j, 0x01);
        if (d->c) { jit_u8(j, 0x48); jit_u8(j, 0x05); jit_u32(j, (uint32_t)d->c); }
        jit_u8(j, 0x48); jit_u8(j, 0x3D); jit_u32(j, NV2A_VSH_CONSTANTS);
        jit_u8(j, 0x72); jae_fast = j->p; jit_u8(j, 0);
        jit_u8(j, 0x31); jit_u8(j, 0xC0); /* xor eax, eax */
        if (jae_fast >= j->end) j->ok = 0; else *jae_fast = (uint8_t)(j->p - (jae_fast + 1));
        jit_u8(j, 0x48); jit_u8(j, 0xC1); jit_u8(j, 0xE0); jit_u8(j, 0x04); /* shl rax, 4 */
        jit_vex(j, 0, ymm_dst, 0, 2, 2, 1, 1, 15, 0x18); /* vbroadcastss sw*4(%rdx,%rax,1) */
        jit_modrm_sib_disp(j, ymm_dst, 2, 0, 0, (int32_t)(sw * 4u));
        jit_u8(j, 0xEB); j_done = j->p; jit_u8(j, 0);

        /* Slow: loop k=0..7 using r8+2656 to save rcx and r8+2560 as aligned float[8] */
        if (jz_slow >= j->end) j->ok = 0; else *jz_slow = (uint8_t)(j->p - (jz_slow + 1));
        jit_u8(j, 0x49); jit_u8(j, 0x89); jit_u8(j, 0x88); jit_u32(j, 2656u); /* mov rcx, 2656(r8) */
        jit_u8(j, 0x31); jit_u8(j, 0xC9); /* xor ecx, ecx */
        loop_top = j->p;
        jit_u8(j, 0x49); jit_u8(j, 0x63); jit_u8(j, 0x04); jit_u8(j, 0x89); /* movsxd (%r9,%rcx,4), %rax */
        if (d->c) { jit_u8(j, 0x48); jit_u8(j, 0x05); jit_u32(j, (uint32_t)d->c); }
        jit_u8(j, 0x48); jit_u8(j, 0x3D); jit_u32(j, NV2A_VSH_CONSTANTS);
        jit_u8(j, 0x72); jae_slow = j->p; jit_u8(j, 0);
        jit_u8(j, 0x31); jit_u8(j, 0xC0);
        if (jae_slow >= j->end) j->ok = 0; else *jae_slow = (uint8_t)(j->p - (jae_slow + 1));
        jit_u8(j, 0x48); jit_u8(j, 0xC1); jit_u8(j, 0xE0); jit_u8(j, 0x04); /* shl rax, 4 */
        /* mov sw*4(%rdx,%rax,1), %eax */
        jit_u8(j, 0x8B);
        jit_modrm_sib_disp(j, 0, 2, 0, 0, (int32_t)(sw * 4u));
        /* mov %eax, 2560(%r8,%rcx,4) */
        jit_u8(j, 0x41); jit_u8(j, 0x89);
        jit_modrm_sib_disp(j, 0, 8, 1, 2, 2560);
        /* inc ecx; cmp 8, ecx; jl loop_top */
        jit_u8(j, 0xFF); jit_u8(j, 0xC1);
        jit_u8(j, 0x83); jit_u8(j, 0xF9); jit_u8(j, 8);
        jit_u8(j, 0x7C); jit_u8(j, (uint8_t)(int8_t)(loop_top - (j->p + 1)));
        /* restore rcx and load ymm_dst */
        jit_u8(j, 0x49); jit_u8(j, 0x8B); jit_u8(j, 0x88); jit_u32(j, 2656u);
        jit_vmem_ld(j, 1, 0, ymm_dst, 8, 2560, 0x28);

        if (j_done >= j->end) j->ok = 0; else *j_done = (uint8_t)(j->p - (j_done + 1));
    }
    if (d->neg) {
        jit_vmem_ld(j, 2, 1, 5, 10, 0, 0x18); /* vbroadcastss -0.0f(%r10), ymm5 */
        jit_vreg(j, 1, 1, 0, ymm_dst, ymm_dst, 5, 0x57); /* vxorps */
    }
}

static int jit_ins_aliases_src(const DecIns *d, uint32_t dst_idx)
{
    int k;
    if (dst_idx == DEC_NO_DST)
        return 0;
    for (k = 0; k < 3; k++) {
        if ((d->reads & (1u << k)) && d->src[k].mux == DEC_TEMP && d->src[k].idx == dst_idx)
            return 1;
    }
    return 0;
}

static void jit_emit_alu_comp(JitBuf *j, uint32_t mac, int k)
{
    switch (mac) {
    case 1: jit_vreg(j, 1, 1, 0, 3, 15, 0, 0x28); break; /* ymm3 = a */
    case 2: jit_vreg(j, 1, 1, 0, 3, 0, 1, 0x59); break;  /* a * b */
    case 3: jit_vreg(j, 1, 1, 0, 3, 0, 2, 0x58); break;  /* a + c */
    case 4:
        jit_vreg(j, 1, 1, 0, 3, 15, 2, 0x28);            /* ymm3 = c */
        jit_vreg(j, 2, 1, 1, 3, 0, 1, 0xB8);             /* vfmadd231ps a*b + c */
        break;
    case 8: /* DST */
        if (k == 0) jit_vmem_ld(j, 2, 1, 3, 10, 4, 0x18);
        else if (k == 1) jit_vreg(j, 1, 1, 0, 3, 0, 1, 0x59);
        else if (k == 2) jit_vreg(j, 1, 1, 0, 3, 15, 0, 0x28);
        else jit_vreg(j, 1, 1, 0, 3, 15, 1, 0x28);
        break;
    case 9: /* MIN: blendv(b, a, a < b) */
        jit_vreg(j, 1, 1, 0, 3, 0, 1, 0xC2); jit_u8(j, 17);
        jit_vreg(j, 3, 1, 1, 3, 1, 0, 0x4A); jit_u8(j, 3 << 4);
        break;
    case 10: /* MAX: blendv(b, a, a >= b) */
        jit_vreg(j, 1, 1, 0, 3, 0, 1, 0xC2); jit_u8(j, 13);
        jit_vreg(j, 3, 1, 1, 3, 1, 0, 0x4A); jit_u8(j, 3 << 4);
        break;
    case 11: /* SLT */
        jit_vreg(j, 1, 1, 0, 3, 0, 1, 0xC2); jit_u8(j, 17);
        jit_vmem_ld(j, 2, 1, 5, 10, 4, 0x18);
        jit_vreg(j, 1, 1, 0, 3, 3, 5, 0x54);
        break;
    case 12: /* SGE */
        jit_vreg(j, 1, 1, 0, 3, 0, 1, 0xC2); jit_u8(j, 13);
        jit_vmem_ld(j, 2, 1, 5, 10, 4, 0x18);
        jit_vreg(j, 1, 1, 0, 3, 3, 5, 0x54);
        break;
    }
}

static VshJitFn vsh_jit_compile(const DecProgEntry *e)
{
    static int env_checked = -1, env_on = 1;
    JitBuf j;
    uint32_t i;
    int32_t has_arl = 0;

    if (env_checked < 0) {
        const char *v = getenv("RECOMP_VSH_JIT");
        env_on = !(v && v[0] == '0');
        env_checked = 1;
    }
    if (!env_on || !e->has_final)
        return NULL;
    for (i = 0; i < e->count; i++) {
        if (e->ins[i].ilu > 4u)
            return NULL;
        if (e->ins[i].mac == 13u)
            has_arl = 1;
    }
    if (!s_jit_slab) {
        s_jit_slab = (uint8_t *)VirtualAlloc(NULL, JIT_SLAB_BYTES,
                                             MEM_COMMIT | MEM_RESERVE,
                                             PAGE_EXECUTE_READWRITE);
        if (!s_jit_slab)
            return NULL;
        s_jit_used = 0;
    }
    if (s_jit_used + 32768u > JIT_SLAB_BYTES)
        return NULL;

    uint32_t align_off = (s_jit_used + 15u) & ~15u;
    j.p = s_jit_slab + align_off;
    j.end = s_jit_slab + JIT_SLAB_BYTES;
    j.ok = 1;

    /* movabs $k_vsh_jit_lit, %r10 ; mov $1, %r11d */
    jit_u8(&j, 0x49); jit_u8(&j, 0xBA); jit_u64(&j, (uint64_t)(uintptr_t)k_vsh_jit_lit);
    if (has_arl) {
        jit_u8(&j, 0x41); jit_u8(&j, 0xBB); jit_u32(&j, 1u);
    }

    for (i = 0; i < e->count && j.ok; i++) {
        const DecIns *d = &e->ins[i];
        uint32_t mw_mac = (d->mac_dst != DEC_NO_DST ? d->mac_mask : 0u)
                        | (d->omask && d->to_o && d->to_o_idx != DEC_NO_DST && !d->from_ilu ? d->omask : 0u);
        uint32_t mw_ilu = (d->ilu_dst != DEC_NO_DST ? d->ilu_mask : 0u)
                        | (d->omask && d->to_o && d->to_o_idx != DEC_NO_DST && d->from_ilu ? d->omask : 0u);
        int dot = (d->mac >= 5 && d->mac <= 7);

        if (d->mac == 13) { /* ARL: a0[0..7] = floor(a.x + 0.001) */
            jit_emit_load_comp(&j, &d->src[0], 0, 0);
            jit_vmem_ld(&j, 2, 1, 1, 10, 8, 0x18);          /* 0.001f */
            jit_vreg(&j, 1, 1, 0, 0, 0, 1, 0x58);           /* vaddps */
            jit_vex(&j, 0, 0, 0, 0, 3, 1, 1, 15, 0x08);     /* vroundps floor (9) */
            jit_u8(&j, 0xC0); jit_u8(&j, 0x09);
            jit_vreg(&j, 1, 1, 2, 0, 15, 0, 0x5B);          /* vcvttps2dq */
            jit_vex(&j, 0, 0, 0, 9, 1, 1, 2, 15, 0x7F);     /* vmovdqu (%r9), ymm0 */
            jit_modrm_disp(&j, 0, 9, 0);
            /* r11b = (all 8 lanes == a0[0]) */
            jit_vex(&j, 0, 1, 0, 9, 2, 1, 1, 15, 0x58);     /* vpbroadcastd (%r9), ymm1 */
            jit_modrm_disp(&j, 1, 9, 0);
            jit_vreg(&j, 1, 1, 1, 1, 0, 1, 0x76);           /* vpcmpeqd */
            jit_vreg(&j, 1, 1, 1, 0, 15, 1, 0xD7);          /* vpmovmskb %ymm1, %eax */
            jit_u8(&j, 0x83); jit_u8(&j, 0xF8); jit_u8(&j, 0xFF);
            jit_u8(&j, 0x41); jit_u8(&j, 0x0F); jit_u8(&j, 0x94); jit_u8(&j, 0xC3);
        } else if (dot && (mw_mac || !d->ilu)) {
            int max_c = (d->mac == 7) ? 3 : 2;
            int k;
            for (k = 0; k <= max_c; k++) {
                jit_emit_load_comp(&j, &d->src[0], k, 0);
                jit_emit_load_comp(&j, &d->src[1], k, 1);
                if (k == 0)
                    jit_vreg(&j, 1, 1, 0, 3, 0, 1, 0x59);
                else
                    jit_vreg(&j, 2, 1, 1, 3, 0, 1, 0xB8);
            }
            if (d->mac == 6) {
                jit_emit_load_comp(&j, &d->src[1], 3, 1);
                jit_vreg(&j, 1, 1, 0, 3, 3, 1, 0x58);
            }
        }

        if (d->ilu >= 2 && d->ilu <= 4 && mw_ilu) {
            jit_emit_load_comp(&j, &d->src[2], 0, 2);       /* c.x -> ymm2 */
            if (d->ilu == 2) { /* RCP */
                jit_vmem_ld(&j, 2, 1, 4, 10, 4, 0x18);
                jit_vreg(&j, 1, 1, 0, 4, 4, 2, 0x5E);       /* 1.0 / x */
                jit_vreg(&j, 1, 1, 0, 5, 0, 0, 0x57);       /* z = 0 */
                jit_vreg(&j, 1, 1, 0, 5, 2, 5, 0xC2); jit_u8(&j, 0); /* x == 0 */
                jit_vmem_ld(&j, 2, 1, 0, 10, 24, 0x18);     /* +INF */
                jit_vreg(&j, 3, 1, 1, 4, 4, 0, 0x4A); jit_u8(&j, 5 << 4);
            } else if (d->ilu == 3) { /* RCC */
                jit_vmem_ld(&j, 2, 1, 4, 10, 4, 0x18);
                jit_vreg(&j, 1, 1, 0, 4, 4, 2, 0x5E);       /* f = 1/x */
                jit_vmem_ld(&j, 2, 1, 5, 10, 0, 0x18);      /* -0.0 */
                jit_vreg(&j, 1, 1, 0, 0, 4, 5, 0x54);       /* sgn = f & -0.0 */
                jit_vreg(&j, 1, 1, 0, 1, 5, 4, 0x55);       /* af = (~-0.0) & f */
                jit_vmem_ld(&j, 2, 1, 5, 10, 16, 0x18);     /* lo */
                jit_vreg(&j, 1, 1, 0, 1, 1, 5, 0x5F);       /* max */
                jit_vmem_ld(&j, 2, 1, 5, 10, 20, 0x18);     /* hi */
                jit_vreg(&j, 1, 1, 0, 1, 1, 5, 0x5D);       /* min */
                jit_vreg(&j, 1, 1, 0, 1, 1, 0, 0x56);       /* clamped = af | sgn */
                jit_vreg(&j, 1, 1, 0, 5, 4, 4, 0xC2); jit_u8(&j, 7); /* ord */
                jit_vreg(&j, 3, 1, 1, 4, 4, 1, 0x4A); jit_u8(&j, 5 << 4);
            } else { /* RSQ */
                jit_vmem_ld(&j, 2, 1, 5, 10, 0, 0x18);      /* -0.0 */
                jit_vreg(&j, 1, 1, 0, 0, 5, 2, 0x55);       /* |c.x| */
                jit_vreg(&j, 1, 1, 0, 0, 15, 0, 0x51);      /* vsqrtps */
                jit_vmem_ld(&j, 2, 1, 4, 10, 4, 0x18);      /* 1.0 */
                jit_vreg(&j, 1, 1, 0, 4, 4, 0, 0x5E);       /* 1.0 / sqrt */
            }
        }

        if (dot) {
            int k;
            for (k = 0; k < 4; k++) {
                uint32_t bit = 8u >> k;
                if ((d->mac_mask & bit) && d->mac_dst != DEC_NO_DST)
                    jit_vmem_st(&j, 1, 0, 3, 8, (int32_t)(d->mac_dst * 128u + k * 32u), 0x29);
                if (d->ilu == 1 && ((d->ilu_mask & bit) && d->ilu_dst != DEC_NO_DST)) {
                    jit_emit_load_comp(&j, &d->src[2], k, 4);
                    jit_vmem_st(&j, 1, 0, 4, 8, (int32_t)(d->ilu_dst * 128u + k * 32u), 0x29);
                } else if (d->ilu >= 2 && ((d->ilu_mask & bit) && d->ilu_dst != DEC_NO_DST)) {
                    jit_vmem_st(&j, 1, 0, 4, 8, (int32_t)(d->ilu_dst * 128u + k * 32u), 0x29);
                }
                if ((d->omask & bit) && d->to_o && d->to_o_idx != DEC_NO_DST) {
                    if (d->from_ilu && d->ilu == 1) {
                        jit_emit_load_comp(&j, &d->src[2], k, 4);
                        jit_vmem_st(&j, 1, 0, 4, 8, (int32_t)(d->to_o_idx * 128u + k * 32u), 0x29);
                    } else {
                        jit_vmem_st(&j, 1, 0, d->from_ilu ? 4 : 3, 8,
                                    (int32_t)(d->to_o_idx * 128u + k * 32u), 0x29);
                    }
                }
            }
        } else {
            /* Component-wise: check if any write aliases an active temp read before overwriting! */
            int alias = jit_ins_aliases_src(d, d->mac_mask ? d->mac_dst : DEC_NO_DST)
                     || jit_ins_aliases_src(d, d->ilu_mask ? d->ilu_dst : DEC_NO_DST)
                     || jit_ins_aliases_src(d, (d->omask && d->to_o) ? d->to_o_idx : DEC_NO_DST)
                     || ((d->mac_mask && d->ilu_mask && d->mac_dst == d->ilu_dst) && d->ilu == 1);
            uint32_t any_mask = mw_mac | mw_ilu;
            int k;
            for (k = 0; k < 4; k++) {
                uint32_t bit = 8u >> k;
                if (!(any_mask & bit))
                    continue;
                if ((mw_mac & bit) && d->mac >= 1 && d->mac <= 12) {
                    if (d->mac == 8) {
                        if (k == 1) { jit_emit_load_comp(&j, &d->src[0], 1, 0); jit_emit_load_comp(&j, &d->src[1], 1, 1); }
                        else if (k == 2) jit_emit_load_comp(&j, &d->src[0], 2, 0);
                        else if (k == 3) jit_emit_load_comp(&j, &d->src[1], 3, 1);
                    } else {
                        if (d->reads & 1u) jit_emit_load_comp(&j, &d->src[0], k, 0);
                        if (d->reads & 2u) jit_emit_load_comp(&j, &d->src[1], k, 1);
                        if (d->reads & 4u) jit_emit_load_comp(&j, &d->src[2], k, 2);
                    }
                    jit_emit_alu_comp(&j, d->mac, k);
                    if (alias) {
                        jit_vmem_st(&j, 1, 0, 3, 8, (int32_t)(20u * 128u + k * 32u), 0x29);
                    } else {
                        if ((d->mac_mask & bit) && d->mac_dst != DEC_NO_DST)
                            jit_vmem_st(&j, 1, 0, 3, 8, (int32_t)(d->mac_dst * 128u + k * 32u), 0x29);
                        if ((d->omask & bit) && d->to_o && d->to_o_idx != DEC_NO_DST && !d->from_ilu)
                            jit_vmem_st(&j, 1, 0, 3, 8, (int32_t)(d->to_o_idx * 128u + k * 32u), 0x29);
                    }
                }
                if ((mw_ilu & bit) && d->ilu) {
                    if (d->ilu == 1)
                        jit_emit_load_comp(&j, &d->src[2], k, 4);
                    if (alias) {
                        jit_vmem_st(&j, 1, 0, 4, 8, (int32_t)(20u * 128u + k * 32u + 128u), 0x29);
                    } else {
                        if ((d->ilu_mask & bit) && d->ilu_dst != DEC_NO_DST)
                            jit_vmem_st(&j, 1, 0, 4, 8, (int32_t)(d->ilu_dst * 128u + k * 32u), 0x29);
                        if ((d->omask & bit) && d->to_o && d->to_o_idx != DEC_NO_DST && d->from_ilu)
                            jit_vmem_st(&j, 1, 0, 4, 8, (int32_t)(d->to_o_idx * 128u + k * 32u), 0x29);
                    }
                }
            }
            if (alias) {
                for (k = 0; k < 4; k++) {
                    uint32_t bit = 8u >> k;
                    if (mw_mac & bit) {
                        jit_vmem_ld(&j, 1, 0, 3, 8, (int32_t)(20u * 128u + k * 32u), 0x28);
                        if ((d->mac_mask & bit) && d->mac_dst != DEC_NO_DST)
                            jit_vmem_st(&j, 1, 0, 3, 8, (int32_t)(d->mac_dst * 128u + k * 32u), 0x29);
                        if ((d->omask & bit) && d->to_o && d->to_o_idx != DEC_NO_DST && !d->from_ilu)
                            jit_vmem_st(&j, 1, 0, 3, 8, (int32_t)(d->to_o_idx * 128u + k * 32u), 0x29);
                    }
                    if (mw_ilu & bit) {
                        jit_vmem_ld(&j, 1, 0, 4, 8, (int32_t)(20u * 128u + k * 32u + 128u), 0x28);
                        if ((d->ilu_mask & bit) && d->ilu_dst != DEC_NO_DST)
                            jit_vmem_st(&j, 1, 0, 4, 8, (int32_t)(d->ilu_dst * 128u + k * 32u), 0x29);
                        if ((d->omask & bit) && d->to_o && d->to_o_idx != DEC_NO_DST && d->from_ilu)
                            jit_vmem_st(&j, 1, 0, 4, 8, (int32_t)(d->to_o_idx * 128u + k * 32u), 0x29);
                    }
                }
            }
        }
        if (d->final)
            break;
    }

    jit_u8(&j, 0xC5); jit_u8(&j, 0xF8); jit_u8(&j, 0x77); /* vzeroupper */
    jit_u8(&j, 0xC3);                                     /* ret */
    if (!j.ok)
        return NULL;
    s_jit_used = (uint32_t)(j.p - s_jit_slab);
    FlushInstructionCache(GetCurrentProcess(), s_jit_slab + align_off, (SIZE_T)(j.p - (s_jit_slab + align_off)));
    return (VshJitFn)(void *)(s_jit_slab + align_off);
}

#else
static VshJitFn vsh_jit_compile(const DecProgEntry *e) { (void)e; return NULL; }
#endif /* __AVX2__ && __FMA__ && _WIN64 */

int nv2a_vsh_run_soa8(const float in8[NV2A_VSH_INPUTS][4][8], uint32_t valid_n,
                      float aa_sx, float aa_sy, Nv2aVshOutput *out)
{
    VshVec8 regs[22] __attribute__((aligned(32))); /* 20..21 scratch for JIT */
    int32_t a0[8] __attribute__((aligned(32))) = {0};
    int a0_same = 1;
    const __m256 z = _mm256_setzero_ps();
    const __m256 one = _mm256_set1_ps(1.0f);
    uint32_t i;

    if (!s_dec_has_final)
        return 0;
    for (i = 0; i < 12; i++) {
        regs[i].c[0] = z; regs[i].c[1] = z; regs[i].c[2] = z; regs[i].c[3] = z;
    }
    regs[12].c[0] = z; regs[12].c[1] = z; regs[12].c[2] = z; regs[12].c[3] = one;
    regs[13] = regs[12];
    regs[14] = regs[12];
    regs[15].c[0] = z; regs[15].c[1] = z; regs[15].c[2] = z; regs[15].c[3] = z;
    regs[16] = regs[17] = regs[18] = regs[19] = regs[12];

    if (s_dec_cur->jit_fn) {
        s_dec_cur->jit_fn((const float *)in8, (const float (*)[4])s_const,
                          (float *)regs, a0);
        i = s_dec_count - 1u;
    } else {
        for (i = 0; i < s_dec_count; i++) {
            const DecIns *d = &s_dec[i];
            VshVec8 a, b, c, mres, ires;

            if (d->reads & 1u) dec_read_soa8(&d->src[0], in8, regs, a0, a0_same, &a);
            if (d->reads & 2u) dec_read_soa8(&d->src[1], in8, regs, a0, a0_same, &b);
            if (d->reads & 4u) dec_read_soa8(&d->src[2], in8, regs, a0, a0_same, &c);
            if (d->mac)
                run_mac_soa8(d->mac, &a, &b, &c, a0, &a0_same, &mres);
            if (d->ilu)
                run_ilu_soa8(d->ilu, &c, &ires);
            if (d->mac_mask && d->mac_dst != DEC_NO_DST)
                write_masked_soa8(&regs[d->mac_dst], &mres, d->mac_mask);
            if (d->ilu_mask && d->ilu_dst != DEC_NO_DST)
                write_masked_soa8(&regs[d->ilu_dst], &ires, d->ilu_mask);
            if (d->omask && d->to_o && d->to_o_idx != DEC_NO_DST) {
                const VshVec8 *src = d->from_ilu ? &ires : &mres;
                write_masked_soa8(&regs[d->to_o_idx], src, d->omask);
            }
            if (d->final)
                break;
        }
    }
    if (i < s_dec_count && s_dec[i].final) {
        const __m128 w1s = _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f);
        const __m128 zs = _mm_setzero_ps();
        uint32_t k;

        regs[12].c[0] = _mm256_mul_ps(regs[12].c[0], _mm256_set1_ps(aa_sx));
        regs[12].c[1] = _mm256_mul_ps(regs[12].c[1], _mm256_set1_ps(aa_sy));
        {
            __m256 w = regs[12].c[3];
            __m256i wi = _mm256_castps_si256(w);
            __m256i fix = _mm256_or_si256(
                _mm256_cmpeq_epi32(wi, _mm256_setzero_si256()),
                _mm256_cmpeq_epi32(wi, _mm256_set1_epi32(0x7F800000)));
            regs[12].c[3] = _mm256_blendv_ps(w, one, _mm256_castsi256_ps(fix));
        }
        store_soa8_vec4(out, offsetof(Nv2aVshOutput, pos), valid_n, &regs[12]);

        if (s_dec_out_mask & (1u << 3)) {
            for (k = 0; k < 4; k++)
                regs[13].c[k] = _mm256_min_ps(_mm256_max_ps(regs[13].c[k], z), one);
            store_soa8_vec4(out, offsetof(Nv2aVshOutput, d0), valid_n, &regs[13]);
        } else {
            for (k = 0; k < valid_n; k++) _mm_storeu_ps(out[k].d0, w1s);
        }
        if (s_dec_out_mask & (1u << 4)) {
            for (k = 0; k < 4; k++)
                regs[14].c[k] = _mm256_min_ps(_mm256_max_ps(regs[14].c[k], z), one);
            store_soa8_vec4(out, offsetof(Nv2aVshOutput, d1), valid_n, &regs[14]);
        } else {
            for (k = 0; k < valid_n; k++) _mm_storeu_ps(out[k].d1, w1s);
        }
        if (s_dec_out_mask & (1u << 5))
            store_soa8_vec4(out, offsetof(Nv2aVshOutput, fog), valid_n, &regs[15]);
        else
            for (k = 0; k < valid_n; k++) _mm_storeu_ps(out[k].fog, zs);

        if (s_dec_out_mask & (1u << 9))
            store_soa8_vec4(out, offsetof(Nv2aVshOutput, tex[0]), valid_n, &regs[16]);
        else
            for (k = 0; k < valid_n; k++) _mm_storeu_ps(out[k].tex[0], w1s);

        if (s_dec_out_mask & (1u << 10))
            store_soa8_vec4(out, offsetof(Nv2aVshOutput, tex[1]), valid_n, &regs[17]);
        else
            for (k = 0; k < valid_n; k++) _mm_storeu_ps(out[k].tex[1], w1s);

        if (s_dec_out_mask & (1u << 11))
            store_soa8_vec4(out, offsetof(Nv2aVshOutput, tex[2]), valid_n, &regs[18]);
        else
            for (k = 0; k < valid_n; k++) _mm_storeu_ps(out[k].tex[2], w1s);

        if (s_dec_out_mask & (1u << 12))
            store_soa8_vec4(out, offsetof(Nv2aVshOutput, tex[3]), valid_n, &regs[19]);
        else
            for (k = 0; k < valid_n; k++) _mm_storeu_ps(out[k].tex[3], w1s);
        return 1;
    }
    return 0;
}

#else

int nv2a_vsh_run_soa8(const float in8[NV2A_VSH_INPUTS][4][8], uint32_t valid_n,
                      float aa_sx, float aa_sy, Nv2aVshOutput *out)
{
    float tmp[NV2A_VSH_INPUTS][4];
    uint32_t k, a;
    for (k = 0; k < valid_n; k++) {
        for (a = 0; a < NV2A_VSH_INPUTS; a++) {
            tmp[a][0] = in8[a][0][k]; tmp[a][1] = in8[a][1][k];
            tmp[a][2] = in8[a][2][k]; tmp[a][3] = in8[a][3][k];
        }
        if (!nv2a_vsh_run((const float (*)[4])tmp, &out[k]))
            return 0;
        if ((out[k].pos[3] == 0.0f || isinf(out[k].pos[3])) && !signbit(out[k].pos[3]))
            out[k].pos[3] = 1.0f;
        out[k].pos[0] *= aa_sx;
        out[k].pos[1] *= aa_sy;
    }
    return 1;
}

#endif

int nv2a_vsh_run(const float in[NV2A_VSH_INPUTS][4], Nv2aVshOutput *out)
{
    int mode = vsh_exec_mode();
    if (mode == 1)
        return vsh_run_decoded(in, out);
    if (mode == 2 && !s_cxt_write) {
        /* A program that writes c[] would write it twice; those run once. */
        static unsigned long long checked;
        static unsigned told;
        Nv2aVshOutput ref;
        int r1 = vsh_run_fields(in, &ref);
        int r2 = vsh_run_decoded(in, out);

        if (r1 != r2 || (r1 && memcmp(&ref, out, sizeof ref) != 0)) {
            if (told++ < 16)
                fprintf(stderr, "[VSH-CHECK] decoded run differs (fields %d,"
                        " decoded %d): pos %g %g %g %g vs %g %g %g %g\n",
                        r1, r2, ref.pos[0], ref.pos[1], ref.pos[2], ref.pos[3],
                        out->pos[0], out->pos[1], out->pos[2], out->pos[3]);
            *out = ref;
            return r1;
        }
        ++checked;
        if ((checked & (checked - 1)) == 0 && checked >= 1024)
            fprintf(stderr, "[VSH-CHECK] %llu runs identical\n", checked);
        return r2;
    }
    return vsh_run_fields(in, out);
}

static int vsh_run_fields(const float in[NV2A_VSH_INPUTS][4], Nv2aVshOutput *out)
{
    static int dump = -1;
    static uint32_t dumped[16];
    static int ndumped;
    vec4 temp[12], opos;
    float outregs[13][4];
    int a0 = 0;
    uint32_t s;

    if (dump < 0)
        dump = getenv("RECOMP_VSH_DUMP") != NULL;
    if (dump && ndumped < 16) {
        /* By content: titles reload different programs into the same slot. */
        uint32_t h = 2166136261u, t;
        int i, seen = 0;
        for (t = s_start_slot; t < NV2A_VSH_SLOTS; t++) {
            for (i = 0; i < 4; i++)
                h = (h ^ s_program[t][i]) * 16777619u;
            if (field(s_program[t], 3, 0, 1))
                break;
        }
        for (i = 0; i < ndumped; i++)
            if (dumped[i] == h) seen = 1;
        if (!seen) {
            dumped[ndumped++] = h;
            dump_program(s_start_slot);
        }
    }

    vsh_init_regs(temp, &opos, outregs);

    for (s = s_start_slot; s < NV2A_VSH_SLOTS; s++) {
        const uint32_t *ins = s_program[s];
        uint32_t mac = field(ins, 1, 21, 4), ilu = field(ins, 1, 25, 3);
        uint32_t mac_mask = field(ins, 3, 24, 4), ilu_mask = field(ins, 3, 16, 4);
        uint32_t tdst = field(ins, 3, 20, 4);
        uint32_t omask = field(ins, 3, 12, 4), oaddr = field(ins, 3, 3, 8);
        vec4 a = read_src(ins, 0, in, temp, &opos, a0);
        vec4 b = read_src(ins, 1, in, temp, &opos, a0);
        vec4 c = read_src(ins, 2, in, temp, &opos, a0);
        vec4 mres = {{0, 0, 0, 0}}, ires = {{0, 0, 0, 0}};

        if (mac)
            mres = run_mac(mac, a, b, c, &a0);
        if (ilu)
            ires = run_ilu(ilu, c);

        if (mac && mac != 13 && mac_mask) {
            float *d = tdst == 12 ? opos.v : (tdst < 12 ? temp[tdst].v : NULL);
            if (d) write_masked(d, &mres, mac_mask);
        }
        if (ilu && ilu_mask) {
            /* Paired with any MAC op, the ILU can only write R1 -- even when
             * the MAC half writes no temp at all. The D3D epilogue is exactly
             * that: `mul o[0].xyz` beside `rcc R1.x`, then `mad` with R1.x.
             * Sending the rcc to the temp field (R7 there) left R1.x at 0 and
             * put every vertex of every 3D batch at c[59]. */
            uint32_t it = mac ? 1u : tdst;
            float *d = it == 12 ? opos.v : (it < 12 ? temp[it].v : NULL);
            if (d) write_masked(d, &ires, ilu_mask);
        }
        if (omask) {
            const vec4 *src = field(ins, 3, 2, 1) ? &ires : &mres;
            if (!field(ins, 3, 11, 1)) {                  /* to c[] */
                if (s_cxt_write && oaddr < NV2A_VSH_CONSTANTS)
                    write_masked(s_const[oaddr], src, omask);
            } else if (oaddr == 0) {
                write_masked(opos.v, src, omask);
            } else if (oaddr < 13) {
                write_masked(outregs[oaddr], src, omask);
            }
        }
        if (field(ins, 3, 0, 1)) {
            vsh_finish(out, &opos, outregs);
            return 1;
        }
    }
    return 0;
}
