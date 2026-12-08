/**
 * NV2A register combiners. See nv2a_combiner.h.
 *
 * Register numbers (an input or output byte's low nibble):
 *   0 zero/discard  1 c0  2 c1  3 fog  4 v0  5 v1  8-11 t0-t3  12 r0  13 r1
 *   14 v1+r0 sum and 15 E*F product (final combiner only)
 * An input byte is reg | alpha<<4 | mapping<<5. In the RGB portion the alpha
 * bit replicates .a; in the alpha portion it picks .a over .b.
 */
#include "nv2a_combiner.h"

#include <string.h>

void nv2a_rc_unpack(uint32_t c, float o[4])
{
    nv2a_rc_unpack_fast(c, o);
}

static void rc_mark_reg(uint32_t byte, Nv2aRcPrepared *p)
{
    uint32_t reg = byte & 0xFu;
    if (reg == NV2A_RC_R_FOG)
        p->need_fog = 1;
    else if (reg == NV2A_RC_R_V0)
        p->need_v0 = 1;
    else if (reg == NV2A_RC_R_V1 || reg == NV2A_RC_R_SUM)
        p->need_v1 = 1;
    else if (reg >= NV2A_RC_R_T0 && reg <= NV2A_RC_R_T0 + 3)
        p->need_t_mask |= (uint8_t)(1u << (reg - NV2A_RC_R_T0));
}

void nv2a_rc_prepare(const Nv2aCombiner *rc, Nv2aRcPrepared *p)
{
    uint32_t n = rc->control & 0xFFu, flags = rc->control >> 8, s;

    p->rc = *rc;
    p->n_active = 0;
    p->need_v0 = 0;
    p->need_v1 = 0;
    p->need_fog = 0;
    p->need_t_mask = (rc->stage_program & 0x1Fu) ? 1u : 0u;
    p->fast_kind = NV2A_RC_FAST_GENERIC;
    p->mux_tex = 0;
    p->simple_final = (rc->final0 == 0x0000000Cu && rc->final1 == 0x00001C80u);

    if (n > 8)
        n = 8;

    for (s = 0; s < n; s++) {
        uint32_t ocw = rc->color_ocw[s], aocw = rc->alpha_ocw[s];
        int need_rgb = (ocw & 0x0FFFu) != 0;
        int need_alp = (aocw & 0x0FFFu) != 0;
        if (!need_rgb && !need_alp)
            continue;
        p->active_stages[p->n_active++] = (uint8_t)s;
        if (need_rgb) {
            uint32_t icw = rc->color_icw[s];
            rc_mark_reg(icw >> 24, p);
            rc_mark_reg(icw >> 16, p);
            rc_mark_reg(icw >>  8, p);
            rc_mark_reg(icw,       p);
        }
        if (need_alp) {
            uint32_t aicw = rc->alpha_icw[s];
            rc_mark_reg(aicw >> 24, p);
            rc_mark_reg(aicw >> 16, p);
            rc_mark_reg(aicw >>  8, p);
            rc_mark_reg(aicw,       p);
        }
    }

    if (flags & 0x010u) {
        for (s = 0; s < n; s++)
            nv2a_rc_unpack_fast(rc->factor0[s], p->c0[s]);
    } else {
        nv2a_rc_unpack_fast(rc->factor0[0], p->c0[0]);
    }
    if (flags & 0x100u) {
        for (s = 0; s < n; s++)
            nv2a_rc_unpack_fast(rc->factor1[s], p->c1[s]);
    } else {
        nv2a_rc_unpack_fast(rc->factor1[0], p->c1[0]);
    }

    if (rc->final0 || rc->final1) {
        nv2a_rc_unpack_fast(rc->final_c0, p->fc0);
        nv2a_rc_unpack_fast(rc->final_c1, p->fc1);
        rc_mark_reg(rc->final0 >> 24, p);
        rc_mark_reg(rc->final0 >> 16, p);
        rc_mark_reg(rc->final0 >>  8, p);
        rc_mark_reg(rc->final0,       p);
        rc_mark_reg(rc->final1 >> 24, p);
        rc_mark_reg(rc->final1 >> 16, p);
        rc_mark_reg(rc->final1 >>  8, p);
    }

    if (nv2a_rc_is_mod_copy(rc)) {
        p->fast_kind = NV2A_RC_FAST_MOD_COPY;
    } else if (rc->control == 0x00011104u && p->simple_final &&
               (rc->color_ocw[0] & 0x0FFFu) == 0u &&
               (rc->alpha_icw[0] & 0xFCF0FFFFu) == 0xD8301010u &&
               rc->alpha_ocw[0] == 0x000000C0u &&
               rc->color_icw[1] == 0xC220C120u &&
               rc->color_ocw[1] == 0x00004D00u &&
               rc->color_icw[2] == 0xC8CD0000u &&
               rc->color_ocw[2] == 0x000000D0u &&
               rc->color_icw[3] == 0xC4CD0000u &&
               rc->color_ocw[3] == 0x000000C0u &&
               (rc->alpha_ocw[1] & 0x0FFFu) == 0u &&
               (rc->alpha_ocw[2] & 0x0FFFu) == 0u &&
               (rc->alpha_ocw[3] & 0x0FFFu) == 0u) {
        uint32_t treg = (rc->alpha_icw[0] >> 24) & 0x0Fu;
        if (treg >= NV2A_RC_R_T0 && treg <= NV2A_RC_R_T0 + 3) {
            p->fast_kind = NV2A_RC_FAST_WHACKED_4STAGE;
            p->mux_tex = (uint8_t)(treg - NV2A_RC_R_T0);
        }
    }
}

void nv2a_rc_eval(const Nv2aCombiner *rc, const float v0[4],
                  const float v1[4], const float fog[4],
                  const float t[4][4], float out[4])
{
    Nv2aRcPrepared p;
    if (nv2a_rc_is_mod_copy(rc)) {
        nv2a_rc_eval_mod_copy(rc, v0, fog, t, out);
        return;
    }
    nv2a_rc_prepare(rc, &p);
    nv2a_rc_eval_prepared(&p, v0, v1, fog, t, out);
}

#ifdef NV2A_RC_TEST
/* Independent interpreter entry for differential tests and microbenchmarks;
 * it is absent from production builds. */
void nv2a_rc_eval_generic(const Nv2aCombiner *rc, const float v0[4],
                          const float v1[4], const float fog[4],
                          const float t[4][4], float out[4])
{
    Nv2aRcPrepared p;
    nv2a_rc_prepare(rc, &p);
    p.fast_kind = NV2A_RC_FAST_GENERIC;
    nv2a_rc_eval_prepared(&p, v0, v1, fog, t, out);
}
#endif
