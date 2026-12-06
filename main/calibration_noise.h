/* C5VRX by Twotoz and contributors: exact shared filter-measurement math.
 * No prior DC calibration is required; failed copies contribute no samples. */
#pragma once
#include <string.h>
#include "dsp.h"
typedef struct {
    float psd[DSP_FFT_N];
    unsigned got, env_sum;
    unsigned rails, lo_i, hi_i, lo_q, hi_q;
} cal_noise_t;
static inline void cal_noise_add(cal_noise_t *a, const uint8_t *s, size_t n)
{
    if (!s || n != 256u) return;
    for (unsigned i = 0; i < 4u; ++i) dsp_psd_accumulate(s + i * DSP_FFT_N, a->psd);
    a->env_sum += dsp_envelope_ratio_x100(s, n);
    for (size_t k = 0; k < n; ++k) {
        const int i = dsp_i(s[k]), q = dsp_q(s[k]);
        a->lo_i += i == -8;
        a->hi_i += i == 7;
        a->lo_q += q == -8;
        a->hi_q += q == 7;
        a->rails += i == -8 || i == 7 || q == -8 || q == 7;
    }
    ++a->got;
}
static inline int cal_noise_clipping(const cal_noise_t *a)
{
    return (int)(a->rails * 1000u / (a->got * 256u));
}

static inline bool cal_noise_dc_rails(const cal_noise_t *a)
{
    return a->rails * 10u > a->got * 256u * 3u &&
           dsp_one_sided_rails(a->lo_i, a->hi_i, a->lo_q, a->hi_q);
}

static inline bool cal_noise_finish(const cal_noise_t *a, unsigned *width, unsigned *nbw,
                                    unsigned *env, int *clip)
{
    if (a->got < 48u) return false;
    *width = dsp_psd_width_khz(a->psd);
    *nbw = dsp_psd_nbw_khz(a->psd);
    *env = a->env_sum / a->got;
    *clip = cal_noise_clipping(a);
    return true;
}
/* Screening never supplies a stored calibration. Keep a wide guard (four
 * FFT bins in width, 25% NBW) around a fully measured incumbent. No assumed
 * monotonicity of the undocumented filter controls: visit every setting. */
static inline bool cal_filter_contender(unsigned width, unsigned nbw, unsigned minimum, unsigned best_nbw)
{
    return width + 2500u >= minimum && (!best_nbw || (uint64_t)nbw * 4u <= (uint64_t)best_nbw * 5u);
}
static inline bool cal_filter_screen_agrees(unsigned w0, unsigned n0, unsigned w1, unsigned n1)
{
    unsigned dw = w0 > w1 ? w0 - w1 : w1 - w0;
    unsigned dn = n0 > n1 ? n0 - n1 : n1 - n0;
    return n0 && n1 && dw <= 2500u && (uint64_t)dn * 4u <= n1;
}
static inline const char *cal_channel_quiet(const uint8_t *s, unsigned windows, bool recent_sync,
                                          unsigned *env, int *clip)
{
    if (recent_sync) return "video_sync";
    if (windows < 16u) return "probe_failed";
    return dsp_quiet_reason(s, windows * 256u, env, clip);
}
/* A quiet probe can have a narrow histogram because DC pins it to a rail.
 * The quiet-channel gate still rejects carriers before the histogram test. */
static inline bool cal_dco_noise_measurable(const unsigned hi[16], const unsigned hq[16], unsigned n)
{
    if ((hi[7] + hi[8]) * 4u >= n || (hq[7] + hq[8]) * 4u >= n) return true;
    unsigned ci = 0, cq = 0;
    for (unsigned c = 0; c < 16u; ++c) {
        ci += hi[c] * 20u >= n;
        cq += hq[c] * 20u >= n;
    }
    return ci >= 3u && cq >= 3u;
}

static inline const char *cal_dco_pass_result(const char *why, unsigned missing, unsigned templates)
{
    if ((missing || templates) && (!strcmp(why, "floor") || !strcmp(why, "done"))) return "rows_unresolved";
    return why;
}

static inline bool cal_setting_quiet(unsigned env, int clip) { return env <= dsp_quiet_limit(clip); }
static inline bool cal_setting_carrier(unsigned env, int clip)
{
    return env > dsp_quiet_limit(clip) + DSP_QUIET_CARRIER_X100;
}
/* DC batch gate: whether a quiet-test result means a carrier. Low gain rows
 * hold receiver noise of only a few quantizer steps; quantization lifts its
 * envelope statistic above the quiet limit (board 2026-10-26, VTX off and
 * video output proven not to raise the floor: G69 env 1.22, F stopped at
 * G68..G73 as carrier_detected) or puts it in the centre cells ("origin").
 * The row search measures such rows itself (flat when below one step), so
 * as in the filter sweep only a definite carrier stops the batch. */
static inline bool cal_dc_gate_carrier(const char *why, unsigned env, int clip)
{
    if (!why || !strcmp(why, "origin") || !strcmp(why, "dc_rails")) return false;   /* dc_rails: what the search fixes */
    if (!strcmp(why, "envelope")) return cal_setting_carrier(env, clip);
    return true;
}
