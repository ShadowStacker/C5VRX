/* Scan decisions without hardware: the band mask the scans honour and the
 * thorough scan's survey verdicts (control.c), host-tested in
 * test/test_scan_logic.c against a model of carriers, filter skirts,
 * aliasing and mixing products.
 *
 * Modification of C5VRX (https://github.com/Twotoz/C5VRX) by Twotoz and
 * the C5VRX contributors: fast and thorough scan. Not an official C5VRX
 * release. */
#pragma once
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

/* ---- Bands ------------------------------------------------------------------
 * One bit per band in table order (R A B E F L, eight channels each). */
#define SCAN_BANDS          6u
#define SCAN_BAND_CHANNELS  8u
#define SCAN_BANDS_ALL      ((uint8_t)((1u << SCAN_BANDS) - 1u))

static inline uint8_t scan_bands_valid(uint8_t mask)
{
    mask &= SCAN_BANDS_ALL;
    return mask ? mask : SCAN_BANDS_ALL;   /* a scan always has a band */
}
static inline bool scan_band_enabled(uint8_t mask, unsigned channel)
{
    const unsigned band = channel / SCAN_BAND_CHANNELS;
    return band < SCAN_BANDS && (scan_bands_valid(mask) >> band & 1u);
}
/* Toggles one band; the last enabled band stays on. */
static inline uint8_t scan_band_toggle(uint8_t mask, unsigned band)
{
    mask = scan_bands_valid(mask);
    if (band >= SCAN_BANDS) return mask;
    const uint8_t next = (uint8_t)(mask ^ (1u << band));
    return next ? next : mask;
}
static inline unsigned scan_bands_count(uint8_t mask)
{
    unsigned n = 0;
    for (unsigned b = 0; b < SCAN_BANDS; ++b) n += scan_bands_valid(mask) >> b & 1u;
    return n;
}

/* ---- Thorough scan survey ---------------------------------------------------
 * One point per distinct table frequency (within 2 MHz), ascending. The
 * firmware fills db_x10 (pin power, dB x10, SURVEY_NONE_DB when nothing
 * was measured), the gain it was measured at, and the video detection. */
#define SURVEY_NONE_DB       (-999)
#define SURVEY_ABORT         INT_MIN   /* a measurement returning this cancels */
#define SURVEY_DUP_MHZ       2
#define SURVEY_CENTRED_KHZ   3000
#define SURVEY_PEAK_MHZ      15     /* a VTX is the strongest within this */
#define SURVEY_STAGE1_DB_X10 30     /* survey tolerance across gain rows */
#define SURVEY_SKIRT_DB_X10  60     /* -2.5 vs +2.5 MHz power, beyond = skirt */
#define SURVEY_SKIRT_KHZ     2500
#define SURVEY_IMD_MHZ       5
#define SURVEY_IMD_DB_X10    60
#define SURVEY_SAME_MHZ      3      /* the current channel is this VTX */

typedef enum {
    SURVEY_NO_VIDEO,      /* no centred video */
    SURVEY_NOT_PEAK,      /* a neighbour is clearly stronger in the survey */
    SURVEY_BEATEN,        /* a neighbour is stronger at one common gain */
    SURVEY_SKIRT,         /* power changes too much across +-2.5 MHz */
    SURVEY_IMD,           /* 2A-B of two stronger VTXs */
    SURVEY_VTX,
} survey_verdict_t;

typedef struct {
    uint8_t ch, gain;
    uint16_t mhz;
    int16_t db_x10, video;
    int32_t off_khz;
    /* Filled by survey_decide. */
    survey_verdict_t verdict;
    uint8_t common_gain;
    uint16_t by_mhz, by2_mhz;   /* BEATEN/NOT_PEAK: the stronger one; IMD: A and B */
    int16_t lo_db_x10, hi_db_x10, other_db_x10;
} survey_pt_t;

/* Adds a table channel, keeping the list ascending; a frequency within
 * SURVEY_DUP_MHZ of one already listed is measured once. Returns the count. */
static inline unsigned survey_add(survey_pt_t *pts, unsigned n, unsigned cap, uint8_t ch, uint16_t mhz)
{
    for (unsigned k = 0; k < n; ++k)
        if (abs((int)pts[k].mhz - (int)mhz) <= SURVEY_DUP_MHZ) return n;
    if (n >= cap) return n;
    unsigned at = n;
    while (at && pts[at - 1u].mhz > mhz) { pts[at] = pts[at - 1u]; --at; }
    pts[at] = (survey_pt_t){.ch = ch, .mhz = mhz, .db_x10 = SURVEY_NONE_DB};
    return n + 1u;
}

static inline bool survey_centred(const survey_pt_t *p, int min_confidence)
{
    return p->video >= min_confidence && abs((int)p->off_khz) <= SURVEY_CENTRED_KHZ;
}

static inline bool survey_near(const survey_pt_t *a, const survey_pt_t *b)
{
    return abs((int)a->mhz - (int)b->mhz) <= SURVEY_PEAK_MHZ;
}

/* Re-measures point p at a gain and synthesizer offset (kHz); returns dB x10,
 * SURVEY_NONE_DB without a reading, SURVEY_ABORT to cancel. */
typedef int (*survey_measure_fn)(void *ctx, const survey_pt_t *p, uint8_t gain, int offset_khz);

/* Stage 2 (peaks, common-gain check, skirt) and stage 3 (mixing products).
 * Returns the VTX count, or -1 when a measurement cancelled. */
static inline int survey_decide(survey_pt_t *pts, unsigned n, int min_confidence, survey_measure_fn measure, void *ctx)
{
    for (unsigned k = 0; k < n; ++k) pts[k].verdict = SURVEY_NO_VIDEO;
    for (unsigned k = 0; k < n; ++k) {
        survey_pt_t *p = &pts[k];
        if (!survey_centred(p, min_confidence)) continue;
        uint8_t common = p->gain;
        bool peak = true;
        for (unsigned j = 0; j < n; ++j) {
            if (j == k || !survey_near(p, &pts[j])) continue;
            if (pts[j].db_x10 > p->db_x10 + SURVEY_STAGE1_DB_X10 && peak) {
                peak = false;
                p->by_mhz = pts[j].mhz;
                p->other_db_x10 = pts[j].db_x10;
            }
            if (pts[j].gain < common) common = pts[j].gain;
        }
        p->common_gain = common;
        if (!peak) { p->verdict = SURVEY_NOT_PEAK; continue; }
        const int own = measure(ctx, p, common, 0);
        if (own == SURVEY_ABORT) return -1;
        for (unsigned j = 0; j < n && peak; ++j) {
            if (j == k || !survey_near(p, &pts[j])) continue;
            const int other = measure(ctx, &pts[j], common, 0);
            if (other == SURVEY_ABORT) return -1;
            /* A tie goes to the more centred of the two. */
            const bool more_centred = survey_centred(&pts[j], min_confidence) &&
                                      abs((int)pts[j].off_khz) < abs((int)p->off_khz);
            if (other > own || (other == own && more_centred)) {
                peak = false;
                p->verdict = SURVEY_BEATEN;
                p->by_mhz = pts[j].mhz;
                p->other_db_x10 = (int16_t)other;
            }
        }
        if (!peak) continue;
        const int lo = measure(ctx, p, common, -SURVEY_SKIRT_KHZ);
        if (lo == SURVEY_ABORT) return -1;
        const int hi = measure(ctx, p, common, SURVEY_SKIRT_KHZ);
        if (hi == SURVEY_ABORT) return -1;
        p->lo_db_x10 = (int16_t)lo;
        p->hi_db_x10 = (int16_t)hi;
        p->db_x10 = (int16_t)own;   /* the confirmed level */
        if (lo > SURVEY_NONE_DB && hi > SURVEY_NONE_DB && abs(lo - hi) > SURVEY_SKIRT_DB_X10) {
            p->verdict = SURVEY_SKIRT;
            continue;
        }
        p->verdict = SURVEY_VTX;
    }
    /* Stage 3: drop a weak peak sitting on 2A-B of two stronger VTXs. */
    for (unsigned c = 0; c < n; ++c) {
        if (pts[c].verdict != SURVEY_VTX) continue;
        for (unsigned a = 0; a < n && pts[c].verdict == SURVEY_VTX; ++a)
            for (unsigned b = 0; b < n; ++b) {
                if (a == b || a == c || b == c || pts[a].verdict != SURVEY_VTX || pts[b].verdict != SURVEY_VTX) continue;
                const int imd = 2 * (int)pts[a].mhz - (int)pts[b].mhz;
                const int weaker = pts[a].db_x10 < pts[b].db_x10 ? pts[a].db_x10 : pts[b].db_x10;
                if (abs(imd - (int)pts[c].mhz) <= SURVEY_IMD_MHZ && pts[c].db_x10 + SURVEY_IMD_DB_X10 <= weaker) {
                    pts[c].verdict = SURVEY_IMD;
                    pts[c].by_mhz = pts[a].mhz;
                    pts[c].by2_mhz = pts[b].mhz;
                    break;
                }
            }
    }
    int found = 0;
    for (unsigned k = 0; k < n; ++k) found += pts[k].verdict == SURVEY_VTX;
    return found;
}

/* The VTX to lock on to: the next one up in frequency (wrapping) when the
 * current frequency is already a VTX, else the strongest. -1: none. */
static inline int survey_pick(const survey_pt_t *pts, unsigned n, uint16_t current_mhz)
{
    int current = -1, strongest = -1;
    for (unsigned k = 0; k < n; ++k) {
        if (pts[k].verdict != SURVEY_VTX) continue;
        if (abs((int)pts[k].mhz - (int)current_mhz) <= SURVEY_SAME_MHZ) current = (int)k;
        if (strongest < 0 || pts[k].db_x10 > pts[strongest].db_x10) strongest = (int)k;
    }
    if (current < 0) return strongest;
    for (unsigned step = 1; step <= n; ++step) {
        const unsigned k = ((unsigned)current + step) % n;
        if (pts[k].verdict == SURVEY_VTX) return (int)k;
    }
    return current;
}

/* 1-based position of VTX `pick` among the VTXs, ascending. */
static inline unsigned survey_vtx_number(const survey_pt_t *pts, unsigned n, int pick)
{
    unsigned idx = 0;
    for (int k = 0; k <= pick && (unsigned)k < n; ++k) idx += pts[k].verdict == SURVEY_VTX;
    return idx;
}

static inline const char *survey_verdict_name(survey_verdict_t v)
{
    switch (v) {
    case SURVEY_NO_VIDEO: return "no_video";
    case SURVEY_NOT_PEAK: return "not_peak";
    case SURVEY_BEATEN: return "beaten";
    case SURVEY_SKIRT: return "skirt";
    case SURVEY_IMD: return "mixing_product";
    case SURVEY_VTX: return "vtx";
    }
    return "?";
}

/* ---- Fast scan order ----------------------------------------------------------
 * The fast scan visits the enabled channels in ascending frequency, so
 * "next" is the next frequency up rather than the next table entry (the
 * bands interleave). A frequency within SURVEY_DUP_MHZ of one already
 * listed is visited once: by the channel of prefer_band (the current band)
 * when it has one, else by the first in table order. Returns the count. */
static inline unsigned scan_order_build(const uint16_t *freqs, unsigned count, uint8_t mask, unsigned prefer_band,
                                        uint8_t *order)
{
    unsigned m = 0;
    for (unsigned pass = 0; pass < 2u; ++pass)
        for (unsigned ch = 0; ch < count; ++ch) {
            if (!scan_band_enabled(mask, ch) || (ch / SCAN_BAND_CHANNELS == prefer_band) != (pass == 0u)) continue;
            bool dup = false;
            for (unsigned k = 0; k < m; ++k)
                if (abs((int)freqs[order[k]] - (int)freqs[ch]) <= SURVEY_DUP_MHZ) dup = true;
            if (dup) continue;
            unsigned at = m++;
            while (at && freqs[order[at - 1u]] > freqs[ch]) { order[at] = order[at - 1u]; --at; }
            order[at] = (uint8_t)ch;
        }
    return m;
}

/* The lap's last position: the highest frequency at or just above the
 * start frequency (within SURVEY_DUP_MHZ); the scan begins one after it,
 * at the next frequency up, and wraps from the top to the bottom. */
static inline unsigned scan_order_start(const uint8_t *order, unsigned m, const uint16_t *freqs, uint16_t start_mhz)
{
    unsigned last = m ? m - 1u : 0u;   /* below every entry: the lap ends at the top */
    for (unsigned k = 0; k < m; ++k)
        if ((int)freqs[order[k]] <= (int)start_mhz + SURVEY_DUP_MHZ) last = k;
    return last;
}

/* True when every position still ahead in the lap (after pos, through the
 * lap's last position) is within window_mhz of the start frequency: the
 * scan has come back around to the start VTX's neighbours. */
static inline bool scan_order_back_around(const uint8_t *order, unsigned m, const uint16_t *freqs, unsigned pos,
                                          unsigned last, uint16_t start_mhz, unsigned window_mhz)
{
    if (!m || pos == last) return true;
    for (unsigned q = (pos + 1u) % m;; q = (q + 1u) % m) {
        if (abs((int)freqs[order[q]] - (int)start_mhz) > (int)window_mhz) return false;
        if (q == last) return true;
    }
}

/* Pin level in dBm x10 from survey dB x10 (over the G83 calibration noise,
 * rx_level.h: -96.7 dBm in the default filter). Carrier plus noise, and
 * only as exact as that calibration: behind an external LNA it reads high. */
#define SCAN_NOISE_DBM_X10 (-967)
static inline int scan_level_dbm_x10(int db_x10)
{
    return db_x10 <= SURVEY_NONE_DB ? SURVEY_NONE_DB * 10 : SCAN_NOISE_DBM_X10 + db_x10;
}
