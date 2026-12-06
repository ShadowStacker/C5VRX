/* C5VRX by Twotoz and contributors: issue #199 synthetic regression through
 * the same quiet and 96-window filter-measurement helpers as production.
 * Matches reported DC/noise; no reporter raw snapshot was attached. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "calibration_noise.h"
#define N (96u * 256u)
static uint64_t rng = 199;
static double uniform(void)
{
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    return ((rng >> 11) + .5) / 9007199254740992.;
}
static double gauss(void) { return sqrt(-2 * log(uniform())) * cos(2 * M_PI * uniform()); }
static int cell(double x)
{
    int c = (int)floor(x);
    return c < -8 ? -8 : c > 7 ? 7 : c;
}
static void make(uint8_t *s, double alpha, double cn_db)
{
    static double noise[2][N];
    for (unsigned axis = 0; axis < 2; ++axis) {
        double y1 = 0, y2 = 0, power = 0;
        for (unsigned k = 0; k < N; ++k) {
            y1 += alpha * (gauss() - y1); y2 += alpha * (y1 - y2);
            noise[axis][k] = y2;
            power += y2 * y2;
        }
        double scale = sqrt(N / power);
        for (unsigned k = 0; k < N; ++k) noise[axis][k] *= scale;
    }
    double ratio = cn_db > -99 ? pow(10., cn_db / 10.) : 0;
    double scale = 1.7 / sqrt(1 + ratio), phase = 0;
    for (unsigned k = 0; k < N; ++k) {
        double f = -1e6 + 2.5e6 * (2 * fmod(k * 15625. / 40e6, 1.) - 1);
        phase += 2 * M_PI * f / 40e6;
        /* Add half a cell before floor so captured means match +1.23/-3.26. */
        int i = cell(1.23 + .5 + scale * (noise[0][k] / sqrt(2.) + sqrt(ratio) * cos(phase)));
        int q = cell(-3.26 + .5 + scale * (noise[1][k] / sqrt(2.) + sqrt(ratio) * sin(phase)));
        s[k] = (uint8_t)(((i & 15) << 4) | (q & 15));
    }
}
static void test_dc_probe_and_pass(void)
{
    unsigned i[16] = {[15] = 100}, q[16] = {[0] = 100};
    assert(!cal_dco_noise_measurable(i, q, 100));
    i[15] = 76; i[7] = 24;
    assert(!cal_dco_noise_measurable(i, q, 100));
    i[15] = 75; i[7] = 25;
    assert(cal_dco_noise_measurable(i, q, 100));
    i[15] = 100; i[7] = 0; q[0] = 2; q[8] = 98;
    assert(cal_dco_noise_measurable(i, q, 100));

    memset(q, 0, sizeof(q));
    i[15] = q[15] = 30;
    i[0] = q[0] = 40;
    i[1] = q[1] = 30;
    assert(cal_dco_noise_measurable(i, q, 100));

    assert(!strcmp(cal_dco_pass_result("done", 1, 0), "rows_unresolved"));
    assert(!strcmp(cal_dco_pass_result("floor", 0, 1), "rows_unresolved"));
    assert(!strcmp(cal_dco_pass_result("done", 0, 0), "done"));
    assert(!strcmp(cal_dco_pass_result("floor", 0, 0), "floor"));
    assert(!strcmp(cal_dco_pass_result("timeout", 1, 1), "timeout"));
    assert(!strcmp(cal_dco_pass_result("carrier_detected", 1, 1), "carrier_detected"));
}

int main(void)
{
    test_dc_probe_and_pass();
    static uint8_t s[N];
    unsigned width, nbw, env;
    int clipping;
    unsigned eligible = 0;
    for (unsigned setting = 0; setting < 100; ++setting) {
        make(s, .3 + setting * .004, -100);
        assert(cal_channel_quiet(s, 24, false, &env, &clipping) == NULL);
        cal_noise_t a = {0};
        for (unsigned w = 0; w < 96; ++w) {
            const uint8_t *part = s + w * 256;
            cal_noise_add(&a, part, 256);
        }
        assert(cal_noise_finish(&a, &width, &nbw, &env, &clipping));
        cal_noise_t screen = {0};
        for (unsigned w = 0; w < 24; ++w) cal_noise_add(&screen, s + w * 256, 256);
        unsigned sw = dsp_psd_width_khz(screen.psd), sn = dsp_psd_nbw_khz(screen.psd);
        /* No true improvement on a measured incumbent may be screened out
         * in these independent-noise trials, including class boundaries. */
        static const unsigned minimum[3] = {10000, 12000, 16000};
        for (unsigned c = 0; c < 3; ++c)
            if (width >= minimum[c]) assert(cal_filter_contender(sw, sn, minimum[c], nbw + 1u));
        assert(cal_filter_screen_agrees(sw, sn, width, nbw));
        /* As in the real sweep, noisy/too-narrow settings may be skipped;
         * only a definite carrier aborts it. Do not relax quiet thresholds. */
        assert(width && nbw && !cal_setting_carrier(env, clipping));
        eligible += width >= 12000 && cal_setting_quiet(env, clipping);
    }
    assert(eligible > 0);
    for (int cn = -1; cn <= 3; ++cn) {
        make(s, .55, cn);
        assert(cal_channel_quiet(s, 24, false, NULL, NULL) != NULL);
        cal_noise_t a = {0};
        for (unsigned w = 0; w < 96; ++w) {
            const uint8_t *part = s + (w % 24) * 256;
            cal_noise_add(&a, part, 256);
        }
        assert(cal_noise_finish(&a, &width, &nbw, &env, &clipping));
        assert(!cal_setting_quiet(env, clipping));
    }
    cal_noise_t missing = {0};
    for (unsigned k = 0; k < 47; ++k) cal_noise_add(&missing, s, 256);
    cal_noise_add(&missing, NULL, 256);
    cal_noise_add(&missing, s, 255);
    assert(!cal_noise_finish(&missing, &width, &nbw, &env, &clipping));
    assert(!strcmp(cal_channel_quiet(s, 15, false, NULL, NULL), "probe_failed"));
    assert(!strcmp(cal_channel_quiet(s, 24, true, NULL, NULL), "video_sync"));
    memset(s, 0, sizeof(s));
    assert(!strcmp(cal_channel_quiet(s, 24, false, NULL, NULL), "origin"));
    memset(s, 0x77, sizeof(s));
    assert(!strcmp(cal_channel_quiet(s, 24, false, NULL, NULL), "dc_rails"));   /* +7/+7 everywhere: one rail per axis */
    for (unsigned k = 0; k < 24u * 256u; ++k) s[k] = (k & 1u) ? 0x77 : 0x88;  /* both rails: a large signal */
    assert(!strcmp(cal_channel_quiet(s, 24, false, NULL, NULL), "rails"));
    assert(cal_dc_gate_carrier("rails", 0, 400) && cal_dc_gate_carrier("video_sync", 0, 0));
    cal_noise_t rails = {0};
    for (unsigned w = 0; w < 24; ++w) cal_noise_add(&rails, s + w * 256, 256);
    assert(!cal_noise_dc_rails(&rails));    /* both rails still count as signal evidence */
    memset(&rails, 0, sizeof(rails));
    memset(s, 0x87, sizeof(s));
    for (unsigned w = 0; w < 96; ++w) cal_noise_add(&rails, s + w * 256, 256);
    assert(cal_noise_finish(&rails, &width, &nbw, &env, &clipping));
    assert(clipping == 1000 && cal_setting_carrier(env, clipping) && cal_noise_dc_rails(&rails));
    /* Board 2026-10-27, G83: I at -8 in every sample, Q noise around -4.5
     * cells. A DC fault for the search to fix, never "VTX on". */
    for (unsigned k = 0; k < 24u * 256u; ++k) {
        const int q = cell(-4.5 + 1.8 * gauss());
        s[k] = (uint8_t)((8u << 4) | ((unsigned)(q < -8 ? -8 : q > 7 ? 7 : q) & 15u));
    }
    {
        unsigned e = 0;
        int c = 0;
        const char *why = cal_channel_quiet(s, 24, false, &e, &c);
        assert(!strcmp(why, "dc_rails") && !cal_dc_gate_carrier(why, e, c));
    }
    /* Low gain rows, VTX off (board 2026-10-26: G68/G69/G70 noise ~0.35..0.57
     * cells^2, G69 envelope 1.22): quantized receiver noise reads "origin" or
     * a slightly raised envelope, never a definite carrier. */
    static const double low_var[] = {0.25, 0.35, 0.45, 0.57, 0.75, 0.95};
    for (unsigned v = 0; v < 6; ++v) {
        for (unsigned k = 0; k < 24u * 256u; ++k) {
            int i = cell(sqrt(low_var[v]) * gauss()), q = cell(sqrt(low_var[v]) * gauss());
            s[k] = (uint8_t)(((i & 15) << 4) | (q & 15));
        }
        unsigned e = 0;
        int c = 0;
        const char *why = cal_channel_quiet(s, 24, false, &e, &c);
        assert(!cal_dc_gate_carrier(why, e, c));
    }
    assert(!cal_dc_gate_carrier(NULL, 0, 0) && !cal_dc_gate_carrier("envelope", 122, 0));
    /* A VTX switched on mid batch still stops it (definite from ~2 dB C/N,
     * the filter sweep's rule; checked here with margin at 6..12 dB). */
    for (int cn = 6; cn <= 12; cn += 3) {
        make(s, .55, cn);
        unsigned e = 0;
        int c = 0;
        const char *why = cal_channel_quiet(s, 24, false, &e, &c);
        assert(cal_dc_gate_carrier(why, e, c));
    }
    puts("PASS: issue #199 DC/noise, 100 synthetic settings, weak FM, missing probes, sync/origin/rails, low-gain quantized noise is no DC-batch carrier");
    return 0;
}
