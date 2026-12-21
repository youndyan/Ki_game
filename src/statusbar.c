/**
 * @file statusbar.c
 * @brief Battery gauge (ADC P28 / CHG_DET_N P38) + local clock via tal_time.
 *
 * Hardware: BAT -> 3M/1M divider -> P28 (SARADC ch4); tap = cell/4, so
 * cell_mv = tap_mv * 4. CHG_DET_N = P38, low while charging.
 * ADC uses CONTINUOUS + INNER_SAMPLE_VOL (SINGLE returned 0 mV on T5).
 */
#include "statusbar.h"

#include <stdio.h>
#include <string.h>

#include "gfx.h"
#include "tal_api.h"
#include "tal_time_service.h"
#include "tkl_adc.h"
#include "tkl_gpio.h"

#define BAT_ADC_PORT      TUYA_ADC_NUM_0
#define BAT_ADC_CHANNEL   4U
#define BAT_CHG_PIN       TUYA_GPIO_NUM_38
#define BAT_SAMPLE_MS     3000U
#define BAT_SAMPLES       8U
#define BAT_TRIM          2U
#define BAT_NODE_MIN_MV   600
#define BAT_NODE_MAX_MV   1200
#define BAT_DIVIDER       4
/* Per-board voltage calibration, in permille (1000 = none). If the shown
 * percent is consistently off, measure the cell with a multimeter, compute
 * node=mV/4, and compare with the "battery: adc=..mV cell=..mV pct=.." log;
 * nudge this value (e.g. 970 or 1030) to align. */
#define BAT_CAL_PERMILLE  1000
#define BAT_EMA_SHIFT     3      /* new = old + (x-old)/8 */
#define BAT_LOG_EVERY     6      /* log every 6th sample (~18 s) */
/* A cell-voltage change larger than this is a real step (cold-boot ADC
 * settling, USB plug/unplug, battery swap), not noise. Reset the EMA to the
 * new reading instead of letting it crawl (which made the gauge show 100%
 * at boot and slowly fall to the real ~8% over a minute). */
#define BAT_BIG_STEP_MV   400
#define BAT_WARMUP_SAMPLES 3    /* ignore first N samples for ADC settling */

static char     s_status[16] = {0};
static uint16_t s_status_color = KG_CYAN;
static bool     s_adc_ok     = false;
static bool     s_chg_ok     = false;
static uint8_t  s_percent    = 0U;
static bool     s_charging   = false;
static uint8_t  s_chg_raw    = 1U;   /* raw CHG_DET_N level (1=high, 0=low) */
static int32_t  s_ema_mv     = -1;   /* EMA of cell voltage */
static bool     s_ema_seeded = false;
static uint8_t  s_warmup     = 0U;   /* samples taken since boot */
static uint32_t s_last_bat   = 0U;
static uint32_t s_sample_cnt = 0U;
static bool     s_time_synced = false;

/* OCV curve: cell mV at 0,10,..,100 %. */
static const int32_t s_curve[11] = {
    3300, 3600, 3680, 3740, 3790, 3830, 3870, 3920, 3980, 4080, 4200,
};

static uint8_t cell_to_percent(int32_t mv)
{
    if (mv <= s_curve[0]) {
        return 0U;
    }
    if (mv >= s_curve[10]) {
        return 100U;
    }
    for (int i = 1; i <= 10; i++) {
        if (mv < s_curve[i]) {
            int32_t lo   = s_curve[i - 1];
            int32_t hi   = s_curve[i];
            int32_t frac = ((mv - lo) * 10 + (hi - lo) / 2) / (hi - lo);
            return (uint8_t)((i - 1) * 10 + frac);
        }
    }
    return 100U;
}

OPERATE_RET sb_init(void)
{
    TUYA_ADC_BASE_CFG_T cfg = {0};
    cfg.ch_list.data = 1U << BAT_ADC_CHANNEL;
    cfg.ch_nums      = 1U;
    cfg.width        = 12U;
    cfg.freq         = 0U;
    cfg.type         = TUYA_ADC_INNER_SAMPLE_VOL;
    cfg.mode         = TUYA_ADC_CONTINUOUS;
    cfg.conv_cnt     = 1U;
    cfg.ref_vol      = 0U;
    s_adc_ok = (tkl_adc_init(BAT_ADC_PORT, &cfg) == OPRT_OK);

    TUYA_GPIO_BASE_CFG_T gc = {
        .mode = TUYA_GPIO_PULLUP, .direct = TUYA_GPIO_INPUT,
        .level = TUYA_GPIO_LEVEL_HIGH,
    };
    s_chg_ok = (tkl_gpio_init(BAT_CHG_PIN, &gc) == OPRT_OK);

    s_time_synced = (tal_time_check_time_sync() == OPRT_OK);
    s_last_bat = 0U; /* force first sample */
    return OPRT_OK;
}

static int32_t read_node_mv(void)
{
    int32_t samples[BAT_SAMPLES];
    int     n = 0;
    for (int i = 0; i < BAT_SAMPLES; i++) {
        int32_t mv = -1;
        if (tkl_adc_read_voltage(BAT_ADC_PORT, &mv, 1) != OPRT_OK) {
            mv = -1;
        }
        if (mv >= BAT_NODE_MIN_MV && mv <= BAT_NODE_MAX_MV) {
            samples[n++] = mv;
        }
    }
    if (n < 2 * BAT_TRIM + 1) {
        return -1;
    }
    for (int i = 1; i < n; i++) {
        int32_t x = samples[i];
        int     j = i - 1;
        while (j >= 0 && samples[j] > x) {
            samples[j + 1] = samples[j];
            j--;
        }
        samples[j + 1] = x;
    }
    int32_t sum = 0;
    int     cnt = n - 2 * BAT_TRIM;
    for (int i = BAT_TRIM; i < n - BAT_TRIM; i++) {
        sum += samples[i];
    }
    return (sum + cnt / 2) / cnt;
}

static void sample_battery(void)
{
    bool charging_now = false;
    if (s_chg_ok) {
        TUYA_GPIO_LEVEL_E lv = TUYA_GPIO_LEVEL_HIGH;
        if (tkl_gpio_read(BAT_CHG_PIN, &lv) == OPRT_OK) {
            s_chg_raw    = (lv == TUYA_GPIO_LEVEL_HIGH) ? 1U : 0U;
            charging_now = (lv == TUYA_GPIO_LEVEL_LOW);
        }
    }
    /* Cell voltage steps when USB is plugged/unplugged. Reseed the filter so
     * the gauge follows immediately instead of staying stuck on the old value. */
    if (charging_now != s_charging) {
        s_ema_seeded = false;
        s_charging   = charging_now;
    }
    if (!s_adc_ok) {
        return;
    }
    int32_t node = read_node_mv();
    if (node < 0) {
        return;
    }
    /* tap mV -> cell mV, x4 divider then calibration (permille). */
    int32_t cell = (node * BAT_DIVIDER * BAT_CAL_PERMILLE + 500) / 1000;

    bool warmup = (s_warmup < BAT_WARMUP_SAMPLES);
    if (warmup) {
        s_warmup++;
    }
    if (!s_ema_seeded) {
        s_ema_mv     = cell;
        s_ema_seeded = true;
    } else if (warmup) {
        /* During the first samples the divider cap / ADC reference are still
         * settling, so the very first reading can be hundreds of mV too high.
         * Track the latest reading directly (no EMA, no hysteresis) so the
         * gauge snaps to the real value in a couple of samples instead of
         * crawling down from a false 100%. */
        s_ema_mv = cell;
    } else {
        int32_t diff = cell - s_ema_mv;
        if (diff < 0) {
            diff = -diff;
        }
        if (diff > BAT_BIG_STEP_MV) {
            /* Real voltage step (load removed, battery change, plug event):
             * reseed instead of slowly chasing. */
            s_ema_mv = cell;
        } else {
            s_ema_mv += (cell - s_ema_mv) >> BAT_EMA_SHIFT;
        }
    }

    uint8_t p = cell_to_percent(s_ema_mv);
    /* Hysteresis is only for steady-state discharging. During warmup or after
     * a reseed accept the new value directly so the display is correct now. */
    if (warmup || s_charging || p < s_percent || p >= s_percent + 15U) {
        s_percent = p;
    }
    if ((s_sample_cnt++ % BAT_LOG_EVERY) == 0U) {
        PR_INFO("battery: adc=%ld mV cell=%ld mV ema=%ld mV pct=%u chg=%d chg_raw=%u",
                (long)node, (long)cell, (long)s_ema_mv,
                (unsigned)s_percent, s_charging ? 1 : 0, (unsigned)s_chg_raw);
    }
}

void sb_tick(uint32_t now_ms)
{
    if (s_last_bat == 0U || (uint32_t)(now_ms - s_last_bat) >= BAT_SAMPLE_MS) {
        s_last_bat = now_ms;
        sample_battery();
    }
    if (!s_time_synced && tal_time_check_time_sync() == OPRT_OK) {
        s_time_synced = true;
    }
}

static void draw_battery_icon(uint16_t x, uint16_t y)
{
    const uint16_t frame = KG_GRAY;
    uint16_t fill = s_charging ? KG_GREEN : (s_percent <= 20 ? KG_RED : KG_YELLOW);

    /* body: 20x11 outline (x..x+19) */
    kg_gfx_fill_rect(x, y, 18, 11, frame);
    kg_gfx_fill_rect(x + 1, y + 1, 16, 9, KG_BLACK);
    /* terminal nub */
    kg_gfx_fill_rect(x + 18, y + 3, 2, 5, frame);
    /* fill level (up to 14px wide) */
    uint16_t w = (uint16_t)(s_percent * 16U / 100U);
    if (w > 0) {
        kg_gfx_fill_rect(x + 1, y + 1, w, 9, fill);
    }
    if (s_charging) {
        /* small bolt inside the battery */
        kg_gfx_fill_rect(x + 9, y + 2, 2, 4, KG_WHITE);
        kg_gfx_fill_rect(x + 7, y + 5, 2, 4, KG_WHITE);
    }
}

void sb_set_status(const char *text, uint16_t color)
{
    if (text == NULL) {
        s_status[0] = '\0';
        return;
    }
    strncpy(s_status, text, sizeof(s_status) - 1);
    s_status[sizeof(s_status) - 1] = '\0';
    s_status_color = color;
}

void sb_draw(void)
{
    kg_gfx_fill_rect(0, 0, KG_SCREEN_W, SB_HEIGHT, KG_RGB565(24, 24, 32));

    /* Every text element follows the global 12/16 px UI font setting. */
    const uint8_t fpx = kg_gfx_font_px();
    const uint16_t ty = (uint16_t)((SB_HEIGHT - fpx) / 2);
    const uint16_t sb_bg = KG_RGB565(24, 24, 32);

    if (s_status[0] != '\0') {
        kg_gfx_text_global(6, ty, s_status, s_status_color, sb_bg);
    }

    /* centred time */
    char buf[16];
    POSIX_TM_S tm;
    if (s_time_synced && tal_time_get_local_time_custom(0, &tm) == OPRT_OK) {
        snprintf(buf, sizeof(buf), "%02d:%02d", tm.tm_hour, tm.tm_min);
    } else {
        snprintf(buf, sizeof(buf), "--:--");
    }
    uint16_t tw = kg_text_width_global(buf);
    kg_gfx_text_global((uint16_t)((KG_SCREEN_W - tw) / 2), ty, buf, KG_WHITE, sb_bg);

    /* battery percent + icon on the right (right-aligned to the icon) */
    snprintf(buf, sizeof(buf), "%u%%", (unsigned)s_percent);
    uint16_t pw = kg_text_width_global(buf);
    kg_gfx_text_global((uint16_t)(KG_SCREEN_W - 26U - pw), ty, buf,
                       s_charging ? KG_GREEN : KG_WHITE, sb_bg);
    draw_battery_icon(KG_SCREEN_W - 22, 8);

    /* subtle bottom separator */
    kg_gfx_fill_rect(0, SB_HEIGHT - 1, KG_SCREEN_W, 1, KG_DKGRAY);
}
