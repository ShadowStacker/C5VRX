/* Host test of main/scan_logic.h: band mask and the thorough scan's
 * survey verdicts against a simple receiver model.
 *
 * Model: each carrier has a level at the pin (dB over the receiver noise).
 * Tuned to f, a carrier d MHz away arrives attenuated by the filter skirt
 * (0 dB inside +-4 MHz, then 0.05 dB x (d-4)^2: ~13 dB at 20 MHz, ~54 dB at
 * 37 MHz, capped at 100 dB);
 * the power is the noise plus every carrier. Video is "detected" when the
 * strongest arriving carrier is 6 dB over the noise, and its offset is the
 * carrier distance wrapped every 20 MHz (the 50 ns phase estimate), so a
 * VTX 20 MHz away looks centred, as on the board.
 *
 * Modification of C5VRX (https://github.com/Twotoz/C5VRX) by Twotoz and
 * the C5VRX contributors. */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "scan_logic.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { ++failures; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* The C5VRX channel table, R A B E F L. */
static const uint16_t s_table[48] = {
    5658, 5695, 5732, 5769, 5806, 5843, 5880, 5917,
    5865, 5845, 5825, 5805, 5785, 5765, 5745, 5725,
    5733, 5752, 5771, 5790, 5809, 5828, 5847, 5866,
    5705, 5685, 5665, 5645, 5885, 5905, 5925, 5945,
    5740, 5760, 5780, 5800, 5820, 5840, 5860, 5880,
    5362, 5399, 5436, 5473, 5510, 5547, 5584, 5621,
};

typedef struct { double mhz, db; } carrier_t;
typedef struct { carrier_t c[8]; unsigned n; int measurements; } model_t;

static double skirt_db(double d)
{
    d = fabs(d);
    if (d <= 4.0) return 0.0;
    const double a = 0.05 * (d - 4.0) * (d - 4.0);
    return a > 100.0 ? 100.0 : a;
}

static double model_power(const model_t *m, double f)
{
    double lin = 1.0;   /* the noise, 0 dB */
    for (unsigned i = 0; i < m->n; ++i) lin += pow(10.0, (m->c[i].db - skirt_db(m->c[i].mhz - f)) / 10.0);
    return 10.0 * log10(lin);
}

static void model_video(const model_t *m, double f, int16_t *conf, int32_t *off_khz)
{
    double best = -1e9, best_d = 0;
    for (unsigned i = 0; i < m->n; ++i) {
        const double at = m->c[i].db - skirt_db(m->c[i].mhz - f);
        if (at > best) { best = at; best_d = m->c[i].mhz - f; }
    }
    if (best < 6.0) { *conf = 0; *off_khz = 0; return; }
    double w = fmod(best_d + 10.0, 20.0);
    if (w < 0) w += 20.0;
    *conf = 60;
    *off_khz = (int32_t)lround((w - 10.0) * 1000.0);
}

static int measure(void *ctx, const survey_pt_t *p, uint8_t gain, int offset_khz)
{
    (void)gain;
    model_t *m = ctx;
    ++m->measurements;
    return (int)lround(10.0 * model_power(m, p->mhz + offset_khz / 1000.0));
}

/* The firmware's survey: every table frequency, the band mask honoured. */
static unsigned survey(model_t *m, survey_pt_t *pts, uint8_t bands)
{
    unsigned n = 0;
    for (unsigned ch = 0; ch < 48; ++ch)
        if (scan_band_enabled(bands, ch)) n = survey_add(pts, n, 48, (uint8_t)ch, s_table[ch]);
    for (unsigned k = 0; k < n; ++k) {
        pts[k].gain = 60;
        pts[k].db_x10 = (int16_t)lround(10.0 * model_power(m, pts[k].mhz));
        model_video(m, pts[k].mhz, &pts[k].video, &pts[k].off_khz);
    }
    return n;
}

static unsigned vtx_list(const survey_pt_t *pts, unsigned n, uint16_t *out)
{
    unsigned c = 0;
    for (unsigned k = 0; k < n; ++k)
        if (pts[k].verdict == SURVEY_VTX) out[c++] = pts[k].mhz;
    return c;
}

static void dump(const char *name, const survey_pt_t *pts, unsigned n)
{
    printf("  %s:", name);
    for (unsigned k = 0; k < n; ++k)
        if (pts[k].verdict != SURVEY_NO_VIDEO) printf(" %u=%s", pts[k].mhz, survey_verdict_name(pts[k].verdict));
    printf("\n");
}

static void expect(const char *name, model_t m, uint8_t bands, const uint16_t *want, unsigned want_n)
{
    survey_pt_t pts[48];
    memset(pts, 0, sizeof(pts));
    const unsigned n = survey(&m, pts, bands);
    const int found = survey_decide(pts, n, 20, measure, &m);
    uint16_t got[48];
    const unsigned g = vtx_list(pts, n, got);
    bool ok = found == (int)want_n && g == want_n;
    for (unsigned i = 0; ok && i < want_n; ++i) ok = got[i] == want[i];
    CHECK(ok, "%s: found %d, want %u", name, found, want_n);
    if (!ok) dump(name, pts, n);
    else printf("ok  %-44s %u VTX, %d re-measurements\n", name, g, m.measurements);
}

/* The verdict a given frequency gets: which rule rejects the trap. */
static void expect_verdict(const char *name, model_t m, uint16_t mhz, survey_verdict_t want)
{
    survey_pt_t pts[48];
    memset(pts, 0, sizeof(pts));
    const unsigned n = survey(&m, pts, SCAN_BANDS_ALL);
    (void)survey_decide(pts, n, 20, measure, &m);
    survey_verdict_t got = SURVEY_NO_VIDEO;
    for (unsigned k = 0; k < n; ++k) if (pts[k].mhz == mhz) got = pts[k].verdict;
    CHECK(got == want, "%s: %u MHz is %s, want %s", name, mhz, survey_verdict_name(got), survey_verdict_name(want));
    if (got == want) printf("ok  %-44s %u MHz %s\n", name, mhz, survey_verdict_name(got));
}

static void test_bands(void)
{
    CHECK(scan_bands_valid(0) == SCAN_BANDS_ALL, "an empty mask scans everything");
    CHECK(scan_band_enabled(SCAN_BANDS_ALL, 47), "L8 in the full mask");
    CHECK(!scan_band_enabled(1u, 8), "A1 not in an R-only mask");
    CHECK(scan_band_enabled(1u, 7), "R8 in an R-only mask");
    CHECK(!scan_band_enabled(SCAN_BANDS_ALL, 48), "past the table");
    CHECK(scan_band_toggle(1u, 0) == 1u, "the last band stays on");
    CHECK(scan_band_toggle(1u, 4) == 0x11u, "F added");
    CHECK(scan_band_toggle(0x11u, 0) == 0x10u, "R removed");
    CHECK(scan_band_toggle(0x11u, 9) == 0x11u, "an unknown band changes nothing");
    CHECK(scan_bands_count(0x15u) == 3u, "three bands");
    printf("ok  band mask\n");
}

static void test_add(void)
{
    survey_pt_t pts[48];
    unsigned n = 0;
    for (unsigned ch = 0; ch < 48; ++ch) n = survey_add(pts, n, 48, (uint8_t)ch, s_table[ch]);
    bool sorted = true;
    for (unsigned k = 1; k < n; ++k) sorted &= pts[k].mhz > pts[k - 1].mhz + SURVEY_DUP_MHZ;
    CHECK(sorted, "points ascending and apart");
    CHECK(n > 30 && n < 48, "duplicates measured once (n=%u)", n);
    CHECK(pts[0].mhz == 5362 && pts[n - 1].mhz == 5945, "covers the table");
    printf("ok  survey points (%u distinct frequencies)\n", n);
}

static void test_pick(void)
{
    survey_pt_t pts[4] = {{.mhz = 5658, .db_x10 = 300, .verdict = SURVEY_VTX},
                          {.mhz = 5740, .verdict = SURVEY_SKIRT},
                          {.mhz = 5800, .db_x10 = 500, .verdict = SURVEY_VTX},
                          {.mhz = 5880, .db_x10 = 200, .verdict = SURVEY_VTX}};
    CHECK(survey_pick(pts, 4, 5300) == 2, "elsewhere: the strongest");
    CHECK(survey_pick(pts, 4, 5800) == 3, "on 5800: next up");
    CHECK(survey_pick(pts, 4, 5802) == 3, "5802 counts as 5800");
    CHECK(survey_pick(pts, 4, 5806) == 2, "5806 (R5) is not 5800: the strongest");
    CHECK(survey_pick(pts, 4, 5880) == 0, "wraps to the lowest");
    CHECK(survey_vtx_number(pts, 4, 3) == 3, "third of three");
    pts[0].verdict = pts[3].verdict = SURVEY_BEATEN;
    CHECK(survey_pick(pts, 4, 5800) == 2, "the only VTX stays");
    pts[2].verdict = SURVEY_NO_VIDEO;
    CHECK(survey_pick(pts, 4, 5800) == -1, "none");
    printf("ok  pick order\n");
}

static int abort_after(void *ctx, const survey_pt_t *p, uint8_t gain, int offset_khz)
{
    int *left = ctx;
    (void)p; (void)gain; (void)offset_khz;
    return (*left)-- > 0 ? 100 : SURVEY_ABORT;
}

static void test_order(void)
{
    uint8_t order[48];
    const unsigned m = scan_order_build(s_table, 48, SCAN_BANDS_ALL, 0, order);
    bool sorted = true;
    for (unsigned k = 1; k < m; ++k) sorted &= s_table[order[k]] > s_table[order[k - 1]] + SURVEY_DUP_MHZ;
    CHECK(sorted && m == 42, "ascending, duplicates once (m=%u)", m);
    /* 5880 is R7 and F8: from band R, R7 is listed; from band F, F8. */
    bool r7 = false, f8 = false;
    for (unsigned k = 0; k < m; ++k) { r7 |= order[k] == 6; f8 |= order[k] == 39; }
    CHECK(r7 && !f8, "R7 stands for 5880 from band R");
    uint8_t order_f[48];
    const unsigned mf = scan_order_build(s_table, 48, SCAN_BANDS_ALL, 4, order_f);
    r7 = f8 = false;
    for (unsigned k = 0; k < mf; ++k) { r7 |= order_f[k] == 6; f8 |= order_f[k] == 39; }
    CHECK(mf == 42 && f8 && !r7, "F8 stands for 5880 from band F");
    /* From F4 (5800) the next frequency up is A4/R5 (5805/5806), not F5. */
    const unsigned last = scan_order_start(order_f, mf, s_table, 5800);
    CHECK(s_table[order_f[last]] == 5800, "the lap ends on the start frequency");
    const unsigned first = (last + 1u) % mf;
    CHECK(s_table[order_f[first]] == 5806, "next up from 5800 is R5/A4, scanned once as R5 (got %u)", s_table[order_f[first]]);
    /* From the top it wraps to the bottom (L1). */
    const unsigned top = scan_order_start(order_f, mf, s_table, 5945);
    CHECK(s_table[order_f[(top + 1u) % mf]] == 5362, "wraps to L1");
    /* From a frequency not in the list (band L off, start on L3): next up. */
    uint8_t order_nl[48];
    const unsigned mn = scan_order_build(s_table, 48, 0x1f, 5, order_nl);
    const unsigned s_nl = scan_order_start(order_nl, mn, s_table, 5436);
    CHECK(s_table[order_nl[(s_nl + 1u) % mn]] == 5645, "from L3 with L off: E4 first");
    /* Back around: from 5800, at 5760 everything left is within 45 MHz. */
    unsigned at = 0;
    for (unsigned k = 0; k < mf; ++k) if (s_table[order_f[k]] == 5760) at = k;
    CHECK(scan_order_back_around(order_f, mf, s_table, at, last, 5800, 45), "5760: only the start's neighbours left");
    for (unsigned k = 0; k < mf; ++k) if (s_table[order_f[k]] == 5658) at = k;
    CHECK(!scan_order_back_around(order_f, mf, s_table, at, last, 5800, 45), "5658: more ahead");
    CHECK(scan_order_back_around(order_f, mf, s_table, last, last, 5800, 45), "a full lap");
    /* Level: the G83 noise is -96.7 dBm; 40 dB over it is -56.7 dBm. */
    CHECK(scan_level_dbm_x10(400) == -567, "level");
    printf("ok  fast scan order (%u frequencies)\n", m);
}

int main(void)
{
    test_bands();
    test_order();
    test_add();
    test_pick();

    expect("nothing on", (model_t){.n = 0}, SCAN_BANDS_ALL, NULL, 0);
    expect("one VTX on F4", (model_t){.c = {{5800, 40}}, .n = 1}, SCAN_BANDS_ALL, (const uint16_t[]){5800}, 1);
    expect("one weak VTX on R1", (model_t){.c = {{5658, 12}}, .n = 1}, SCAN_BANDS_ALL, (const uint16_t[]){5658}, 1);
    expect("one very strong VTX on A1", (model_t){.c = {{5865, 75}}, .n = 1}, SCAN_BANDS_ALL, (const uint16_t[]){5865}, 1);
    /* The fast scan's failure: 5780 between them sees both at 20 MHz. */
    expect("two VTXs 40 MHz apart (F2, F4)", (model_t){.c = {{5760, 45}, {5800, 45}}, .n = 2}, SCAN_BANDS_ALL,
           (const uint16_t[]){5760, 5800}, 2);
    expect("two VTXs, one 30 dB weaker", (model_t){.c = {{5740, 60}, {5820, 30}}, .n = 2}, SCAN_BANDS_ALL,
           (const uint16_t[]){5740, 5820}, 2);
    expect("raceband pair (R1, R2)", (model_t){.c = {{5658, 40}, {5695, 40}}, .n = 2}, SCAN_BANDS_ALL,
           (const uint16_t[]){5658, 5695}, 2);
    /* Two strong VTXs mixing: products at 2A-B and 2B-A, 25 dB down. */
    expect("mixing products dropped", (model_t){.c = {{5740, 60}, {5780, 60}, {5700, 35}, {5820, 35}}, .n = 4},
           SCAN_BANDS_ALL, (const uint16_t[]){5740, 5780}, 2);
    /* Low band: the neighbours are 37 MHz away; a very strong VTX still
     * reaches them, wrapped to -3 MHz ("centred"), on a steep skirt. */
    expect("strong L3, L2/L4 are skirts", (model_t){.c = {{5436, 70}}, .n = 1}, SCAN_BANDS_ALL,
           (const uint16_t[]){5436}, 1);
    expect("band mask: F only", (model_t){.c = {{5658, 40}, {5800, 40}}, .n = 2}, 1u << 4,
           (const uint16_t[]){5800}, 1);
    expect("three VTXs", (model_t){.c = {{5658, 40}, {5760, 50}, {5880, 35}}, .n = 3}, SCAN_BANDS_ALL,
           (const uint16_t[]){5658, 5760, 5880}, 3);

    /* The traps, and the rule that catches each. */
    const model_t pair = {.c = {{5760, 45}, {5800, 45}}, .n = 2};
    expect_verdict("between two VTXs: video, not a peak", pair, 5780, SURVEY_NOT_PEAK);
    expect_verdict("20 MHz neighbour aliases to centred", (model_t){.c = {{5800, 45}}, .n = 1}, 5820, SURVEY_NOT_PEAK);
    expect_verdict("L4 next to a strong L3", (model_t){.c = {{5436, 70}}, .n = 1}, 5473, SURVEY_SKIRT);
    /* R1 and R3 mixing: 2 x 5658 - 5732 = 5584, alone on L7. */
    expect_verdict("2A-B product on L7", (model_t){.c = {{5658, 60}, {5732, 60}, {5584, 35}}, .n = 3}, 5584,
                   SURVEY_IMD);
    expect("R1 + R3 with their product", (model_t){.c = {{5658, 60}, {5732, 60}, {5584, 35}}, .n = 3}, SCAN_BANDS_ALL,
           (const uint16_t[]){5658, 5732}, 2);
    /* A real third VTX as strong as the others is kept. */
    expect("a real VTX on L7 is kept", (model_t){.c = {{5658, 60}, {5732, 60}, {5584, 58}}, .n = 3}, SCAN_BANDS_ALL,
           (const uint16_t[]){5584, 5658, 5732}, 3);

    {   /* A cancel during the re-measurements stops the decision. */
        model_t m = {.c = {{5800, 40}}, .n = 1};
        survey_pt_t pts[48];
        memset(pts, 0, sizeof(pts));
        const unsigned n = survey(&m, pts, SCAN_BANDS_ALL);
        int left = 2;
        CHECK(survey_decide(pts, n, 20, abort_after, &left) == -1, "cancel returns -1");
        printf("ok  cancel\n");
    }

    if (failures) { printf("test_scan_logic: %d FAILED\n", failures); return 1; }
    printf("test_scan_logic: all passed\n");
    return 0;
}
