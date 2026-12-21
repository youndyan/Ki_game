/**
 * @file input.c
 * @brief GPIO scan with debounce + long-press. Physical-to-logical mapping is
 *        defined in one place so the game never touches raw pins.
 */
#include "input.h"

#include "tal_api.h"
#include "tkl_gpio.h"

/* Physical position 1..6 -> GPIO. Derived from user report:
 *   pos1=key3/GPIO23, pos2=key6/GPIO25, pos3=key2/GPIO26,
 *   pos4=key5/GPIO27, pos5=key1/GPIO24, pos6=key4/GPIO32.
 * (GPIO23=AK_KEY5, GPIO25=AK_KEY2, GPIO26=AK_KEY3,
 *  GPIO27=AK_KEY4, GPIO24=AK_KEY1, GPIO32=AK_KEY6.) */
static const TUYA_GPIO_NUM_E s_key_pins[KI_KEY_COUNT] = {
    TUYA_GPIO_NUM_23, /* physical 1 */
    TUYA_GPIO_NUM_25, /* physical 2 */
    TUYA_GPIO_NUM_26, /* physical 3 */
    TUYA_GPIO_NUM_27, /* physical 4 */
    TUYA_GPIO_NUM_24, /* physical 5 */
    TUYA_GPIO_NUM_32, /* physical 6 */
};

/* Physical position -> logical game button.
 * User mapping: 1=confirm, 2=right, 3=up, 4=down, 5=cancel/exit, 6=left. */
static const ki_button_t s_key_buttons[KI_KEY_COUNT] = {
    KBtn_A,      /* physical 1: confirm */
    KBtn_Right,  /* physical 2: right */
    KBtn_Up,     /* physical 3: up */
    KBtn_Down,   /* physical 4: down */
    KBtn_B,      /* physical 5: cancel / exit */
    KBtn_Left,   /* physical 6: left */
};

/* Logical LED position 1..7 -> WS2812 chain index.
 * Physical LED positions 4 and 5 are swapped on this board. */
static const uint32_t s_led_map[KI_LED_LOGICAL_COUNT] = {
    0, /* LED 1 -> chain 0 */
    1, /* LED 2 -> chain 1 */
    2, /* LED 3 -> chain 2 */
    4, /* LED 4 -> chain 4 (swapped) */
    3, /* LED 5 -> chain 3 (swapped) */
    5, /* LED 6 -> chain 5 */
    6, /* LED 7 (knob) -> chain 6 */
};

#define KG_DEBOUNCE_MS 20U
#define KG_LONG_MS     700U
#define KG_ENC_DEBOUNCE_MS 1U
/* EC11 emits 4 quadrature edges per detent, but the 5ms render loop can
 * coalesce two phases when the knob is spun fast.  Requiring only 2 substeps
 * per detent keeps fast spins responsive (a slow turn still filters out the
 * single-edge bounce), which is what makes the aim line track the knob 1:1. */
#define KG_ENC_SUBSTEPS_PER_DETENT 2U

typedef struct {
    TUYA_GPIO_NUM_E   pin;
    TUYA_GPIO_LEVEL_E active;
    TUYA_GPIO_LEVEL_E stable;
    TUYA_GPIO_LEVEL_E candidate;
    uint32_t          candidate_since;
    uint32_t          pressed_since;
    bool              pressed;
    bool              long_fired;
} kg_key_state_t;

typedef struct {
    TUYA_GPIO_LEVEL_E stable;
    TUYA_GPIO_LEVEL_E candidate;
    uint32_t          candidate_since;
} kg_phase_t;

static kg_key_state_t s_keys[KI_KEY_COUNT];
static kg_key_state_t s_enc_push;
static kg_phase_t     s_phase_a;
static kg_phase_t     s_phase_b;
static uint8_t        s_enc_code;
static int32_t        s_enc_accum;

static const int8_t s_quad_table[16] = {
    0, -1, +1, 0, +1, 0, 0, -1, -1, 0, 0, +1, 0, +1, -1, 0,
};

static OPERATE_RET gpio_key_init(TUYA_GPIO_NUM_E pin, TUYA_GPIO_LEVEL_E *level)
{
    TUYA_GPIO_BASE_CFG_T cfg = {
        .mode   = TUYA_GPIO_PULLUP,
        .direct = TUYA_GPIO_INPUT,
        .level  = TUYA_GPIO_LEVEL_HIGH,
    };
    OPERATE_RET rt = tkl_gpio_init(pin, &cfg);
    if (rt != OPRT_OK) {
        return rt;
    }
    return tkl_gpio_read(pin, level);
}

static OPERATE_RET gpio_phase_init(TUYA_GPIO_NUM_E pin, TUYA_GPIO_LEVEL_E *level)
{
    TUYA_GPIO_BASE_CFG_T cfg = {
        .mode   = TUYA_GPIO_FLOATING,
        .direct = TUYA_GPIO_INPUT,
        .level  = TUYA_GPIO_LEVEL_HIGH,
    };
    OPERATE_RET rt = tkl_gpio_init(pin, &cfg);
    if (rt != OPRT_OK) {
        return rt;
    }
    return tkl_gpio_read(pin, level);
}

static void key_seed(kg_key_state_t *s, TUYA_GPIO_NUM_E pin, TUYA_GPIO_LEVEL_E level, uint32_t now)
{
    s->pin            = pin;
    s->active         = AK_KEY_ACTIVE_LEVEL;
    s->stable         = level;
    s->candidate      = level;
    s->candidate_since = now;
    s->pressed_since  = 0;
    s->pressed        = (level == s->active);
    s->long_fired     = false;
}

OPERATE_RET kg_input_init(void)
{
    TUYA_GPIO_LEVEL_E level;
    uint32_t          now = tal_system_get_millisecond();

    for (uint32_t i = 0; i < KI_KEY_COUNT; i++) {
        OPERATE_RET rt = gpio_key_init(s_key_pins[i], &level);
        if (rt != OPRT_OK) {
            return rt;
        }
        key_seed(&s_keys[i], s_key_pins[i], level, now);
    }

    OPERATE_RET rt = gpio_key_init(AK_EC11_SW_PIN, &level);
    if (rt != OPRT_OK) {
        return rt;
    }
    key_seed(&s_enc_push, AK_EC11_SW_PIN, level, now);

    rt = gpio_phase_init(AK_EC11_A_PIN, &level);
    if (rt != OPRT_OK) {
        return rt;
    }
    s_phase_a.stable = s_phase_a.candidate = level;
    s_phase_a.candidate_since              = now;

    rt = gpio_phase_init(AK_EC11_B_PIN, &level);
    if (rt != OPRT_OK) {
        return rt;
    }
    s_phase_b.stable = s_phase_b.candidate = level;
    s_phase_b.candidate_since              = now;

    s_enc_code  = (uint8_t)(((s_phase_a.stable == TUYA_GPIO_LEVEL_HIGH ? 1U : 0U) << 1) |
                            (s_phase_b.stable == TUYA_GPIO_LEVEL_HIGH ? 1U : 0U));
    s_enc_accum = 0;
    return OPRT_OK;
}

static ki_event_t scan_key(kg_key_state_t *s, uint32_t now, uint32_t *held_ms)
{
    TUYA_GPIO_LEVEL_E raw;
    if (tkl_gpio_read(s->pin, &raw) != OPRT_OK) {
        return KI_EV_NONE;
    }
    if (raw != s->candidate) {
        s->candidate       = raw;
        s->candidate_since = now;
        return KI_EV_NONE;
    }
    if (raw == s->stable || (uint32_t)(now - s->candidate_since) < KG_DEBOUNCE_MS) {
        return KI_EV_NONE;
    }
    s->stable = raw;
    if (raw == s->active) {
        s->pressed_since = now;
        s->pressed       = true;
        s->long_fired    = false;
        *held_ms         = 0;
        return KI_EV_DOWN;
    }
    *held_ms         = (s->pressed_since == 0) ? 0 : (uint32_t)(now - s->pressed_since);
    s->pressed       = false;
    s->pressed_since = 0;
    /* Always report UP, even after LONG: hold-to-talk needs the release edge
     * to stop recording. Short-press consumers ignore UP (they act on DOWN). */
    return KI_EV_UP;
}

static ki_event_t scan_key_with_long(kg_key_state_t *s, uint32_t now, uint32_t *held_ms)
{
    ki_event_t ev = scan_key(s, now, held_ms);
    if (s->pressed && !s->long_fired && (uint32_t)(now - s->pressed_since) >= KG_LONG_MS) {
        s->long_fired = true;
        return KI_EV_LONG;
    }
    return ev;
}

static bool scan_phase(kg_phase_t *phase, TUYA_GPIO_NUM_E pin, uint32_t now)
{
    TUYA_GPIO_LEVEL_E raw;
    if (tkl_gpio_read(pin, &raw) != OPRT_OK) {
        return false;
    }
    if (raw != phase->candidate) {
        phase->candidate       = raw;
        phase->candidate_since = now;
        return false;
    }
    if (raw == phase->stable || (uint32_t)(now - phase->candidate_since) < KG_ENC_DEBOUNCE_MS) {
        return false;
    }
    phase->stable = raw;
    return true;
}

static int32_t scan_encoder(uint32_t now)
{
    bool changed = false;
    changed |= scan_phase(&s_phase_a, AK_EC11_A_PIN, now);
    changed |= scan_phase(&s_phase_b, AK_EC11_B_PIN, now);
    if (!changed) {
        return 0;
    }
    uint8_t new_code = (uint8_t)(((s_phase_a.stable == TUYA_GPIO_LEVEL_HIGH ? 1U : 0U) << 1) |
                                 (s_phase_b.stable == TUYA_GPIO_LEVEL_HIGH ? 1U : 0U));
    int8_t  delta    = s_quad_table[(s_enc_code << 2) | new_code];
    s_enc_code       = new_code;
    if (delta == 0) {
        return 0;
    }
    s_enc_accum += delta;
    if (s_enc_accum >= (int32_t)KG_ENC_SUBSTEPS_PER_DETENT) {
        s_enc_accum -= (int32_t)KG_ENC_SUBSTEPS_PER_DETENT;
        return +1;
    }
    if (s_enc_accum <= -(int32_t)KG_ENC_SUBSTEPS_PER_DETENT) {
        s_enc_accum += (int32_t)KG_ENC_SUBSTEPS_PER_DETENT;
        return -1;
    }
    return 0;
}

void kg_input_poll(uint32_t now_ms, ki_key_cb key_cb, ki_enc_cb enc_cb, ki_enc_push_cb push_cb)
{
    for (uint32_t i = 0; i < KI_KEY_COUNT; i++) {
        uint32_t   held = 0;
        ki_event_t ev   = scan_key_with_long(&s_keys[i], now_ms, &held);
        if (ev != KI_EV_NONE && key_cb != NULL) {
            key_cb(s_key_buttons[i], ev, held);
        }
    }
    {
        uint32_t   held = 0;
        ki_event_t ev   = scan_key_with_long(&s_enc_push, now_ms, &held);
        if (ev != KI_EV_NONE && push_cb != NULL) {
            push_cb(ev, held);
        }
    }
    {
        int32_t detents = scan_encoder(now_ms);
        if (detents != 0 && enc_cb != NULL) {
            enc_cb(detents);
        }
    }
}

ki_button_t kg_input_button(uint32_t physical_index)
{
    if (physical_index >= KI_KEY_COUNT) {
        return KBtn_None;
    }
    return s_key_buttons[physical_index];
}

uint32_t kg_led_chain_index(uint32_t logical_pos)
{
    if (logical_pos < 1 || logical_pos > KI_LED_LOGICAL_COUNT) {
        return 0;
    }
    return s_led_map[logical_pos - 1];
}
