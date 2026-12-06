/* C5VRX-5 by Twotoz and the C5VRX contributors: 50 ms control loop.
 * BOOT button and menu, AFC acquisition, PAL/NTSC detection, signal
 * strength and the channel scanner. Observes completed RX descriptors only. */
#include "receiver.h"
#define PICTURE_YIELD() taskYIELD()   /* the gain observer shares priority 3 */
#include "picture_sync.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "afc_ctrl.h"
#include "output_level.h"
#include "output_auto.h"
#include "profile_logic.h"
#include "cn_estimate.h"
#include "analog_video_detect.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "phase8_gain_lut.h"
#include "phy.h"
#include "snapshot.h"
#include "rf.h"
#include "flightlog.h"
#include "experimental.h"
#include "flightlog_format.h"
#include "scan_logic.h"

#define BOOT_BUTTON      GPIO_NUM_28    /* XIAO ESP32-C5 BOOT */
/* Fork addition: a separate fast-scan push button from D10/GPIO10 to GND
 * (internal pull-up). D0-D2 carry internal IQ loopbacks and D3 is a boot
 * strapping pin, so D10 is the free pad. Disabled while the experimental
 * Clock Pin D10 drives that pad with the 40 MHz clock. */
#define SCAN_BUTTON      GPIO_NUM_10    /* XIAO D10 */
static bool s_scan_button_enabled;
#define TICK_MS          50
#define LONG_TICKS       12             /* 0.6 s */
#define MENU_IDLE_TICKS  600            /* 30 s without a press closes the menu */
#define DAC_IDLE_TICKS   6000           /* 5 min on the bench-only DAC TEST page */
#define RETUNE_SETTLE_TICKS 10          /* 500 ms after a PHY transaction */
#define SCAN_PAIRS       4092u
#define CONTROL_STACK_BYTES 6144u

typedef struct {
    StaticTask_t task;
    StaticQueue_t commands;
    uint8_t command_storage[16u * sizeof(int)];
    StackType_t stack[CONTROL_STACK_BYTES/sizeof(StackType_t)] __attribute__((aligned(portBYTE_ALIGNMENT)));
} control_memory_t;
static control_memory_t *s_control_memory;

bool control_prepare(void)
{
    if(!s_control_memory) {
        s_control_memory=heap_caps_aligned_alloc(portBYTE_ALIGNMENT,sizeof(*s_control_memory),
            MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT);
        if(s_control_memory)memset(s_control_memory,0,sizeof(*s_control_memory));
    }
    return s_control_memory!=NULL;
}

volatile bool s_menu_active;
static bool menu_open_checked(void)
{
    if (!menu_open()) return false;
    s_menu_cursor = 0;
    s_cal_sub = -1;
    s_scan_sub = -1;
    return true;
}
volatile int s_signal_strength;
volatile bool s_scan_active;
volatile unsigned s_scan_progress;
volatile int s_cfo_khz;
volatile bool s_afc_locked;
volatile bool s_afc_enabled = true;
volatile std_mode_t s_std_mode = STD_MODE_AUTO;
volatile video_standard_t s_video_std = VIDEO_STD_NTSC;
volatile bool s_detected_std_valid;
volatile video_standard_t s_detected_std = VIDEO_STD_NTSC;
volatile int64_t s_last_video_us;
QueueHandle_t s_commands;

/* One control-task scratch buffer: the control window (gain), then the
 * longer AFC window over it, and during a scan (receiver paused) a separate
 * endpoint area. Saves the scan's malloc. */
#define SCAN_BUF_OFFSET 4096u
#define AFC_WINDOW_BYTES C5V4_LEVEL_SAMPLE_BYTES
#define CONTROL_SCRATCH_BYTES (SCAN_BUF_OFFSET + SCAN_PAIRS > AFC_WINDOW_BYTES ? \
                               SCAN_BUF_OFFSET + SCAN_PAIRS : AFC_WINDOW_BYTES)
static uint8_t s_control_scratch[CONTROL_SCRATCH_BYTES];
static uint8_t *const s_window = s_control_scratch;
static uint8_t *const s_afc_window = s_control_scratch;
static uint8_t s_pal_votes, s_ntsc_votes;
static uint8_t s_last_std = 0xFF;      /* last stable standard (NVS) */
static unsigned s_afc_corrections, s_afc_weak_skips;
typedef struct {
    afc2_evidence_t history;
    uint64_t sampled_us, qualified_us;
    uint32_t context, qualified_gain_epoch;
    int32_t raw_porch_khz, residual_khz;
    int cn_x10;
    bool latest_valid, sticky_lock;
    const char *window, *held;
} afc_evidence_snapshot_t;
static afc_evidence_snapshot_t s_afc_evidence = {.window="boot", .held="boot", .cn_x10=CN_UNKNOWN_X10};
/* Learned offset sign (afc_ctrl.h sign check), persisted once observed. */
static volatile int8_t s_afc_sign = 1;
static volatile uint8_t s_afc_sign_state;
static bool s_afc_sign_saved;

static void standard_reset(void)
{
    s_pal_votes = s_ntsc_votes = 0;
    s_detected_std_valid = false;
}

/* Burst-confirmed standard from the AFC estimator; a few agreeing
 * windows make it stable and remembered for the next boot's menu. */
static void standard_vote(unsigned afc_standard)
{
    bool pal = afc_standard == 2u;
    if (pal) { if (s_pal_votes < 8u) ++s_pal_votes; if (s_ntsc_votes) --s_ntsc_votes; }
    else { if (s_ntsc_votes < 8u) ++s_ntsc_votes; if (s_pal_votes) --s_pal_votes; }
    if (s_pal_votes >= 3u && s_pal_votes >= s_ntsc_votes + 2u) { s_detected_std = VIDEO_STD_PAL; s_detected_std_valid = true; }
    else if (s_ntsc_votes >= 3u && s_ntsc_votes >= s_pal_votes + 2u) { s_detected_std = VIDEO_STD_NTSC; s_detected_std_valid = true; }
    if (s_detected_std_valid && s_last_std != (uint8_t)s_detected_std) {
        s_last_std = (uint8_t)s_detected_std;
        (void)blob_store("last_std", &s_last_std, 1);
    }
}

video_standard_t menu_standard(void)
{
    if (s_std_mode == STD_MODE_PAL) return VIDEO_STD_PAL;
    if (s_std_mode == STD_MODE_NTSC) return VIDEO_STD_NTSC;
    if (s_detected_std_valid) return s_detected_std;
    return s_last_std == VIDEO_STD_PAL ? VIDEO_STD_PAL : VIDEO_STD_NTSC;
}

/* 0..100 from phase coherence, envelope and gain headroom. */
static int strength(const metrics_t *m, uint8_t gain)
{
    if (m->q_phase < 18 || m->origin_pm > 850) return 0;
    int coherence = (m->q_phase - 18) * 100 / 62;
    int power = ((m->p_median >> 4) - 6) * 100 / 28;   /* ultrafine lane: 4^2 */
    int max_gain = rf_gain_table()->max_index;
    int headroom = (max_gain - (int)gain) * 100 / (max_gain > 2 ? max_gain - 2 : 1);
    coherence = coherence < 0 ? 0 : coherence > 100 ? 100 : coherence;
    power = power < 0 ? 0 : power > 100 ? 100 : power;
    headroom = headroom < 0 ? 0 : headroom > 100 ? 100 : headroom;
    return (coherence * 2 + power + headroom) / 4;
}

/* Decoder P64 -> U85Q -> U50P64 -> D32 (console m, menu DEMOD), kept in NVS TRANSPORT_DEMOD_KEY: live, a
 * verified restart behind the shared 5 s guard; in the menu, applied by the
 * restart on menu exit. */
static void demod_next(void)
{
    const uint8_t next = (uint8_t)((transport_demod() + 1u) % TRANSPORT_DEMODS);
    const bool ok = transport_set_demod(next);
    if (ok) (void)blob_store(TRANSPORT_DEMOD_KEY, &next, sizeof(next));
    printf("DEMOD switch to=%s result=%s active=%s%s\n", transport_demod_name(next), ok ? "ok" : "refused",
           transport_program_name(), ok ? "" : " (guard, fault or rollback: T TRANSPORT and DEMOD)");
}

/* U50P64-R1 follows at most ~5 MHz of instantaneous frequency (loop gain
 * 0.5) and loses to U80P64-R1 from deviation ~1.2 in the host model
 * (research/u50p64.py): on a VTX measured wider than U50P64_MAX_DEV_X100 the
 * session falls back to U80P64-R1. The stored choice is kept: the next boot
 * starts on it again and decides again on its own measurement. */
#define U50P64_MAX_DEV_X100 110
static uint32_t s_demod_fallbacks;
static void demod_deviation_guard(void)
{
    if (transport_demod() != TRANSPORT_DEMOD_U50P64 || s_menu_active) return;
    const int dev = profile_live_deviation_x100();
    if (dev < U50P64_MAX_DEV_X100) return;
    if (!transport_set_demod(TRANSPORT_DEMOD_P64)) return;   /* guard: the next window asks again */
    ++s_demod_fallbacks;
    printf("DEMOD fallback to=%s deviation_x100=%d limit=%d (U50P64-R1 is for deviation <= ~1.0)\n",
           transport_program_name(), dev, U50P64_MAX_DEV_X100);
}

static void after_retune(void)
{
    ++s_control_epoch;
    {
        uint8_t e[3] = {(uint8_t)rf_channel_index()};
        flog_put16(e + 1, rf_frequency_mhz());
        flightlog_event(FLOG_E_CHANNEL, e, sizeof(e));
    }
    s_cfo_khz = 0;
    s_afc_locked = false;
    standard_reset();
    settings_save();
    profile_channel_changed();   /* another channel may carry another VTX */
    if (s_menu_active) menu_render();
    printf("[CHANNEL] %s %u MHz%s\n", rf_channel()->name, rf_channel()->freq_mhz,
           rf_freq_in_spec(rf_channel()->freq_mhz) ? "" : " (above the documented C5 range, not characterised)");
}

/* ---- Channel scanner -------------------------------------------------------
 * RF strength alone let 5 GHz Wi-Fi win (issue #128): a channel only
 * qualifies with analog-video confidence (line-period periodicity), and its
 * carrier must sit within 3 MHz of the channel centre (a VTX also shows on
 * neighbouring channels through the filter, and the 50 ns offset estimate
 * wraps every 20 MHz). Among centred candidates the strongest wins. */
_Static_assert(SCAN_BUF_OFFSET >= CONTROL_BYTES, "scan endpoints must not overlap the control window");
static uint8_t *const s_scan_buf = s_control_scratch + SCAN_BUF_OFFSET;

static analog_video_t scan_confidence(void)
{
    analog_video_t v[3] = {{0}};
    for (unsigned w = 0; w < 3u; ++w) {
        if (w) vTaskDelay(pdMS_TO_TICKS(10));
        if (copy_recent_endpoints(s_scan_buf, SCAN_PAIRS))
            v[w] = analog_video_detect(s_scan_buf, SCAN_PAIRS, c5vrx_phase8_gain_lut);
    }
    analog_video_t a = v[0], b = v[1], c = v[2], t;   /* median by confidence */
    if (a.confidence > b.confidence) { t = a; a = b; b = t; }
    if (b.confidence > c.confidence) { t = b; b = c; c = t; }
    if (a.confidence > b.confidence) { t = a; a = b; b = t; }
    return b;
}

static analog_video_t channel_confidence(uint8_t scan_gain, uint8_t max_gain, int *quality)
{
    vTaskDelay(pdMS_TO_TICKS(90));
    metrics_t m = {0};
    if (copy_control_window(s_window, CONTROL_BYTES)) m = measure_window(s_window, CONTROL_BYTES);
    if (quality) *quality = strength(&m, scan_gain);
    analog_video_t video = scan_confidence();
    /* A far VTX is starved at the scan gain: look again at maximum. */
    if (video.confidence < ANALOG_VIDEO_MIN_CONFIDENCE && m.origin_pm > 500) {
        receiver_set_gain(max_gain);
        vTaskDelay(pdMS_TO_TICKS(20));
        analog_video_t far = scan_confidence();
        receiver_set_gain(scan_gain);
        if (far.confidence > video.confidence) video = far;
    }
    return video;
}

/* Bands the scans cover (fork, menu SCAN > SCAN BANDS): scan_logic.h mask,
 * kept in NVS "scanbands"; every band until one is switched off. */
_Static_assert(FPV_BANDS == SCAN_BANDS && FPV_CHANNELS == SCAN_BANDS * SCAN_BAND_CHANNELS, "scan_logic.h band layout");
static uint8_t s_scan_bands = SCAN_BANDS_ALL;
static bool s_scan_bands_loaded;
uint8_t control_scan_bands(void)
{
    if (!s_scan_bands_loaded) {
        uint8_t m = SCAN_BANDS_ALL;
        if (blob_load("scanbands", &m, 1)) s_scan_bands = scan_bands_valid(m);
        s_scan_bands_loaded = true;
    }
    return s_scan_bands;
}
static void scan_band_toggle_save(unsigned band)
{
    const uint8_t before = control_scan_bands();
    s_scan_bands = scan_band_toggle(before, band);
    if (s_scan_bands != before && !blob_store("scanbands", &s_scan_bands, 1))
        printf("SCAN bands not saved; active for this boot\n");
    printf("SCAN bands=0x%02x (%u channels)%s\n", s_scan_bands, scan_bands_count(s_scan_bands) * SCAN_BAND_CHANNELS,
           s_scan_bands == before ? " unchanged: the last band stays on" : "");
}
static bool scan_channel_enabled(size_t ch) { return scan_band_enabled(control_scan_bands(), (unsigned)ch); }

static void scan(void)
{
    if (!receiver_pause("SCAN")) return;
    const size_t original = rf_channel_index();
    const uint8_t max_gain = rf_gain_table()->max_index, scan_gain = 52u;
    size_t best = original;
    int best_quality = -1, best_video = -1, best_offset = 0x7fffffff;
    s_scan_active = true;
    s_scan_progress = 0;
    receiver_set_gain(scan_gain);   /* every channel compared at one gain */
    for (size_t ch = 0; ch < FPV_CHANNELS; ++ch) {
        s_scan_progress = (unsigned)(ch * 100u / FPV_CHANNELS);
        if (s_menu_active) menu_render();
        if (!scan_channel_enabled(ch)) continue;   /* SCAN BANDS (fork) */
        if (rf_set_channel(ch) != ESP_OK) continue;
        int quality = 0;
        analog_video_t v = channel_confidence(scan_gain, max_gain, &quality);
        if (v.confidence < ANALOG_VIDEO_MIN_CONFIDENCE) continue;
        int off = abs(v.offset_khz);
        printf("SCAN candidate %s %u MHz video=%d offset_khz=%d quality=%d %s\n", rf_channel()->name,
               rf_channel()->freq_mhz, v.confidence, v.offset_khz, quality, v.standard == 1 ? "PAL" : "NTSC");
        bool centred = off <= 3000, best_centred = best_offset <= 3000;
        if ((centred && !best_centred) ||
            (centred == best_centred &&
             (quality > best_quality ||
              (quality == best_quality &&
               (off / 500 < best_offset / 500 ||
                (off / 500 == best_offset / 500 && v.confidence > best_video)))))) {
            best = ch;
            best_quality = quality;
            best_video = v.confidence;
            best_offset = off;
        }
    }
    /* Confirm the winner: still video, still centred. */
    if (best_video >= 0) {
        (void)rf_set_channel(best);
        analog_video_t v = channel_confidence(scan_gain, max_gain, NULL);
        if (v.confidence < ANALOG_VIDEO_MIN_CONFIDENCE || abs(v.offset_khz) > 3000) best_video = -1;
    }
    if (best_video < 0) best = original;
    (void)rf_set_channel(best);
    s_scan_active = false;
    receiver_set_gain(max_gain);
    receiver_resume();
    printf("SCAN result=%s channel=%s\n", best_video < 0 ? "none_kept" : "found", rf_channel()->name);
    after_retune();
}

/* ---- Menu actions ---------------------------------------------------------- */
/* ---- Fast scan (SCAN button on D10, console k) ------------------------------
 * Steps through the channels of the enabled bands in ascending frequency
 * (each frequency once, scan_logic.h), starting at the next frequency up
 * from the current channel and wrapping from the top to the bottom, as fast
 * as the radio allows, and stops on the first channel that carries centred
 * analog video. It loops over the table until it finds one,
 * so with no VTX on it keeps scanning; a SCAN or BOOT press during the scan
 * cancels it and returns to the channel it started on. Pressing SCAN on a
 * found channel scans on from the next one.
 *
 * The full scan() above waits 90 ms per channel and takes a median of three
 * detections; this one settles a few ms, takes the better of two quick
 * detections, and only spends the slow, careful channel_confidence() check
 * on a candidate, so a false hit never stops it. Every detection window is
 * ~205 us of samples (4092 endpoints, >3 video lines) from the live DMA
 * ring, so the time per channel is set by the retune plus the settle
 * delays below. Each sweep logs its time ("FASTSCAN sweep ...").
 *
 * Modification of C5VRX (https://github.com/Twotoz/C5VRX): fast scan mode. */
#define FAST_SCAN_SETTLE_MS      5u   /* after a retune, before sampling */
#define FAST_SCAN_GAIN_SETTLE_MS 3u   /* after the max-gain retry write */
#define FAST_SCAN_GAP_MS         1u   /* between the two quick detections */
#define FAST_SCAN_FOUND_MS    2000u   /* FOUND <channel> screen before live video */

static bool scan_pressed(void) { return s_scan_button_enabled && gpio_get_level(SCAN_BUTTON) == 0; }
/* Either button cancels a scan in progress. */
/* Every channel of the bands chosen in SCAN BANDS is scanned, R8 and E6-E8
 * included (operator request): they sit above Espressif's documented C5
 * range (5885 MHz), are reached by shifting the synthesizer past the last
 * documented centre, and E7 gave consistent false positives in the fast
 * scan. The thorough scan's peak checks also apply to them. */
static bool fast_scan_channel(size_t ch) { return ch < FPV_CHANNELS && scan_channel_enabled(ch); }

static bool boot_pressed(void) { return gpio_get_level(BOOT_BUTTON) == 0 || scan_pressed(); }

static analog_video_t fast_confidence(void)
{
    analog_video_t best = {0};
    for (unsigned w = 0; w < 2u; ++w) {
        if (w) vTaskDelay(pdMS_TO_TICKS(FAST_SCAN_GAP_MS));
        if (!copy_recent_endpoints(s_scan_buf, SCAN_PAIRS)) continue;
        analog_video_t v = analog_video_detect(s_scan_buf, SCAN_PAIRS, c5vrx_phase8_gain_lut);
        if (v.confidence > best.confidence) best = v;
        if (best.confidence >= ANALOG_VIDEO_MIN_CONFIDENCE) break;   /* no need for the second */
    }
    return best;
}

/* While the receiver is paused the live output carries no stable picture,
 * so the goggles show the menu raster's status screen instead (its header
 * shows the channel being checked). Redrawn at most every 100 ms. */
static void fast_scan_screen(unsigned lap, bool force)
{
    static int64_t last_us;
    const int64_t now = esp_timer_get_time();
    if (!force && now - last_us < 100000) return;
    last_us = now;
    char line2[32];
    if (lap) snprintf(line2, sizeof(line2), "NO VIDEO YET, LAP %u", lap + 1u);
    else line2[0] = 0;
    status_screen("SCANNING", "PRESS SCAN TO CANCEL", line2, -1);
}

static bool fast_candidate(analog_video_t v)
{
    return v.confidence >= ANALOG_VIDEO_MIN_CONFIDENCE && abs(v.offset_khz) <= 3000;
}

/* ---- Neighbour check -------------------------------------------------------
 * A VTX is also seen on the channels next to it: the BW40 filter passes a
 * carrier ~20 MHz off, and the 50 ns offset estimate wraps every 20 MHz, so
 * on a neighbour 19-20 MHz away (bands A, B, F, E) the aliased carrier
 * still looks centred and the line periodicity is the same. Video alone
 * cannot tell them apart; the filter can: the real channel puts the carrier
 * in the middle of the passband, a neighbour puts it on the skirt. So on a
 * candidate, every table channel within FAST_SCAN_NEIGHBOUR_MHZ is measured
 * at one gain (lowered first until the candidate does not clip, so a strong
 * VTX does not saturate every channel to the same level) and the one with
 * the most received power that also shows centred video wins. */
#define FAST_SCAN_NEIGHBOUR_MHZ  45u   /* covers the 19/20 and 37/40 MHz neighbours */
#define FAST_SCAN_MEASURE_MS     15u   /* settle before a neighbour measurement */
#define FAST_SCAN_POWER_WINDOWS  8u

/* Mean envelope power x10 and mean clip per mille over a few windows. */
static int fast_power(int *clip_pm)
{
    int sum = 0, clip = 0, n = 0;
    for (unsigned w = 0; w < FAST_SCAN_POWER_WINDOWS; ++w) {
        if (w) vTaskDelay(pdMS_TO_TICKS(1));
        if (!copy_control_window(s_window, CONTROL_BYTES)) continue;
        const metrics_t m = measure_window(s_window, CONTROL_BYTES);
        sum += m.p_median;
        clip += m.clip_pm;
        ++n;
    }
    if (clip_pm) *clip_pm = n ? clip / n : 0;
    return n ? sum * 10 / n : 0;
}

static size_t fast_pick_neighbour(size_t cand, uint8_t scan_gain)
{
    const int f0 = rf_channel_freq(cand);
    size_t list[FPV_CHANNELS];
    unsigned count = 0;
    list[count++] = cand;
    for (size_t i = 0; i < FPV_CHANNELS; ++i) {
        const int f = rf_channel_freq(i);
        if (i == cand || abs(f - f0) > (int)FAST_SCAN_NEIGHBOUR_MHZ || !fast_scan_channel(i)) continue;
        bool dup = false;   /* the same frequency in another band: measure once */
        for (unsigned k = 0; k < count; ++k)
            if (abs((int)rf_channel_freq(list[k]) - f) <= 2) dup = true;
        if (!dup) list[count++] = i;
    }
    if (count == 1u || rf_set_channel(cand) != ESP_OK) return cand;

    /* One comparison gain, below clipping on the candidate. */
    uint8_t gain = scan_gain;
    receiver_set_gain(gain);
    vTaskDelay(pdMS_TO_TICKS(FAST_SCAN_MEASURE_MS));
    int clip = 0;
    (void)fast_power(&clip);
    while (clip > 5 && gain > 14u) {
        gain = (uint8_t)(gain - 6u);
        receiver_set_gain(gain);
        vTaskDelay(pdMS_TO_TICKS(FAST_SCAN_GAIN_SETTLE_MS + 2u));
        (void)fast_power(&clip);
    }

    size_t best = cand;
    int best_power = -1;
    for (unsigned k = 0; k < count; ++k) {
        if (rf_set_channel(list[k]) != ESP_OK) continue;
        fast_scan_screen(0, false);
        vTaskDelay(pdMS_TO_TICKS(FAST_SCAN_MEASURE_MS));
        const int power = fast_power(NULL);
        const analog_video_t v = scan_confidence();   /* median of three */
        const bool video = fast_candidate(v);
        printf("FASTSCAN neighbour %s %u MHz power=%d video=%d offset_khz=%d gain=%u%s\n",
               rf_channel()->name, rf_channel()->freq_mhz, power, v.confidence, v.offset_khz, gain,
               video ? "" : " (no centred video)");
        if (video && power > best_power) { best = list[k]; best_power = power; }
    }
    receiver_set_gain(scan_gain);
    return best;
}

/* The same frequency in the start channel's band, when the table has it
 * (5880 is R7 and F8): a scan does not move the user to another band for
 * nothing. */
static size_t prefer_band_of(size_t ch, size_t original)
{
    const unsigned band = (unsigned)(original / 8u);
    for (size_t i = band * 8u; i < band * 8u + 8u && i < FPV_CHANNELS; ++i)
        if (rf_channel_freq(i) == rf_channel_freq(ch)) return i;
    return ch;
}

/* Pin level of the current channel, dBm x10 (scan_logic.h), at the highest
 * unclipped gain from the top; leaves the gain there. */
static float survey_unclipped(uint8_t *gain);
static int survey_db_x10(float rel);
static int scan_level_now(void)
{
    uint8_t gain = receiver_gain_top();
    receiver_set_gain(gain);
    vTaskDelay(pdMS_TO_TICKS(8));
    return scan_level_dbm_x10(survey_db_x10(survey_unclipped(&gain)));
}

static void level_text(char *buf, size_t size, int dbm_x10)
{
    if (dbm_x10 <= SURVEY_NONE_DB * 10) snprintf(buf, size, "-- DBM");
    else snprintf(buf, size, "%d DBM", (dbm_x10 - (dbm_x10 < 0 ? 5 : -5)) / 10);
}

static void fast_scan(void)
{
    if (!receiver_pause("FASTSCAN")) return;
    const size_t original = rf_channel_index();
    const uint16_t original_mhz = rf_channel_freq(original);
    const uint8_t max_gain = rf_gain_table()->max_index, scan_gain = 52u;
    bool found = false, cancelled = false;
    unsigned sweeps = 0;
    _Static_assert(FPV_CHANNELS <= 64u, "same_vtx is a 64-bit channel mask");
    uint64_t same_vtx = 0;   /* channels whose video resolved to the start channel */
    /* Ascending frequency over the enabled bands, each frequency once
     * (scan_logic.h); the lap starts at the next frequency up. */
    uint16_t freqs[FPV_CHANNELS];
    uint8_t order[FPV_CHANNELS];
    for (size_t i = 0; i < FPV_CHANNELS; ++i) freqs[i] = rf_channel_freq(i);
    const unsigned m = scan_order_build(freqs, FPV_CHANNELS, control_scan_bands(), (unsigned)(original / 8u), order);
    const unsigned last = scan_order_start(order, m, freqs, original_mhz);
    s_scan_active = true;
    s_scan_progress = 0;
    receiver_set_gain(scan_gain);
    vTaskDelay(pdMS_TO_TICKS(FAST_SCAN_SETTLE_MS));
    /* Leaving a channel with video: that VTX is not a result this time. */
    const bool left_video = fast_candidate(fast_confidence());
    printf("FASTSCAN start from=%s %u MHz%s, %u frequencies per lap, ascending (SCAN or BOOT cancels)\n",
           rf_channel()->name, original_mhz, left_video ? " (has video, skipping it)" : "", m);
    fast_scan_screen(0, true);
    unsigned pos = last, steps = 0;
    size_t ch = original;
    int64_t sweep_t0 = esp_timer_get_time();
    while (!found && !cancelled && m) {
        if (steps && steps % m == 0u) {   /* one full lap without video */
            const int64_t us = esp_timer_get_time() - sweep_t0;
            printf("FASTSCAN sweep=%u ms=%lld channels=%u per_channel_us=%lld (no video)\n", ++sweeps,
                   (long long)(us / 1000), m, (long long)(us / m));
            sweep_t0 = esp_timer_get_time();
        }
        ++steps;
        pos = (pos + 1u) % m;
        ch = order[pos];
        if (boot_pressed()) { cancelled = true; break; }
        if (same_vtx & (1ull << ch)) continue;   /* already known: the VTX we left */
        s_scan_progress = (unsigned)(pos * 100u / m);
        if (rf_set_channel(ch) != ESP_OK) continue;
        fast_scan_screen(sweeps, false);
        vTaskDelay(pdMS_TO_TICKS(FAST_SCAN_SETTLE_MS));
        analog_video_t v = fast_confidence();
        if (!fast_candidate(v)) {
            /* A far VTX is starved at the scan gain: one more look at maximum,
             * only when the window shows energy (as scan() does). */
            metrics_t mt = {0};
            if (copy_control_window(s_window, CONTROL_BYTES)) mt = measure_window(s_window, CONTROL_BYTES);
            if (mt.origin_pm > 500) {
                receiver_set_gain(max_gain);
                vTaskDelay(pdMS_TO_TICKS(FAST_SCAN_GAIN_SETTLE_MS));
                analog_video_t far = fast_confidence();
                receiver_set_gain(scan_gain);
                if (far.confidence > v.confidence) v = far;
            }
        }
        if (!fast_candidate(v)) continue;
        /* Candidate: the careful check (median of three, max-gain retry). */
        printf("FASTSCAN candidate %s %u MHz video=%d offset_khz=%d\n", rf_channel()->name,
               rf_channel()->freq_mhz, v.confidence, v.offset_khz);
        fast_scan_screen(sweeps, true);   /* header: the candidate channel */
        if (!fast_candidate(channel_confidence(scan_gain, max_gain, NULL))) continue;
        /* Video here; is it really this channel or the one next to it? */
        const char *cand_name = rf_channel()->name;   /* static table entry */
        const size_t pick = fast_pick_neighbour(ch, scan_gain);
        /* The VTX the scan started on, seen from next door. On the way out
         * it is skipped so every other channel gets its turn; once the lap
         * has come back around (only the start channel's neighbours, or the
         * start channel itself, left), the scan locks back on to it. */
        const bool start_vtx = pick == original || freqs[pick] == original_mhz;
        if (start_vtx && left_video &&
            scan_order_back_around(order, m, freqs, pos, last, original_mhz, FAST_SCAN_NEIGHBOUR_MHZ)) {
            printf("FASTSCAN back around at %s: no other VTX, locking back on to the start channel\n", cand_name);
        } else if (start_vtx && left_video) {
            same_vtx |= 1ull << ch;
            printf("FASTSCAN %s is the start channel's VTX, scanning on\n", cand_name);
            continue;
        }
        const size_t target = start_vtx ? original : prefer_band_of(pick, original);
        if (rf_set_channel(target) != ESP_OK) { (void)rf_set_channel(ch); continue; }
        if (target != ch) printf("FASTSCAN neighbour %s wins over %s\n", rf_channel()->name, cand_name);
        found = true;
    }
    if (cancelled) {
        (void)rf_set_channel(original);
        while (boot_pressed()) vTaskDelay(pdMS_TO_TICKS(TICK_MS));   /* the release is not a new press */
    }
    int level = SURVEY_NONE_DB * 10;
    if (found) {
        /* The live picture cannot carry text (the hardware demodulator feeds
         * the DAC directly), so name the channel and its level first. */
        level = scan_level_now();
        char line1[40], lv[16];
        level_text(lv, sizeof(lv), level);
        snprintf(line1, sizeof(line1), "%s  %u MHZ  %s", rf_channel()->name, rf_channel()->freq_mhz, lv);
        status_screen("FOUND", line1, "PRESS SCAN TO SCAN ON", -1);
        vTaskDelay(pdMS_TO_TICKS(FAST_SCAN_FOUND_MS));
    }
    status_screen_end();   /* back to the live picture */
    s_scan_active = false;
    receiver_set_gain(max_gain);
    receiver_resume();
    printf("FASTSCAN result=%s channel=%s %u MHz level_dbm=%.1f\n", found ? "found" : "cancelled",
           rf_channel()->name, rf_channel()->freq_mhz, level / 10.0);
    after_retune();
}

/* ---- Thorough scan (SCAN button held 0.6 s, console K) --------------------
 * With two or more VTXs on, the fast scan can stop on a channel that only
 * carries another VTX's skirt: between two VTXs ~40 MHz apart a channel
 * sees both carriers ~20 MHz off, both alias to "centred" (the offset
 * estimate wraps every 20 MHz) and their summed power can beat either real
 * channel in the fast scan's +-45 MHz comparison; and two strong VTXs mix in
 * the front end (third-order products at 2f1-f2, 2f2-f1) into extra FM
 * carriers. Either gives a black-and-white or noisy copy of one drone.
 *
 * The thorough scan measures first and decides afterwards:
 * 1. Survey: every distinct table frequency is measured at its own
 *    highest unclipped gain (so a near and a far VTX are both measured
 *    linearly, IMD kept low), referred to the pin with Direct Gain's model
 *    as rx_level.h does, and checked for centred video (median of three).
 * 2. Peaks: a channel is a VTX only where its power is the maximum within
 *    +-15 MHz. The table frequencies in 5645-5885 MHz lie 1-13 MHz apart, so
 *    a skirt or between-two-VTX channel always has a closer, stronger
 *    neighbour. Each peak is re-measured against its neighbours at one gain
 *    (the model is only +-1 dB above G54), then the synthesizer is moved
 *    -2.5/+2.5 MHz: a centred carrier changes little, a carrier on the
 *    filter skirt changes a lot (sparse L band, band edges).
 * 3. Third-order products: a peak at 2A-B (+-5 MHz) of two stronger peaks
 *    and at least 6 dB under both is dropped.
 * Then it locks on to the strongest VTX, or, when the current channel is
 * already one of them, the next one up in frequency: holding SCAN again
 * steps through the drones. ~2-4 s.
 *
 * Modification of C5VRX (https://github.com/Twotoz/C5VRX): thorough scan. */
#define SURVEY_POINTS        FPV_CHANNELS
#define SURVEY_SETTLE_MS     8u     /* after a retune */
#define SURVEY_GAIN_MS       4u     /* after a gain write */
#define SURVEY_WINDOWS       4u     /* control windows per power reading */
#define SURVEY_FOUND_MS    4000u   /* the spectrum before live video */
/* The decisions (peaks, skirt, mixing products, which VTX) and their
 * limits are in scan_logic.h, host-tested in test/test_scan_logic.c. */

static survey_pt_t s_survey[SURVEY_POINTS];

/* Mean DC-removed power at the pin (G83 noise units) of the unclipped
 * probes, and the share of clipped probes in per mille. */
static float survey_power(uint8_t gain, unsigned *clip_pm)
{
    uint32_t sum = 0, n = 0, clipped = 0, total = 0;
    for (unsigned w = 0; w < SURVEY_WINDOWS; ++w) {
        if (w) vTaskDelay(pdMS_TO_TICKS(1));
        if (!copy_control_window(s_window, CONTROL_BYTES)) continue;
        for (size_t at = 0; at + 256u <= CONTROL_BYTES; at += 256u) {
            const dg_observation_t o = dg_measure_gain(s_window + at, 256u, c5vrx_phase8_gain_lut, 0);
            ++total;
            if (o.clip_pm >= 20u) ++clipped;
            else { sum += o.pwr_x16; ++n; }
        }
    }
    if (clip_pm) *clip_pm = total ? (unsigned)(clipped * 1000u / total) : 1000u;
    if (!n) return 0.0f;
    const unsigned max = s_gain.table.max_index;
    const float mean = (float)sum / 16.0f / (float)n - RX_LEVEL_QUANT_CELLS2;
    const float to_pin = powf(10.0f, (float)(s_gain.model_db_q8[max] - s_gain.model_db_q8[gain]) / 2560.0f);
    return mean > 0.0f ? mean * to_pin : 0.0f;
}

static int survey_db_x10(float rel) { return rel > 0.0f ? (int)lroundf(100.0f * log10f(rel)) : SURVEY_NONE_DB; }

/* The highest gain from `*gain` down that does not clip; returns its power. */
static float survey_unclipped(uint8_t *gain)
{
    unsigned clip = 0;
    float rel = survey_power(*gain, &clip);
    while (clip > 100u && *gain > 2u) {
        *gain = (uint8_t)(*gain > 8u ? *gain - 6u : 2u);
        receiver_set_gain(*gain);
        vTaskDelay(pdMS_TO_TICKS(SURVEY_GAIN_MS));
        rel = survey_power(*gain, &clip);
    }
    return rel;
}

static void thorough_screen(const char *line1, const char *line2, int percent)
{
    status_screen("THOROUGH SCAN", line1, line2, percent);
}

/* scan_logic.h's re-measurement: the point at a gain and synthesizer offset. */
typedef struct { unsigned done; } survey_ctx_t;
static int survey_measure(void *ctx, const survey_pt_t *p, uint8_t gain, int offset_khz)
{
    survey_ctx_t *c = ctx;
    if (boot_pressed()) return SURVEY_ABORT;
    ++c->done;
    thorough_screen("CHECKING PEAKS", "PRESS SCAN TO CANCEL", 80 + (int)(c->done > 19u ? 19u : c->done));
    if (rf_set_channel(p->ch) != ESP_OK) return SURVEY_NONE_DB;
    if (offset_khz) rf_set_offset_khz(offset_khz);
    receiver_set_gain(gain);
    vTaskDelay(pdMS_TO_TICKS(SURVEY_SETTLE_MS));
    const int db = survey_db_x10(survey_power(gain, NULL));
    if (offset_khz) rf_set_offset_khz(0);
    return db;
}

static void thorough_scan(void)
{
    if (!receiver_pause("THOROUGH")) return;
    const size_t original = rf_channel_index();
    const uint16_t original_mhz = rf_channel_freq(original);
    const uint8_t max_gain = rf_gain_table()->max_index, top = receiver_gain_top();
    s_scan_active = true;
    s_scan_progress = 0;
    thorough_screen("MEASURING CHANNELS", "RELEASE SCAN", 0);
    while (scan_pressed()) vTaskDelay(pdMS_TO_TICKS(TICK_MS));   /* the hold that started it */
    thorough_screen("MEASURING CHANNELS", "PRESS SCAN TO CANCEL", 0);

    /* Distinct frequencies of the enabled bands, ascending. */
    unsigned n = 0;
    for (size_t ch = 0; ch < FPV_CHANNELS; ++ch)
        if (fast_scan_channel(ch)) n = survey_add(s_survey, n, SURVEY_POINTS, (uint8_t)ch, rf_channel_freq(ch));

    /* 1. Survey: each point at its own highest unclipped gain. */
    bool cancelled = false;
    const int64_t t0 = esp_timer_get_time();
    uint8_t gain = top;
    for (unsigned k = 0; k < n; ++k) {
        survey_pt_t *p = &s_survey[k];
        if (boot_pressed()) { cancelled = true; break; }
        thorough_screen("MEASURING CHANNELS", "PRESS SCAN TO CANCEL", (int)(k * 80u / n));
        if (rf_set_channel(p->ch) != ESP_OK) continue;
        gain = (uint8_t)(gain + 12u > top ? top : gain + 12u);   /* neighbours are alike */
        receiver_set_gain(gain);
        vTaskDelay(pdMS_TO_TICKS(SURVEY_SETTLE_MS));
        p->db_x10 = (int16_t)survey_db_x10(survey_unclipped(&gain));
        p->gain = gain;
        const analog_video_t v = scan_confidence();
        p->video = (int16_t)v.confidence;
        p->off_khz = v.offset_khz;
        printf("THOROUGH survey %s %u MHz gain=%u level_db=%.1f video=%d offset_khz=%d\n", rf_channel()->name,
               p->mhz, p->gain, p->db_x10 / 10.0, p->video, (int)p->off_khz);
    }
    printf("THOROUGH survey points=%u ms=%lld\n", n, (long long)((esp_timer_get_time() - t0) / 1000));

    /* 2-3. Peaks, skirt and mixing products (scan_logic.h). */
    int found = 0;
    if (!cancelled) {
        survey_ctx_t ctx = {0};
        found = survey_decide(s_survey, n, ANALOG_VIDEO_MIN_CONFIDENCE, survey_measure, &ctx);
        cancelled = found < 0;
        printf("THOROUGH decide ms=%lld re-measurements=%u\n",
               (long long)((esp_timer_get_time() - t0) / 1000), ctx.done);
    }
    for (unsigned k = 0; k < n && !cancelled; ++k) {
        const survey_pt_t *p = &s_survey[k];
        if (p->verdict == SURVEY_NO_VIDEO) continue;
        printf("THOROUGH %u MHz %s level_db=%.1f common_gain=%u", p->mhz, survey_verdict_name(p->verdict),
               p->db_x10 / 10.0, p->common_gain);
        if (p->verdict == SURVEY_NOT_PEAK || p->verdict == SURVEY_BEATEN)
            printf(" stronger=%u MHz (%.1f dB)", p->by_mhz, p->other_db_x10 / 10.0);
        if (p->verdict == SURVEY_SKIRT || p->verdict == SURVEY_VTX)
            printf(" minus2.5=%.1f plus2.5=%.1f", p->lo_db_x10 / 10.0, p->hi_db_x10 / 10.0);
        if (p->verdict == SURVEY_IMD) printf(" of=%u,%u MHz", p->by_mhz, p->by2_mhz);
        printf("\n");
    }

    const int pick = cancelled ? -1 : survey_pick(s_survey, n, original_mhz);
    const size_t target = pick >= 0 ? prefer_band_of(s_survey[pick].ch, original) : original;
    (void)rf_set_channel(target);
    receiver_set_gain(max_gain);

    if (cancelled) {
        while (boot_pressed()) vTaskDelay(pdMS_TO_TICKS(TICK_MS));
    } else {
        /* The spectrum: every surveyed level, the VTXs named, the chosen one
         * marked, and the channel it locks on to in the footer. */
        static menu_spectrum_view_t sv;
        memset(&sv, 0, sizeof(sv));
        sv.n = n > MENU_SPECTRUM_MAX ? MENU_SPECTRUM_MAX : n;
        for (unsigned k = 0; k < sv.n; ++k) {
            const survey_pt_t *p = &s_survey[k];
            sv.mhz[k] = p->mhz;
            sv.db_x10[k] = p->db_x10;
            sv.mark[k] = (int)k == pick ? MENU_SPECTRUM_CHOSEN : p->verdict == SURVEY_VTX ? MENU_SPECTRUM_VTX :
                         p->verdict == SURVEY_NO_VIDEO ? MENU_SPECTRUM_QUIET : MENU_SPECTRUM_REJECTED;
            sv.name[k][0] = "RABEFL"[p->ch / 8u % 6u];   /* the table's naming: "F4" */
            sv.name[k][1] = (char)('1' + p->ch % 8u);
            sv.name[k][2] = 0;
        }
        if (pick >= 0) snprintf(sv.name[pick], sizeof(sv.name[pick]), "%s", rf_channel()->name);   /* the band it locks in */
        char lv[16];
        level_text(lv, sizeof(lv), pick >= 0 ? scan_level_dbm_x10(s_survey[pick].db_x10) : SURVEY_NONE_DB * 10);
        if (pick < 0) snprintf(sv.footer, sizeof(sv.footer), "NO VTX, BACK TO %s", rf_channel()->name);
        else snprintf(sv.footer, sizeof(sv.footer), "%s %u  %s  %u OF %d", rf_channel()->name,
                      rf_channel()->freq_mhz, lv, survey_vtx_number(s_survey, n, pick), found);
        spectrum_screen(&sv);
        vTaskDelay(pdMS_TO_TICKS(SURVEY_FOUND_MS));
    }
    status_screen_end();
    s_scan_active = false;
    receiver_resume();
    printf("THOROUGH result=%s vtx=%d channel=%s %u MHz\n", cancelled ? "cancelled" : pick < 0 ? "none" : "found",
           cancelled ? 0 : found, rf_channel()->name, rf_channel()->freq_mhz);
    after_retune();
}

static void cycle_video_standard(void)
{
    menu_set_standard_mode(s_std_mode == STD_MODE_AUTO ? STD_MODE_NTSC :
                           s_std_mode == STD_MODE_NTSC ? STD_MODE_PAL : STD_MODE_AUTO);
    settings_save();
}

/* AFC OFF returns the synthesizer to the exact channel centre (0 kHz offset). */
/* Menu choices kept across reboots (settings prefs). */
static void prefs_save(void)
{
    const uint8_t gain = receiver_gain_mode();
    const settings_prefs_t p = {SETTINGS_PREFS_VERSION, (int8_t)profile_selected(),
                                receiver_gain_mode_auto(gain) ? gain : (uint8_t)GAIN_MODE_DEFAULT,
                                (uint8_t)phy_dfilt_mode()};
    settings_prefs_store(&p);
}

/* Menu PHY FILT: the digital RX filter mode 12 -> 0 -> 4 -> 8 (saved;
 * phy.h). A different transfer function changes the receiver noise
 * (PR #244: +0.24..+0.73 dB between modes) and the IQ the DC servo trims,
 * so the gain observation restarts on the new mode. */
static void cycle_dfilt(void)
{
    const int want = phy_dfilt_next(phy_dfilt_mode());
    const bool ok = phy_dfilt_select(want);
    receiver_dc_reset_all();
    if (ok) prefs_save();
    printf("[DFILT] mode=%d requested=%d applied=%u hw=%d (saved; boot default %d)\n", phy_dfilt_mode(), want,
           ok, phy_dfilt_hw_mode(), PHY_DFILT_MODE_DEFAULT);
}

static void toggle_afc(void)
{
    s_afc_enabled = !s_afc_enabled;
    s_afc_locked = false;
    s_cfo_khz = 0;
    if (!s_afc_enabled && rf_offset_khz() != 0) {
        rf_set_offset_khz(0);
        s_last_gain_write_us = esp_timer_get_time();
        ++s_gain_epoch;
    }
    ++s_control_epoch;
    const uint8_t off = !s_afc_enabled;
    (void)blob_store("afc_off", &off, 1);
    printf("[AFC] mode=%s offset_khz=%d\n", s_afc_enabled ? "ON" : "OFF", rf_offset_khz());
}

/* Press: the next row, in the CALIBRATE submenu while it is open. */
static void menu_next(void)
{
    s_exp_failed = false;
    if (s_exp_sub >= 0) s_exp_sub = (s_exp_sub + 1) % EXP_MENU_ITEMS;
    else if (s_cal_sub >= 0) s_cal_sub = (s_cal_sub + 1) % MENU_CAL_ITEMS;
    else if (s_scan_sub >= 0) s_scan_sub = (s_scan_sub + 1) % MENU_SCANSUB_ITEMS;
    else s_menu_cursor = (s_menu_cursor + 1) % MENU_ITEMS;
    menu_render();
}

static void menu_action(void)
{
    if (s_exp_sub >= 0) {
        const unsigned k = (unsigned)s_exp_sub;
        uint8_t before[EXP_ITEMS], after[EXP_ITEMS];
        experimental_snapshot(before);
        s_exp_failed = false;
        if (k == EXP_BACK) s_exp_sub = -1;
        else if (k == EXP_RESET) {
            experimental_reset();
            receiver_set_gain_mode(GAIN_MODE_DEFAULT, true);
            if (!phy_dfilt_select(PHY_DFILT_MODE_DEFAULT)) s_exp_failed = true;
            if (!s_afc_enabled) toggle_afc();
            if (!transport_set_demod(TRANSPORT_DEMOD_DEFAULT)) s_exp_failed = true;
            else { const uint8_t d = TRANSPORT_DEMOD_DEFAULT; (void)blob_store(TRANSPORT_DEMOD_KEY, &d, 1); }
            prefs_save();
        }
        else if (k == EXP_DAC) menu_dac_step();
        else if (k == EXP_GAIN) { receiver_set_gain_mode(receiver_gain_mode_next(receiver_gain_mode()), true); prefs_save(); }
        else if (k == EXP_DFILT) cycle_dfilt();
        else if (k == EXP_AFC) toggle_afc();
        else if (k == EXP_DEMOD) demod_next();
        else if (k < EXP_ITEMS) s_exp_failed = !experimental_set(k, (experimental_get(k) + 1u) % experimental_items[k].count);
        experimental_snapshot(after);
        for (unsigned i = 0; i < EXP_IQ_CORR; ++i) if (before[i] != after[i]) {
            const uint8_t e[] = {(uint8_t)i, before[i], after[i], 1};
            flightlog_event(FLOG_E_EXP, e, sizeof(e));
        }
        experimental_log_state();
        menu_render();
        return;
    }
    if (s_cal_sub >= 0) {   /* CALIBRATE submenu: QUICK = console F, FULL = console B */
        const int k = s_cal_sub;
        s_cal_sub = -1;
        if (k == MENU_CAL_QUICK) { menu_close(); filter_request(); return; }        /* runs once the menu is closed */
        if (k == MENU_CAL_FULL) { menu_close(); filter_request_full(); return; }
        menu_render();
        return;
    }
    if (s_scan_sub >= 0) {   /* SCAN submenu (fork): SCAN NOW, a band ON/OFF, BACK */
        const int k = s_scan_sub;
        if (k == MENU_SCANSUB_NOW) { s_scan_sub = -1; scan(); }
        else if (k == MENU_SCANSUB_BACK) s_scan_sub = -1;
        else scan_band_toggle_save((unsigned)(k - MENU_SCANSUB_BAND0));
        if (s_menu_active) menu_render();
        return;
    }
    switch (s_menu_cursor) {
    case MENU_BAND: rf_next_band(); after_retune(); break;
    case MENU_CHANNEL: rf_next_channel(); after_retune(); break;
    case MENU_SCAN: s_scan_sub = MENU_SCANSUB_NOW; break;   /* fork: SCAN NOW and SCAN BANDS */
    case MENU_FILTER: (void)profile_select_cycle(); prefs_save(); break;
    case MENU_AFC: toggle_afc(); break;
    case MENU_DFILT: cycle_dfilt(); break;
    case MENU_EXPERIMENTAL: s_exp_sub = 0; break;
    case MENU_CALIBRATE:
        s_cal_sub = calibration_dc_full_recommended() ? MENU_CAL_FULL : MENU_CAL_QUICK;
        break;
    case MENU_OUTPUT: (void)transport_set_output((transport_output() + 1u) % OUTPUT_LEVELS); break;
    case MENU_GAIN: receiver_set_gain_mode(receiver_gain_mode_next(receiver_gain_mode()), true); prefs_save(); break;
    case MENU_DEMOD: demod_next(); break;   /* applied by the verified restart on menu exit */
    case MENU_DAC: menu_dac_step(); break;
    case MENU_VIDEO:
        cycle_video_standard();
        break;
    default: menu_close(); return;
    }
    if (s_menu_active) menu_render();
}

static void command(int c, unsigned *menu_idle)
{
    *menu_idle = 0;
    if (menu_status_active()) {   /* a calibration owns the picture */
        printf("COMMAND %c refused=busy (a calibration or lane test owns the picture; retry when it ends)\n", c);
        return;
    }
    switch (c) {
    case 'G': receiver_set_gain_mode(receiver_gain_mode_next(receiver_gain_mode()), true); prefs_save(); break;
    /* Decoder P64 -> U85Q -> U50P64: a verified restart behind the shared 5 s guard. */
    case 'm': demod_next(); break;
    /* Bench: the real gain step of every table row pair (receiver.c). */
    case 'Q': receiver_pair_sweep_toggle(); break;
    /* DAC self-test: open the menu on DAC TEST, then step like a hold. */
    case 'Z':
        if (!s_menu_active && !menu_open_checked()) break;
        if (s_exp_sub != EXP_DAC || s_cal_sub >= 0 || s_scan_sub >= 0) { s_cal_sub = -1; s_scan_sub = -1; s_menu_cursor = MENU_EXPERIMENTAL; s_exp_sub = EXP_DAC; menu_render(); }
        else menu_dac_step();
        break;
    case 'o': if (s_menu_active) menu_close(); else (void)menu_open_checked(); break;
    case 'e': menu_close(); break;  /* idempotent web-menu EXIT */
    case 'v': cycle_video_standard(); break;
    case 'f': (void)profile_select_cycle(); prefs_save(); if (s_menu_active) menu_render(); break;   /* menu FILTER hold */
    case 'n': if (s_menu_active) menu_next(); break;
    case 'x': if (s_menu_active) menu_action(); break;
    case 'c': rf_next_channel(); after_retune(); break;
    case 'b': rf_next_band(); after_retune(); break;
    case 's': scan(); break;
    case 'k': fast_scan(); break;   /* same as a SCAN button (D10) press */
    case 'K': thorough_scan(); break;   /* same as holding SCAN 0.6 s */
    case 'A': {
        profile_set_live_mode(!profile_live_mode());
        printf("PROFILE live switch %s (saved): %s\n", profile_live_mode() ? "ON" : "OFF",
               profile_live_mode() ? "widen after one reliable result, narrow after two agreeing results"
                                   : "report only, PENDING for the next boot or CALIBRATE");
        break;
    }
    case 'g': {
        unsigned next = (transport_output() + 1u) % OUTPUT_LEVELS;
        bool ok = transport_set_output(next);
        printf("OUTPUT manual %s result=%s wait_ms=%lu%s\n", transport_output_name(),
               ok ? "applied" : "refused", (unsigned long)transport_switch_wait_ms(),
               transport_output() == 9 ? " (low swing: halves noise & clipping; requires sensitive sync)" :
               (transport_output() ? " WARNING: may clip wide VTX; verify sync/white into 75 ohm" : ""));
        if (s_menu_active) menu_render();
        break;
    }
    default: break;
    }
}

static uint32_t afc_context(void)
{
    const uint32_t parts[5] = {(uint32_t)rf_channel_index(), s_control_epoch, (uint32_t)rf_offset_khz(),
                               rf_table_generation(), phy_generation()};
    uint32_t h = 2166136261u;
    for (unsigned k = 0; k < 5u; ++k) h = (h ^ parts[k]) * 16777619u;
    return h;
}

/* End-to-end video quality, one-second periods (video_quality.h). */
static vq_acc_t s_vq_acc;
static vq_t s_vq;
static uint32_t s_vq_periods;

/* copy_snapshot() under the same scheduler hold as copy_control_window():
 * a preempted copy fails its overrun check. */
/* Picture measure totals and its CPU cost per window (T PICTURE). */
static struct { picture_state_t state; uint32_t found, expected, windows, us_max; uint64_t us_sum; } s_pic;

/* AUTO OUTPUT (output_auto.h): the video level from the measured sync tip,
 * sync depth and peak white of the live decoder. Context: the channel and
 * the decoder; another one starts from the manual level again. */
static output_auto_t s_out_auto;
static uint32_t s_out_auto_key = UINT32_MAX;
static uint32_t s_out_auto_windows, s_out_auto_refused;
static void output_auto_service(bool sync_confirmed, const afc2_result_t *r, bool picture, const picture_sync_t *ps,
                                int64_t now)
{
    const bool on = experimental_get(EXP_OUTPUT_AUTO) != 0u && transport_output() == 0u && !s_menu_active;   /* OFF by default */
    const uint32_t key = (uint32_t)rf_channel_index() << 8 | transport_demod();
    if (!on || key != s_out_auto_key) {
        /* Back to the manual level first; a refusal (the shared guard) is
         * tried again on the next window. Then measure this context afresh. */
        if (s_menu_active) return;
        if (!transport_set_output_affine(0u)) return;
        if (s_out_auto.word) printf("OUTPUT auto reset (%s)\n", on ? "context" : "off");
        output_auto_reset(&s_out_auto);
        s_out_auto_key = on ? key : UINT32_MAX;
        return;
    }
    /* The remembered word must be the one that is live: a manual OUTPUT
     * cycled away from 1.0x and back inside one menu visit, or a rollback of
     * another restart, clears the affine word while channel and decoder stay
     * the same. Without this the next candidates matched the remembered word
     * and AUTO OUTPUT never applied again in that context. */
    if (s_out_auto.word && transport_output_word() != s_out_auto.word) {
        printf("OUTPUT auto reset (live output changed)\n");
        output_auto_reset(&s_out_auto);
    }
    /* Confirmed sync below blanking, at least 80 % of this window's sync
     * pulses, levels apart from the bulk: else nothing is learned. */
    if (!sync_confirmed || r->polarity >= 0 || !picture || !s_pic.state.levels || !ps->expected ||
        ps->found * 5u < ps->expected * 4u) return;
    const int32_t depth_khz = r->porch_khz - r->sync_khz;
    if (depth_khz <= 0) return;
    ++s_out_auto_windows;
    /* DAC codes x4: 63 codes over -6..+9 MHz. */
    const unsigned depth_x4 = (unsigned)(depth_khz * 252 / 15000);
    unsigned word;
    if (!output_auto_observe(&s_out_auto, s_pic.state.tip_x4, s_pic.state.top_x4, depth_x4, now, &word)) return;
    if (transport_set_output_affine(word)) {
        output_auto_applied(&s_out_auto, word, now);
        const uint8_t e[3] = {(uint8_t)output_affine_gain_q3(word), (uint8_t)output_affine_tip(word),
                              (uint8_t)(s_out_auto.last_depth_x4 > 255u ? 255u : s_out_auto.last_depth_x4)};
        flightlog_event(FLOG_E_OUTPUT_AUTO, e, sizeof(e));
        printf("OUTPUT auto gain_x8=%u src_tip=%u depth_x4=%u span_x4=%u (%s)\n", output_affine_gain_q3(word),
               output_affine_tip(word), s_out_auto.last_depth_x4, s_out_auto.last_span_x4, transport_output_name());
    } else ++s_out_auto_refused;   /* guard or rollback: the candidate stays, the next batch asks again */
}
void output_auto_print(void)
{
    printf("OUTPUT_AUTO enabled=%u word_gain_x8=%u src_tip=%u batches=%lu rejected=%lu applied=%lu refused=%lu "
           "windows=%lu tip_x4=%u depth_x4=%u span_x4=%u live=%s\n", experimental_get(EXP_OUTPUT_AUTO) != 0u,
           s_out_auto.word ? output_affine_gain_q3(s_out_auto.word) : 8u, s_out_auto.word ? output_affine_tip(s_out_auto.word) : 0u,
           (unsigned long)s_out_auto.batches, (unsigned long)s_out_auto.rejected, (unsigned long)s_out_auto.applied,
           (unsigned long)s_out_auto_refused, (unsigned long)s_out_auto_windows, s_out_auto.last_tip_x4,
           s_out_auto.last_depth_x4, s_out_auto.last_span_x4, transport_output_name());
}

static bool copy_afc_window(uint8_t *dst)
{
    vTaskSuspendAll();
    const bool ok = copy_snapshot(dst);
    (void)xTaskResumeAll();
    return ok;
}

static void control_task(void *arg)
{
    (void)arg;
    afc2_ctrl_t afc = {.target_khz = AFC_PORCH_TARGET_KHZ, .sign = s_afc_sign, .sign_state = s_afc_sign_state};
    uint8_t seen_sign_state = afc.sign_state;
    bool own_write = false;
    uint8_t afc_lost = 0;
    unsigned settle = RETUNE_SETTLE_TICKS, btn = 0, boot_grace = 20, menu_idle = 0, menu_refresh = 0;
    bool long_fired = false, was_locked = false;
    unsigned scan_btn = 0;
    bool scan_long = false;
    uint32_t seen_phy = phy_generation(), seen_control = s_control_epoch;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(TICK_MS));
        int c;
        experimental_poll();
        for (unsigned k = 0; k < 8 && xQueueReceive(s_commands, &c, 0) == pdTRUE; ++k) command(c, &menu_idle);

        /* BOOT button: short = next channel (menu: next item); 0.6 s = menu
         * (menu: do the selected item). */
        /* A calibration status screen or the boot logo owns the picture: no
         * menu, no idle exit. */
        if (menu_status_active() || menu_splash_active()) {
            btn = 0; scan_btn = 0; scan_long = false; long_fired = false; menu_idle = 0; continue;
        }
        if (boot_grace) { --boot_grace; btn = 0; long_fired = false; }
        else if (gpio_get_level(BOOT_BUTTON) == 0) {
            ++btn;
            menu_idle = 0;
            if (btn >= LONG_TICKS && !long_fired) {
                long_fired = true;
                if (!s_menu_active) (void)menu_open_checked();
                else menu_action();
            }
        } else if (btn) {
            if (!long_fired && btn >= 2) {
                if (s_menu_active) menu_next();
                else { rf_next_channel(); after_retune(); }
            }
            btn = 0;
            long_fired = false;
        }
        /* SCAN button (D10): a press of 0.1 s or more starts the fast scan on
         * release, holding it 0.6 s the thorough scan; a press during the scan cancels it (fast_scan waits for the
         * release). Ignored while the menu is open. */
        if (!boot_grace && scan_pressed()) {
            /* Held 0.6 s: the thorough scan starts at once (it waits for
             * the release itself). */
            if (++scan_btn == LONG_TICKS && !s_menu_active) { scan_long = true; thorough_scan(); }
        } else if (scan_btn) {
            if (!scan_long && scan_btn >= 2 && !s_menu_active) fast_scan();
            scan_btn = 0;
            scan_long = false;
        }
        if (s_menu_active) {
            /* The dBm on the CHANNEL page: the gain observer stands still in
             * the menu, so its control windows feed the level, rolled once a
             * second (20 ticks). */
            static uint8_t level_ticks;
            if (copy_control_window(s_window, CONTROL_BYTES)) receiver_level_feed(s_window, CONTROL_BYTES);
            if (++level_ticks >= 20u) { level_ticks = 0; receiver_level_roll(false, false); }
            /* A multimeter needs longer than 30 s; the page is only reached
             * by pressing through the menu. */
            const unsigned idle_limit = (s_exp_sub == EXP_DAC || s_menu_cursor == MENU_DAC) ? DAC_IDLE_TICKS : MENU_IDLE_TICKS;
            if (++menu_idle >= idle_limit) {
                menu_close();
                printf("[MENU] closed after %u s idle\n", idle_limit * TICK_MS / 1000u);
            }
            else if (++menu_refresh >= 5) { menu_refresh = 0; menu_render(); }
        } else menu_idle = menu_refresh = 0;

        transport_poll_faults();
        if (phy_generation() != seen_phy || s_control_epoch != seen_control) {
            seen_phy = phy_generation();
            seen_control = s_control_epoch;
            s_cfo_khz = 0;
            afc2_ctrl_invalidate(&afc);
            settle = own_write ? 2u : RETUNE_SETTLE_TICKS;
        }
        uint32_t gain_epoch = s_gain_epoch, ctx = afc_context();
        if (s_scan_active) {
            afc2_ctrl_invalidate(&afc);
            memset(&s_afc_evidence, 0, sizeof(s_afc_evidence));
            s_afc_evidence.window="scan"; s_afc_evidence.held="scan";
            s_afc_evidence.cn_x10=CN_UNKNOWN_X10;
            diag_window(false, false, false);
            continue;
        }
        const bool copied = copy_control_window(s_window, CONTROL_BYTES);
        metrics_t m = {0};
        if (copied) {
            m = measure_window(s_window, CONTROL_BYTES);
            s_signal_strength = (s_signal_strength * 3 + strength(&m, s_current_gain) + 2) / 4;
        }

        /* AFC: burst/line-timing-confirmed sync/porch levels, never the
         * scene-biased FM slope; acquisition only, sticky once locked. */
        if (afc2_ctrl_sync(&afc, ctx, own_write)) { s_afc_locked = false; afc_lost = 0; }
        own_write = false;
        int64_t now = esp_timer_get_time();
        /* Preserve the receiver-settling gate independently of the retired
         * kp ladder: AFC must never use samples spanning a gain/context write. */
        const bool receiver_ok = copied && settle == 0 && ctx == afc_context() && !phy_busy() &&
                                 now - s_last_gain_write_us >= 5000;
        /* The AFC window holds 3.2 lines, not the 1.6 of one descriptor:
         * without a detected burst a sync counts only with a second one a
         * line earlier, which one descriptor contains in ~43 % of windows
         * (board IQ replay 2026-10-26: 45 % vs 30/30 snapshots). It ends
         * where the active descriptor began, so it covers s_window. */
        const bool afc_copied = receiver_ok && copy_afc_window(s_afc_window);
        bool window_ok = afc_copied && afc2_envelope_stationary(s_afc_window, AFC_WINDOW_BYTES);
        /* Picture measure (picture_sync.h): every live window, also those the
         * AFC leaves out (a gain write, settle, fading): the goggles see those. */
        picture_sync_t ps = {0, 0};
        bool picture = false;
        if (copied && !s_menu_active && (afc_copied || copy_afc_window(s_afc_window))) {
            unsigned bits;
            const uint16_t *lut = transport_decoder_lut(&bits);
            if (lut) {
                const int64_t t0 = esp_timer_get_time();
                ps = picture_sync_window(&s_pic.state, s_afc_window, AFC_WINDOW_BYTES, lut, bits);
                picture = true;
                const uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
                if (ps.expected) diag_picture(ps.found, ps.expected);
                s_pic.found += ps.found; s_pic.expected += ps.expected; ++s_pic.windows;
                s_pic.us_sum += us;
                if (us > s_pic.us_max) s_pic.us_max = us;
            }
        }
        const char *afc_window_reason = !copied ? "copy_missing" : settle ? "settle" :
            ctx != afc_context() ? "context" : phy_busy() ? "phy_busy" : !receiver_ok ? "gain_settle" :
            !afc_copied ? "afc_copy_missing" : !window_ok ? "nonstationary" : "measured";
        if (settle) --settle;
        afc2_result_t r = {0};
        if (window_ok) {
            r = afc2_measure(s_afc_window, AFC_WINDOW_BYTES, c5vrx_phase8_gain_lut);
            afc2_ctrl_observe_at(&afc, &r, (uint64_t)now);
            vq_add(&s_vq_acc, &r);
        } else afc2_ctrl_miss(&afc);   /* settle and context changes reset via afc2_ctrl_sync */
        if (vq_close(&s_vq_acc, now, &s_vq)) ++s_vq_periods;
        if (copied) s_cfo_khz = r.porch_pairs ? r.porch_khz : 0;
        /* Burst or line timing confirmed the syncs (afc2_measure). */
        bool valid = window_ok && r.lines && r.standard && r.porch_pairs && r.sync_pairs;
        const bool qualified=valid && r.polarity && gain_epoch==s_gain_epoch && ctx==afc_context();
        if (s_afc_evidence.context != ctx) s_afc_evidence.qualified_us=0;
        if (qualified) {
            s_afc_evidence.qualified_us=(uint64_t)now;
            s_afc_evidence.qualified_gain_epoch=gain_epoch;
            s_afc_evidence.raw_porch_khz=r.porch_khz;
            s_afc_evidence.residual_khz=r.porch_khz-afc.target_khz;
        }
        if (valid) { s_last_video_us = now; standard_vote(r.standard); profile_observe(&r); }
        output_auto_service(valid && gain_epoch == s_gain_epoch, &r, picture, &ps, now);
        demod_deviation_guard();
        if (!s_afc_enabled && rf_offset_khz() != 0) {
            rf_set_offset_khz(0);
            s_last_gain_write_us = esp_timer_get_time();
            ++s_gain_epoch;
        }
        bool was = s_afc_locked;
        if (!s_afc_enabled) { s_afc_locked = false; afc_lost = 0; }
        else if (copied) s_afc_locked = afc2_native_lock(s_afc_locked, valid, afc2_ctrl_can_lock(&afc, true), afc.n, &afc_lost);
        if (was && !s_afc_locked) afc2_ctrl_reacquire(&afc);
        /* Re-acquisition retunes only on a strong carrier: at the range edge
         * the porch estimate is pulled toward the receiver centre and would
         * walk the offset the wrong way (cn_estimate.h, afc_bias.py). A weak
         * window still feeds the estimate history, it just cannot step. */
        const int cn_x10 = receiver_obs_cn_x10();
        const char *afc_held = !s_afc_enabled ? "afc_off" : s_afc_locked ? "sticky_lock" : !valid ? "window" : s_menu_active ? "menu" : "actuator";
        if (s_afc_enabled && !s_afc_locked && valid && !s_menu_active &&
            phy_try_actuator(phy_generation())) {
            int32_t step = 0;
            const bool strong = receiver_obs_cn_x10() >= AFC_MIN_CN_X10;   /* noise-referenced power C/N */
            if (afc2_ctrl_decide(&afc, gain_epoch == s_gain_epoch && strong, &step)) {
                rf_set_offset_khz(rf_offset_khz() + (int)step);
                s_last_gain_write_us = esp_timer_get_time();   /* restore re-forces gain */
                ++s_gain_epoch;
                ++s_afc_corrections;
                own_write = true;
                afc_held="stepped";
                printf("[AFC] step_khz=%ld offset_khz=%d cn_est_x10=%d coherence=%d gain=%u\n", (long)step,
                       rf_offset_khz(), cn_x10, s_obs_coherence, s_current_gain);
            } else if (!strong && afc2_ctrl_stable(&afc, &step) &&
                       (step > AFC2_CTRL_DEADBAND_KHZ || step < -AFC2_CTRL_DEADBAND_KHZ)) {
                ++s_afc_weak_skips;    /* would have stepped on a weak carrier */
            }
            if (!own_write) {
                int32_t median=0;
                afc_held=gain_epoch != s_gain_epoch ? "gain_changed" : !strong ? "weak_or_unknown_cn" :
                    afc.n<AFC2_CTRL_SAMPLES ? "collecting" : !afc2_ctrl_stable(&afc,&median) ? "unstable" :
                    (median>=-AFC2_CTRL_DEADBAND_KHZ && median<=AFC2_CTRL_DEADBAND_KHZ) ? "deadband" : "correction_budget";
            }
            phy_end_actuator();
        }
        s_afc_evidence.history=afc2_ctrl_evidence(&afc,(uint64_t)now);
        s_afc_evidence.sampled_us=(uint64_t)now;
        s_afc_evidence.context=ctx;
        s_afc_evidence.cn_x10=cn_x10;
        s_afc_evidence.latest_valid=qualified;
        s_afc_evidence.sticky_lock=s_afc_locked;
        s_afc_evidence.window=qualified ? "valid" : valid ? "stale_gain_or_context" : window_ok ? "no_confirmed_sync" : afc_window_reason;
        s_afc_evidence.held=afc_held;
        if (afc.sign_state != seen_sign_state) {
            seen_sign_state = afc.sign_state;
            s_afc_sign_state = afc.sign_state;
            printf("[AFC] offset sign %s: %+d\n", afc.sign_state == AFC2_SIGN_FLIPPED ? "FLIPPED" : "confirmed",
                   afc.sign < 0 ? -1 : 1);
            int8_t sign = afc.sign < 0 ? -1 : 1;
            if (!s_afc_sign_saved || sign != s_afc_sign) {
                s_afc_sign = sign;
                s_afc_sign_saved = blob_store("afc_sign", &sign, 1);
            }
        }
        diag_window(window_ok, valid, own_write);   /* own_write: an AFC step this window */
        if (s_afc_locked && !was_locked)
            printf("[VIDEO] locked %s %u MHz %s offset_khz=%d gain=%u\n", rf_channel()->name,
                   rf_channel()->freq_mhz, r.standard == 2 ? "PAL" : "NTSC", rf_offset_khz(), s_current_gain);
        was_locked = s_afc_locked;
    }
}

void control_start(void)
{
    const gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << BOOT_BUTTON) |
                        (experimental_clock_d10() ? 0ULL : 1ULL << SCAN_BUTTON),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&cfg);
    s_scan_button_enabled = !experimental_clock_d10();
    printf("[SCAN BUTTON] D10/GPIO10 %s\n", s_scan_button_enabled ? "enabled (to GND, internal pull-up)"
                                                                     : "disabled: Clock Pin D10 is ON");
    if (!blob_load("last_std", &s_last_std, 1)) s_last_std = 0xFF;
    uint8_t afc_off = 0;
    if (blob_load("afc_off", &afc_off, 1)) s_afc_enabled = !afc_off;
    profile_set_live_mode(experimental_get(EXP_AUTO_PROFILE) != 0);
    experimental_log_state();
    int8_t sign;
    if (blob_load("afc_sign", &sign, 1) && (sign == 1 || sign == -1)) {
        s_afc_sign = sign;
        s_afc_sign_state = AFC2_SIGN_CONFIRMED;
        s_afc_sign_saved = true;
    }
    /* Queue storage shares the early reservation: the optional splash must
     * not consume the final heap bytes needed by control startup either. */
    s_commands = xQueueCreateStatic(16, sizeof(int), s_control_memory->command_storage,
                                   &s_control_memory->commands);
    ESP_ERROR_CHECK(s_commands ? ESP_OK : ESP_ERR_NO_MEM);
    /* IDF task stack depths are bytes. Reserve before driver allocations,
     * then supply that same 6144-byte stack and TCB without another malloc. */
    ESP_ERROR_CHECK(control_prepare() &&
        xTaskCreateStatic(control_task,"control",CONTROL_STACK_BYTES,NULL,3,
            s_control_memory->stack,&s_control_memory->task)!=NULL ? ESP_OK:ESP_ERR_NO_MEM);
}

/* Status beat for the web menu (web/receiver-console.js): one short line
 * every 2 s from the console task, so the menu follows the receiver
 * without a status request. Read-only. */
void control_print_beat(void)
{
    if (experimental_mask()) printf("EXP active=0x%08lx reboot=%u\n", (unsigned long)experimental_mask(), experimental_reboot_needed());
    /* video: confirmed sync within 0.5 s (the web menu's VIDEO/SEARCH);
     * afc_locked alone said SEARCH over a good picture without a lock. */
    const int64_t video_at = s_last_video_us;
    printf("STATUS channel=%s freq=%u afc_locked=%u video=%u standard=%s detected=%s signal=%d menu=%u mode=%s demod=%s "
           "output=%s live=%u busy=%u fw=%s\n",
           rf_channel()->name, rf_frequency_mhz(), s_afc_locked,
           video_at && esp_timer_get_time() - video_at < 500000,
           s_std_mode == STD_MODE_AUTO ? "AUTO" : s_std_mode == STD_MODE_PAL ? "PAL" : "NTSC",
           s_detected_std_valid ? (s_detected_std == VIDEO_STD_PAL ? "PAL" : "NTSC") : "none",
           s_signal_strength, s_menu_active, profile_name(profile_active()), transport_program_name(), transport_output_name(),
           profile_live_mode(), menu_status_active(), firmware_id());
}

void control_flog_afc(int16_t *offset_khz, int16_t *residual_khz, uint32_t *corrections)
{
    *offset_khz = (int16_t)rf_offset_khz();
    *residual_khz = (int16_t)s_afc_evidence.residual_khz;
    *corrections = s_afc_corrections;
}

/* End-to-end video quality of the last second (video_quality.h). */
void control_video_quality(vq_t *out) { vTaskSuspendAll(); *out = s_vq; (void)xTaskResumeAll(); }

void control_print(void)
{
    vTaskSuspendAll();
    const afc_evidence_snapshot_t afc_snapshot=s_afc_evidence;
    const uint64_t afc_now=(uint64_t)esp_timer_get_time();
    const bool afc_context_current=afc_snapshot.context==afc_context();
    const bool afc_gain_current=afc_snapshot.qualified_us && afc_snapshot.qualified_gain_epoch==s_gain_epoch;
    (void)xTaskResumeAll();
    const afc2_evidence_t evidence=afc_snapshot.history;
    printf("AFC_EVIDENCE latest_valid=%u context_current=%u qualified_gain_current=%u sticky_lock=%u target_khz=%d "
           "last_qualified_raw_porch_khz=%ld last_qualified_residual_khz=%ld qualified_age_ms=%lld sample_age_ms=%lld "
           "n=%u timestamped=%u stable=%u median_residual_khz=%ld mad_khz=%ld oldest_age_ms=%lld newest_age_ms=%lld "
           "cn_x10=%d window=%s held=%s reference=porch_not_rf_truth\n",
           afc_snapshot.latest_valid, afc_context_current, afc_gain_current, afc_snapshot.sticky_lock, AFC_PORCH_TARGET_KHZ,
           (long)afc_snapshot.raw_porch_khz, (long)afc_snapshot.residual_khz,
           (long long)afc2_evidence_age_ms(afc_context_current && afc_gain_current ? afc_snapshot.qualified_us : 0,afc_now),
           (long long)afc2_evidence_age_ms(afc_snapshot.sampled_us,afc_now),
           evidence.n, evidence.timestamped, evidence.stable, (long)evidence.median_khz, (long)evidence.mad_khz,
           (long long)afc2_evidence_age_ms(evidence.oldest_us,afc_now),
           (long long)afc2_evidence_age_ms(evidence.newest_us,afc_now),
           afc_snapshot.cn_x10, afc_snapshot.window, afc_snapshot.held);
    printf("CONTROL channel=%s freq=%u offset_khz=%d cfo_khz=%d afc_locked=%u afc_corrections=%u "
           "afc_weak_skips=%u afc_sign=%+d(%s) standard=%s detected=%s signal=%d menu=%u deviation_x100=%d mode=%s "
           "demod=%s busy=%u\n",
           rf_channel()->name, rf_frequency_mhz(), rf_offset_khz(), s_cfo_khz, s_afc_locked,
           s_afc_corrections, s_afc_weak_skips, s_afc_sign,
           s_afc_sign_state == AFC2_SIGN_FLIPPED ? "flipped" : s_afc_sign_state == AFC2_SIGN_CONFIRMED ? "confirmed" :
           "unverified", s_std_mode == STD_MODE_AUTO ? "AUTO" : s_std_mode == STD_MODE_PAL ? "PAL" : "NTSC",
           s_detected_std_valid ? (s_detected_std == VIDEO_STD_PAL ? "PAL" : "NTSC") : "none",
           s_signal_strength, s_menu_active, profile_deviation_x100(rf_channel_index()),
           profile_name(profile_active()), transport_program_name(), menu_status_active());
    vq_t vq;
    control_video_quality(&vq);
    printf("VIDEO_Q known=%u snr_x10=%d lines_x100=%u lines=%lu windows=%lu periods=%lu (end-to-end: sync/porch "
           "spread of the demodulated video, last second)\n", vq.known, vq.snr_x10, vq.lines_x100,
           (unsigned long)vq.lines, (unsigned long)vq.windows, (unsigned long)s_vq_periods);
    printf("PICTURE found=%lu expected=%lu windows=%lu us_mean=%lu us_max=%lu (picture_sync.h: sync pulses in the "
           "decoded control windows since boot, apart from the AFC's video_pct; CPU per window)\n",
           (unsigned long)s_pic.found, (unsigned long)s_pic.expected, (unsigned long)s_pic.windows,
           (unsigned long)(s_pic.windows ? s_pic.us_sum / s_pic.windows : 0), (unsigned long)s_pic.us_max);
}

