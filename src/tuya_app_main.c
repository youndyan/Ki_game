/**
 * @file tuya_app_main.c
 * @brief Ki-board game console: status bar + 4 games + global voice dialogue.
 *
 * Games: Tetris, Snake, Breakout, 2048. Hardware: T5AI-Core + v0.3 board
 * (320x240 ST7789 landscape, 6 keys + EC11, 7x WS2812).
 * Knob: tap = open app / action, long-press (any screen) = cloud voice chat.
 */
#include <stdio.h>
#include <string.h>

#include "board_io.h"
#include "gfx.h"
#include "input.h"
#include "statusbar.h"
#include "tetris.h"
#include "snake.h"
#include "breakout.h"
#include "game2048.h"
#include "provision.h"
#include "voice.h"
#include "uplink.h"
#include "ble_uplink.h"
#include "billiards.h"
#include "multiplayer.h"
#include "gomoku.h"
#include "xiangqi.h"
#include "kg_sfx.h"

#include "tal_api.h"
#include "tkl_gpio.h"
#include "tkl_output.h"

#include "tdd_disp_st7789.h"
#include "tdl_display_draw.h"
#include "tdl_display_manage.h"

#include "tdd_pixel_ws2812.h"
#include "tdl_pixel_color_manage.h"
#include "tdl_pixel_dev_manage.h"
#include "tdd_pixel_type.h"

#define APP_TASK_STACK_SIZE (8U * 1024U)
#define POLL_INTERVAL_MS    5U
#define DISPLAY_NAME        "ki_game_lcd"
#define WS_DEV_NAME         "ki_game_ws2812"
#define WS_LEVEL            14U

#define SCREEN_W KG_SCREEN_W
#define SCREEN_H KG_SCREEN_H
#define FRAME_BYTES (SCREEN_W * SCREEN_H * 2U)

/* 9 apps: 7 games (incl. Gomoku + Xiangqi) + VOICE BRIDGE + SETTINGS.
 * Voice itself is GLOBAL: long-press the knob on ANY screen starts talking;
 * short press still opens the selected app. Exception: the billiards table
 * uses long-press to charge shot power, so voice is suppressed there. */
#define APP_COUNT    9U
#define APP_TETRIS   0U
#define APP_SNAKE    1U
#define APP_BREAKOUT 2U
#define APP_2048     3U
#define APP_BILLIARD 4U
#define APP_BRIDGE   5U
#define APP_SETTING  6U
#define APP_GOMOKU   7U
#define APP_XIANGQI  8U
#define VOL_STEP 5U

/* ---------------------------------------------------------------- state */
static THREAD_HANDLE          s_app_thread = NULL;
static TDL_DISP_HANDLE_T      s_display    = NULL;
static TDL_DISP_DEV_INFO_T    s_info;
static TDL_DISP_FRAME_BUFF_T *s_frame  = NULL;
/* Full-screen flushes go through stable shadow buffers too: the SPI task
 * reads asynchronously for ~25ms, so flushing the live s_frame would capture
 * whatever the render loop draws next (ghost balls, tearing). */
#define KG_FULL_FB_SLOTS 2U
static TDL_DISP_FRAME_BUFF_T *s_full_fbs[KG_FULL_FB_SLOTS] = {NULL};
static uint8_t s_full_next = 0U;

/* Partial SPI flush tiles. Keep them in PSRAM: a 16-slot internal RAM array
 * (16 * 64*64*2 = 128KB) starved the heap and broke AI audio upload. */
#define KG_PART_FB_SLOTS   16U
#define KG_PART_MAX_W      64U
#define KG_PART_MAX_H      64U
#define KG_PART_TILE_BYTES (KG_PART_MAX_W * KG_PART_MAX_H * 2U)
static TDL_DISP_FRAME_BUFF_T s_part_fbs[KG_PART_FB_SLOTS];
static uint8_t *s_part_px[KG_PART_FB_SLOTS] = {NULL};
static TDL_DISP_FRAME_BUFF_T *s_part_pool = NULL;
static uint8_t s_part_fallback[2U][KG_PART_TILE_BYTES];
static uint8_t s_part_slots = 0U;

/* ---- Billiards dedicated table background (prerendered, display byte order) ----
 * The bg image lives in its own small framebuffer; every billiards frame
 * restores touched rects from it with row memcpy and draws dynamic elements
 * through kg_gfx (clamped to the table). Byte order matches s_frame because
 * the bg is built with the same is_swap flag. */
#define BIL_FB_H      (BIL_RAIL + BIL_TABLE_H + BIL_RAIL + 16U)
#define BIL_FB_W      (BIL_TABLE_W + BIL_RAIL * 2U)
#define BIL_FB_BYTES  ((uint32_t)BIL_FB_W * BIL_FB_H * 2U)
#define BIL_FB_BAR_Y  (BIL_RAIL + BIL_TABLE_H + BIL_RAIL + 5U)
#define BIL_FB_BAR_H  5U
#define BIL_FB_BAR_W  240U
static TDL_DISP_FRAME_BUFF_T *s_bil_fb = NULL;
static TDL_DISP_FRAME_BUFF_T *s_bil_bg = NULL;
static uint16_t *s_bil_px    = NULL;
static uint16_t *s_bil_bg_px = NULL;
static bool      s_bil_swap  = false;

static inline uint16_t bilfb_swap(uint16_t c)
{
    return s_bil_swap ? (uint16_t)((uint16_t)(c << 8) | (uint16_t)(c >> 8)) : c;
}

static void bilfb_rect(int32_t x, int32_t y, int32_t w, int32_t h, uint16_t c)
{
    int32_t x0 = x < 0 ? 0 : x;
    int32_t y0 = y < 0 ? 0 : y;
    int32_t x1 = x + w; if (x1 > BIL_FB_W) x1 = BIL_FB_W;
    int32_t y1 = y + h; if (y1 > BIL_FB_H) y1 = BIL_FB_H;
    if (x0 >= x1 || y0 >= y1) return;
    uint16_t sc = bilfb_swap(c);
    for (int32_t row = y0; row < y1; row++) {
        uint16_t *line = s_bil_px + (uint32_t)row * BIL_FB_W;
        for (int32_t col = x0; col < x1; col++) {
            line[col] = sc;
        }
    }
}

/* Filled circle in the background framebuffer (integer distance test).
 * Used for the six round pockets; drawn once into the cached bg image. */
static void bilfb_disk(int32_t cx, int32_t cy, int32_t r, uint16_t c)
{
    int32_t r2 = r * r;
    for (int32_t dy = -r; dy <= r; dy++) {
        int32_t half = 0;
        int32_t rem = r2 - dy * dy;
        if (rem >= 0) {
            while ((half + 1) * (half + 1) <= rem) half++;
        }
        bilfb_rect(cx - half, cy + dy, half * 2 + 1, 1, c);
    }
}

static void bilfb_build_bg(void)
{
    if (s_bil_bg_px == NULL) return;
    uint16_t rail = KG_RGB565(60, 36, 16);
    uint16_t felt = KG_RGB565(18, 90, 52);
    uint16_t *live = s_bil_px;
    s_bil_px = s_bil_bg_px; /* paint into the bg image */
    bilfb_rect(0, 0, BIL_FB_W, BIL_FB_H, rail);
    bilfb_rect(BIL_RAIL, BIL_RAIL, BIL_TABLE_W, BIL_TABLE_H, felt);
    static const uint16_t px[6] = {0, BIL_TABLE_W / 2U, BIL_TABLE_W,
                                   0, BIL_TABLE_W / 2U, BIL_TABLE_W};
    static const uint16_t py[6] = {0, 0, 0,
                                   BIL_TABLE_H, BIL_TABLE_H, BIL_TABLE_H};
    /* Round pockets.  Centre sits on the cushion line so the black opening
     * straddles rail and felt exactly like a real table. */
    for (uint8_t i = 0U; i < 6U; i++) {
        bilfb_disk((int32_t)BIL_RAIL + (int32_t)px[i],
                   (int32_t)BIL_RAIL + (int32_t)py[i],
                   (int32_t)BIL_POCKET_R, KG_BLACK);
    }
    bilfb_rect(4, BIL_FB_BAR_Y, BIL_FB_BAR_W, BIL_FB_BAR_H, KG_DKGRAY);
    s_bil_px = live;
}


static PIXEL_HANDLE_T         s_pixels = NULL;
static bool                   s_lcd_ok = false;
static bool                   s_ws_ok  = false;

typedef enum {
    SCREEN_MENU = 0,
    SCREEN_GAME,
    SCREEN_BRIDGE,
    SCREEN_SETTING,
    SCREEN_BILLIARD,
    SCREEN_GOMOKU,
    SCREEN_XIANGQI,
} app_screen_t;

static app_screen_t s_screen = SCREEN_MENU;
static int          s_menu_sel = 0;

/* Settings: committed values are used by the UI / LEDs / voice; the s_setting_*
 * values are a preview that is written back on short-press commit. */
typedef enum {
    SET_ITEM_VOLUME = 0,
    SET_ITEM_LED_POWER,
    SET_ITEM_LED_BRIGHT,
    SET_ITEM_SCREEN_BRIGHT,
    SET_ITEM_FONT,
    SET_ITEM_VOICE_MODE,
    SET_ITEM_LANGUAGE,
    SET_ITEM_SFX,
    SET_ITEM_COUNT,
} setting_item_t;

static int  s_led_on       = 1;    /* WS2812 power */
static int  s_led_bright   = 50;   /* 0-100 */
static int  s_screen_bright = 100; /* LCD backlight 10-100 */
static int  s_ui_font_px   = 12;   /* 12 or 16 */
static bool s_asr_only     = false;/* 语音模式: false=对话, true=仅识别 */
static bool s_lang_en      = false;/* UI language: false=中文, true=English */

static int  s_setting_sel   = SET_ITEM_VOLUME;
static bool s_setting_editing = false;
static bool s_setting_dirty = false;
static int  s_setting_vol   = 70;
static int  s_setting_led_on = 1;
static int  s_setting_led_bright = 50;
static int  s_setting_screen_bright = 100;
static int  s_setting_font_px = 12;
static bool s_setting_asr_only = false;
static bool s_setting_lang_en = false;
static bool s_setting_sfx = true;

/* Bridge app pos-1 (KBtn_A) gesture detector: tap=backspace (delete one),
 * double=undo (撤回), long=hold-backspace (连续删一个, like holding the key).
 * A tap is classified on the RELEASE edge: long presses are already separated
 * by KI_EV_LONG at 700 ms, so only the short-tap path needs a short delay
 * (one double-click window) to tell a single tap from a double tap. */
#define KG_DBLCLICK_MS 350U
#define KG_LONG_MS     700U /* mirrors input.c; UP after this is a long press */
/* Long-press backspace repeat: one delete at LONG, then one every interval
 * until release (no "select all then delete" flash). */
#define KG_B1_DEL_REPEAT_MS  110U /* long-press: delete one char every 110 ms */

/* Home-page conversation bubble: wrap long lines, auto-scroll, auto-hide. */
#define KG_CHAT_HIDE_MS    5000U
#define KG_CHAT_SCROLL_MS  1200U
#define KG_CHAT_MAX_LINES  10U
#define KG_CHAT_LINE_BYTES 96U
static uint32_t     s_b1_tap_at = 0;      /* 0 = no pending short tap */
static uint32_t     s_b1_deadline = 0;    /* when to emit the single-tap action */
static bool         s_b1_long_active = false;
static bool         s_b1_del_repeating = false; /* long-press: repeat backspace */
static uint32_t     s_b1_del_next_ms = 0U;      /* next repeat deadline */
static bool         s_b1_ignore_entry_press = false; /* press that opened the app */
static bool         s_setting_ignore_k1_press = false; /* K1 that opened SETTINGS */
static voice_state_t s_last_voice_state = VOICE_IDLE;
static char          s_last_shown_text[64] = {0};
static uint32_t      s_chat_updated_ms = 0;
static uint32_t      s_chat_scroll_tick = 0;
static bool          s_chat_visible = false;
static char          s_chat_lines[KG_CHAT_MAX_LINES][KG_CHAT_LINE_BYTES];
static uint16_t      s_chat_line_colors[KG_CHAT_MAX_LINES];
static uint8_t       s_chat_line_count = 0;
static trs_game_t   s_tetris;
static snk_game_t   s_snake;
static brk_game_t   s_breakout;
static g2048_game_t s_2048;
static bil_game_t   s_billiards;
static gmo_game_t   s_gomoku;
static xq_game_t    s_xiangqi;
static uint32_t     s_last_frame_ms = 0;

/* ---- shared board-game UI state machine (gomoku + xiangqi) ---- */
typedef enum {
    BD_UI_MODE = 0,      /* single (vs AI) / create room / join room */
    BD_UI_SCAN,          /* scanning for rooms */
    BD_UI_HOST_WAIT,     /* created room, waiting for the opponent */
    BD_UI_GUEST_WAIT,    /* joined, waiting for host to start */
    BD_UI_PLAY,          /* board */
    BD_UI_RESULT,
} bd_ui_t;
#define BD_MENU_SINGLE  0U
#define BD_MENU_CREATE  1U
#define BD_MENU_JOIN    2U
#define BD_MENU_COUNT   3U
static bd_ui_t      s_bd_ui = BD_UI_MODE;
static uint8_t      s_bd_sel = 0U;       /* highlighted room / menu row */
static bool         s_bd_started = false;
static bool         s_bd_vs_ai = false;  /* single-player vs AI */
static bool         s_bd_voice_suppressed = false;
static bool         s_bd_dirty_full = true;
static bool         s_bd_peer_left_note = false;
static uint32_t     s_bd_peer_left_at = 0U;
static uint32_t     s_bd_turn_end_at = 0U;
#define BD_PEER_NOTE_MS 3500U
/* Which SCREEN is active for the board session (gomoku / xiangqi). */
static bool         s_bd_is_xiangqi = false;
/* Physical arrow hold-to-repeat: a tap moves the cursor one cell, holding
 * past BD_REPEAT_DELAY_MS repeats it every BD_REPEAT_INTERVAL_MS until release. */
#define BD_REPEAT_DELAY_MS    220U
#define BD_REPEAT_INTERVAL_MS 90U
static int8_t       s_bd_hold_dx = 0;   /* -1 / 0 / +1 (screen axes) */
static int8_t       s_bd_hold_dy = 0;
static uint32_t     s_bd_repeat_at = 0U;
/* Host rebroadcasts its last move periodically while it is the guest's turn,
 * so a lost/dropped STATE packet cannot leave the guest permanently behind. */
static uint8_t      s_bd_last_tx[10];
static uint16_t     s_bd_last_tx_len = 0U;
static uint32_t     s_bd_last_tx_at = 0U;
#define BD_STATE_REBEAT_MS 150U
/* Guest has sent an INPUT and is waiting for the host's STATE confirmation.
 * While pending, further taps are ignored: without this the guest (whose turn
 * flag does not flip until the confirmation arrives) could fire a second
 * INPUT with the same move_no, desyncing the sequence. */
static bool         s_bd_pending = false;
static uint32_t     s_bd_pending_at = 0U;
#define BD_PENDING_TIMEOUT_MS 2000U
/* LAN rematch: a RESULT-page tap sends a compact INPUT command.  Either side
 * may start it; the peer applies it and replies with an ACK so both restart
 * together without leaving the room. */
#define BD_REMATCH_CMD   0xFEU
#define BD_REMATCH_ACK   0xFDU
static uint32_t     s_bd_rematch_at = 0U;   /* last request/ACK time (debounce) */
#define BD_REMATCH_DEBOUNCE_MS 1500U

/* Back-button double confirm for all in-game screens.  First K5 press shows
 * a prompt; a second press within the window actually exits.  Any other key
 * or timeout cancels.  token identifies the specific page so switching game
 * / going back a level cannot reuse a stale confirmation. */
#define KG_BACK_CONFIRM_MS 3000U
static uint32_t s_back_confirm_at = 0U;
static uint16_t s_back_confirm_token = 0U;
static void back_confirm_toggle(uint16_t token); /* B: start / cancel */
static void back_confirm_accept(void);           /* knob tap: really exit */
static bool back_confirm_active(void);
static void draw_back_confirm(void);

static uint8_t bd_local_seat(void);
static void bil_back_to_mode(void);
static void exit_to_menu(void);
static bool bd_xq_flipped(void);
static void bd_back_to_mode(void);

/* Billiards UI sub-flow. */
typedef enum {
    BIL_UI_MODE = 0,     /* choose single / create / join */
    BIL_UI_RULE,         /* choose snooker / Chinese 8-ball before starting */
    BIL_UI_SCAN,         /* scanning for rooms (join flow) */
    BIL_UI_HOST_WAIT,    /* created a room, waiting for players (host only) */
    BIL_UI_GUEST_WAIT,   /* joined a room, waiting for the host to start */
    BIL_UI_PLAY,         /* table */
    BIL_UI_RESULT,
} bil_ui_t;
/* Main menu rows. */
#define BIL_MENU_SINGLE  0U
#define BIL_MENU_CREATE  1U
#define BIL_MENU_JOIN    2U
#define BIL_MENU_COUNT   3U
static bil_ui_t     s_bil_ui = BIL_UI_MODE;
static uint8_t      s_bil_scan_sel = 0U;   /* highlighted room / menu row */
static uint8_t      s_bil_rule_sel = 0U;   /* 0=snooker, 1=Chinese 8-ball */
static bil_rule_t   s_bil_rule_ctx = BIL_RULE_SNOOKER; /* rule chosen for this match */
/* Rule selection is reached from two places: the single-player flow and the
 * host pressing Start.  This flag says where to return / how to launch. */
static bool         s_bil_rule_for_host = false;
static uint32_t     s_bil_turn_end_at = 0U;
static bool         s_bil_voice_suppressed = false;
static bool         s_bil_started = false;  /* host pressed start; guests may
                                             * only play after the START event */
static bool         s_bil_peer_left_note = false; /* show "peer left" on mode menu */
static uint32_t     s_bil_peer_left_at = 0U;
#define BIL_PEER_NOTE_MS  3500U
/* Guest optimistic shot: after the guest fires locally it must NOT accept a
 * host READY heartbeat (the host has not processed our INPUT yet), otherwise
 * the ROLLING state gets rolled back to READY -> the aim guide reappears and
 * the balls snap back, which reads as "shoot did nothing / guide stuck on". */
static bool         s_bil_guest_fired = false;
static uint32_t     s_bil_guest_fired_at = 0U;
#define BIL_GUEST_FIRE_TIMEOUT_MS 900U
static bool         s_bil_dirty_full = true; /* PLAY: repaint whole table once */
static uint32_t     s_bil_state_tx_at = 0U;  /* host: last authoritative push */
/* The host is the ONLY physics authority.  It streams the table while rolling
 * so the guest's screen is a faithful copy instead of a drifting local replay.
 * 10ms (~100fps) = every 2nd 5ms main-loop tick: 128B/pkt * 100 = ~12.8KB/s on
 * the LAN, harmless, and faster than the ~60-90fps panel so each guest frame
 * sees a fresh ball position (the guest does not interpolate between packets). */
#define BIL_STATE_TX_MS     10U                  /* snapshot period while rolling */
static uint32_t     s_bil_draw_at = 0U;      /* last billiards render request */
static uint32_t     s_bil_lock_note_at = 0U;  /* "not your turn" hint throttle */
/* The display driver queue was deepened to 16 (see tools/disp_patch_backup),
 * so partial tile flushes no longer block the game loop. Both the rolling
 * table and the aim line now render at ~160fps: a ball rect is 1-2 tiles
 * (~2KB, <1ms of SPI), so per-frame ball movement drops to ~3-4px and the
 * motion finally reads as smooth. */
#define BIL_DRAW_MS         8U                   /* ~120fps aim-line updates */
static uint32_t     s_bil_last_frame = 0U;   /* frame-interval telemetry */
static uint32_t     s_bil_frame_sum = 0U;
static uint32_t     s_bil_frame_max = 0U;
static uint32_t     s_bil_frame_cnt = 0U;
static uint32_t     s_bil_frame_log_at = 0U;
#define BIL_FRAME_LOG_MS    2000U
static bool         s_bil_rot_pending = false; /* knob turned: redraw on next slot */

static void bil_enter_single(void);
static void bil_enter_create(void);
static void bil_enter_join(void);
static void bil_start_from_host(bil_rule_t rule);
static void bil_rule_confirm(void);
static uint8_t bil_local_seat(void);
static bool bil_is_my_turn(void);
static bool         s_dirty = true;

/* Breakout: hold left/right to sweep the paddle. A short tap still moves one
 * BRK_PADDLE_STEP; after the delay the main loop repeats at a fixed rate. */
#define BRK_REPEAT_DELAY_MS     220U
#define BRK_REPEAT_INTERVAL_MS  40U
static int8_t       s_brk_hold_dir = 0;   /* -1 left, +1 right, 0 released */
static uint32_t     s_brk_repeat_at = 0U;  /* next auto-repeat timestamp */

/* --------------------------------------------------------------- i18n */
/* UI strings are authored in Chinese; tr() maps a whole literal (or a
 * printf format string) to English when the language setting is English.
 * All UI text goes through the ui_* helpers / tr() so the switch is global.
 * Keep keys byte-identical to the call sites. */
typedef struct {
    const char *zh;
    const char *en;
} i18n_pair_t;

static const i18n_pair_t s_i18n[] = {
    /* app names / titles */
    {"俄罗斯方块", "TETRIS"},
    {"贪吃蛇", "SNAKE"},
    {"打砖块", "BREAKOUT"},
    {"语音桥接", "VOICE BRIDGE"},
    {"设置", "SETTINGS"},
    /* voice status chip */
    {"启动中", "BOOTING"},
    {"录音", "REC"},
    {"识别", "ASR"},
    {"思考", "THINK"},
    {"播报", "SPEAK"},
    {"就绪", "READY"},
    {"错误", "ERROR"},
    {"在线", "ONLINE"},
    {"离线", "OFFLINE"},
    /* bridge screen */
    {"正在听…", "Listening..."},
    {"识别中…", "Recognizing..."},
    {"准备就绪", "Ready"},
    {"初始化失败", "Init failed"},
    {"连接中…", "Connecting..."},
    {"云端离线", "Cloud offline"},
    {"已发送至电脑", "Sent to PC"},
    {"等待说话…", "Waiting..."},
    /* settings */
    {"音量", "Volume"},
    {"灯光电源", "LED Power"},
    {"灯光亮度", "LED Bright"},
    {"屏幕亮度", "Backlight"},
    {"字号", "Font Size"},
    {"语音模式", "Voice Mode"},
    {"语言", "Language"},
    {"开", "On"},
    {"关", "Off"},
    {"仅识别", "ASR Only"},
    {"对话", "Chat"},
    {"中文", "Chinese"},
    {"英文", "English"},
    /* games */
    {"分数", "SCORE"},
    {"行数", "LINES"},
    {"长度", "LENGTH"},
    {"等级", "LEVEL"},
    {"生命", "LIVES"},
    {"关卡", "STAGE"},
    {"暂停", "PAUSED"},
    {"游戏结束", "GAME OVER"},
    {"准备开始", "READY"},
    {"通关", "CLEAR!"},
    {"分数 %lu  生命 %u  关卡 %u", "SCORE %lu  LIVES %u  STAGE %u"},
    /* dialogue bubble (format strings keep their %s) */
    {"你:%s", "You:%s"},
    {"AI:%s", "AI:%s"},
    /* billiards */
    {"台球", "BILLIARDS"},
    {"单人游戏", "SINGLE PLAYER"},
    {"多人游戏", "MULTIPLAYER"},
    {"扫描房间中…", "Scanning rooms..."},
    {"附近房间", "Nearby rooms"},
    {"未发现房间", "No rooms found"},
    {"创建房间", "Create room"},
    {"加入游戏", "Join game"},
    {"加入房间", "Join room"},
    {"等待玩家加入…", "Waiting for players..."},
    {"开始游戏", "Start game"},
    {"玩家", "Player"},
    {"你的回合", "Your turn"},
    {"瞄准角度", "Aim angle"},
    {"力度", "Power"},
    {"击球", "Shoot"},
    {"力", "P"},
    {"角", "A"},
    {"旋钮=角度 长按=力度 短按=击球", "Knob=aim hold=power tap=shoot"},
    {"击球中…", "Rolling..."},
    {"清台！", "Cleared!"},
    {"房间已创建", "Room created"},
    {"已加入房间", "Joined room"},
    {"等待房主开始游戏…", "Waiting for host to start..."},
    {"主机", "host"},
    {"加入中", "Joining"},
    {"请选择模式", "Select mode"},
    {"选择规则", "Select rules"},
    {"斯诺克", "Snooker"},
    {"中式黑8", "Chinese 8-Ball"},
    {"对方已退出游戏", "Opponent left the game"},
    {"获胜", "WINS"},
    {"全色", "SOLID"},
    {"花色", "STRIPE"},
    /* board games */
    {"五子棋", "GOMOKU"},
    {"中国象棋", "XIANGQI"},
    {"单人游戏(对战AI)", "Single (vs AI)"},
    {"选择模式", "Select mode"},
    {"等待对手加入…", "Waiting for opponent..."},
    {"等待房主开始…", "Waiting for host..."},
    {"黑方", "Black"},
    {"白方", "White"},
    {"红方", "Red"},
    {"楚河汉界", "CHU HE / HAN JIE"},
    {"游戏音效", "Game SFX"},
    {"将军！你将", "CHECK! You"},
    {"将军！电脑", "CHECK! CPU"},
    {"返回键=继续  旋钮=退出", "Back=resume  Knob=exit"},
    {"电脑", "CPU"},
    {"你", "You"},
    {"你赢了", "You win"},
    {"你输了", "You lose"},
    {"和棋", "Draw"},
    {"进球", "Potted"},
    {"白球落袋", "Cue ball scratched"},
};

static const char *tr(const char *s)
{
    if (!s_lang_en || s == NULL) {
        return s;
    }
    for (size_t i = 0U; i < sizeof(s_i18n) / sizeof(s_i18n[0]); i++) {
        if (strcmp(s, s_i18n[i].zh) == 0) {
            return s_i18n[i].en;
        }
    }
    return s; /* unchanged (digits, symbols, ASR text, etc.) */
}

/* ------------------------------------------------------------ ST7789 init */
static const uint8_t s_st7789_init_seq[] = {
    1, 100, ST7789_SWRESET,
    1, 50,  ST7789_SLPOUT,
    2, 10,  ST7789_COLMOD, 0x55,
    2, 0,   ST7789_VCMOFSET, 0x1a,
    6, 0,   ST7789_PORCTRL, 0x0c, 0x0c, 0x00, 0x33, 0x33,
    1, 0,   ST7789_INVON,
    2, 0,   ST7789_GCTRL, 0x56,
    2, 0,   ST7789_VCOMS, 0x18,
    2, 0,   ST7789_LCMCTRL, 0x2c,
    2, 0,   ST7789_VDVVRHEN, 0x01,
    2, 0,   ST7789_VRHS, 0x1f,
    2, 0,   ST7789_VDVSET, 0x20,
    2, 0,   ST7789_FRCTR2, 0x0f,
    3, 0,   ST7789_PWCTRL1, 0xa6, 0xa1,
    2, 0,   ST7789_PWCTRL2, 0x03,
    2, 0,   ST7789_MADCTL, 0xA0,
    15, 0,  ST7789_PVGAMCTRL, 0xd0, 0x0d, 0x14, 0x0b, 0x0b, 0x07, 0x3a,
            0x44, 0x50, 0x08, 0x13, 0x13, 0x2d, 0x32,
    15, 0,  ST7789_NVGAMCTRL, 0xd0, 0x0d, 0x14, 0x0b, 0x0b, 0x07, 0x3a,
            0x44, 0x50, 0x08, 0x13, 0x13, 0x2d, 0x32,
    1, 0,   ST7789_SPI2EN,
    1, 10,  ST7789_INVON,
    1, 10,  ST7789_DISPON,
    0,
};

static OPERATE_RET display_init(void)
{
    DISP_SPI_DEVICE_CFG_T config;
    memset(&config, 0, sizeof(config));
    config.width     = SCREEN_W;
    config.height    = SCREEN_H;
    config.pixel_fmt = TUYA_PIXEL_FMT_RGB565;
    config.rotation  = TUYA_DISPLAY_ROTATION_0;
    config.port      = AK_LCD_SPI_PORT;
    config.spi_clk   = AK_LCD_SPI_CLOCK_HZ;
    config.cs_pin    = AK_LCD_SPI_CS_PIN;
    config.dc_pin    = AK_LCD_DC_PIN;
    config.rst_pin   = AK_LCD_RST_PIN;
    /* P8 is PWMG0_PWM2 on T5AI. PWM (instead of plain GPIO) gives a real
     * adjustable backlight; the board's Q1 is high-active. */
    config.bl.type               = TUYA_DISP_BL_TP_PWM;
    config.bl.pwm.id             = AK_LCD_BACKLIGHT_PWM_ID;
    config.bl.pwm.cfg.polarity   = TUYA_PWM_POSITIVE;
    config.bl.pwm.cfg.count_mode = TUYA_PWM_CNT_UP;
    config.bl.pwm.cfg.duty       = 10000U;
    config.bl.pwm.cfg.cycle      = 10000U;
    config.bl.pwm.cfg.frequency  = AK_LCD_BACKLIGHT_PWM_FREQ;
    config.power.pin            = TUYA_GPIO_NUM_MAX;
    config.power.active_level   = TUYA_GPIO_LEVEL_LOW;

    tdd_disp_spi_st7789_set_init_seq(s_st7789_init_seq);
    OPERATE_RET rt = tdd_disp_spi_st7789_register(DISPLAY_NAME, &config);
    if (rt != OPRT_OK) {
        return rt;
    }
    s_display = tdl_disp_find_dev(DISPLAY_NAME);
    if (s_display == NULL) {
        return OPRT_NOT_FOUND;
    }
    TUYA_CALL_ERR_RETURN(tdl_disp_dev_get_info(s_display, &s_info));
    TUYA_CALL_ERR_RETURN(tdl_disp_dev_open(s_display));
    TUYA_CALL_ERR_RETURN(tdl_disp_set_brightness(s_display, 100));

    s_frame = tdl_disp_create_frame_buff(DISP_FB_TP_PSRAM, FRAME_BYTES);
    if (s_frame == NULL) {
        return OPRT_MALLOC_FAILED;
    }
    s_frame->x_start = 0;
    s_frame->y_start = 0;
    s_frame->fmt     = TUYA_PIXEL_FMT_RGB565;
    s_frame->width   = SCREEN_W;
    s_frame->height  = SCREEN_H;

    for (uint8_t i = 0U; i < KG_FULL_FB_SLOTS; i++) {
        s_full_fbs[i] = tdl_disp_create_frame_buff(DISP_FB_TP_PSRAM, FRAME_BYTES);
        if (s_full_fbs[i] != NULL) {
            s_full_fbs[i]->x_start = 0;
            s_full_fbs[i]->y_start = 0;
            s_full_fbs[i]->fmt     = TUYA_PIXEL_FMT_RGB565;
            s_full_fbs[i]->width   = SCREEN_W;
            s_full_fbs[i]->height  = SCREEN_H;
            s_full_fbs[i]->len     = FRAME_BYTES;
        } else {
            PR_WARN("full-screen shadow buffer %u alloc failed", i);
        }
    }

    /* Partial-flush tiles live in PSRAM, not in the internal heap that the
     * AI audio upload path depends on. One contiguous allocation is sliced
     * into per-slot buffers; fall back to two small internal tiles if PSRAM
     * is exhausted. */
    s_part_pool = tdl_disp_create_frame_buff(
        DISP_FB_TP_PSRAM, (uint32_t)KG_PART_FB_SLOTS * KG_PART_TILE_BYTES);
    if (s_part_pool != NULL && s_part_pool->frame != NULL) {
        for (uint8_t i = 0U; i < KG_PART_FB_SLOTS; i++) {
            s_part_px[i] = (uint8_t *)s_part_pool->frame +
                           (uint32_t)i * KG_PART_TILE_BYTES;
        }
        s_part_slots = KG_PART_FB_SLOTS;
    } else {
        PR_WARN("partial flush PSRAM alloc failed, using 2 internal tiles");
        s_part_px[0U] = s_part_fallback[0U];
        s_part_px[1U] = s_part_fallback[1U];
        s_part_slots  = 2U;
    }

    kg_gfx_bind(s_frame, s_info.is_swap);
    /* Billiards table bg: store in the display's byte order (is_swap) so
     * bg -> s_frame memcpy is exact. */
    s_bil_swap = s_info.is_swap;
    s_bil_fb = tdl_disp_create_frame_buff(DISP_FB_TP_PSRAM, BIL_FB_BYTES);
    s_bil_bg = tdl_disp_create_frame_buff(DISP_FB_TP_PSRAM, BIL_FB_BYTES);
    if (s_bil_fb != NULL && s_bil_bg != NULL &&
        s_bil_fb->frame != NULL && s_bil_bg->frame != NULL) {
        s_bil_fb->fmt = TUYA_PIXEL_FMT_RGB565;
        s_bil_bg->fmt = TUYA_PIXEL_FMT_RGB565;
        s_bil_px    = (uint16_t *)s_bil_fb->frame;
        s_bil_bg_px = (uint16_t *)s_bil_bg->frame;
        bilfb_build_bg();
        memset(s_bil_px, 0, BIL_FB_BYTES);
        PR_NOTICE("billiards bg %ux%u ready", (unsigned)BIL_FB_W, (unsigned)BIL_FB_H);
    } else {
        PR_ERR("billiards bg alloc failed");
    }
    return OPRT_OK;
}

static OPERATE_RET ws2812_init(void)
{
    PIXEL_DRIVER_CONFIG_T cfg = {
        .port     = AK_WS2812_SPI_PORT,
        .line_seq = GRB_ORDER,
    };
    OPERATE_RET rt = tdd_ws2812_driver_register(WS_DEV_NAME, &cfg);
    if (rt != OPRT_OK) {
        return rt;
    }
    TUYA_CALL_ERR_RETURN(tdl_pixel_dev_find(WS_DEV_NAME, &s_pixels));
    PIXEL_DEV_CONFIG_T dev = {
        .pixel_num        = AK_WS2812_COUNT,
        .pixel_resolution = 255U,
    };
    return tdl_pixel_dev_open(s_pixels, &dev);
}

static void ws_hsv(PIXEL_COLOR_T *c, int32_t h, uint8_t level)
{
    int32_t seg    = ((h % 24) + 24) % 24;
    int32_t region = seg / 4;
    int32_t frac   = (seg % 4) * level / 4;
    uint8_t up     = (uint8_t)frac;
    uint8_t dn     = (uint8_t)(level - frac);
    memset(c, 0, sizeof(*c));
    switch (region) {
    case 0: c->red = level; c->green = up; break;
    case 1: c->red = dn; c->green = level; break;
    case 2: c->green = level; c->blue = up; break;
    case 3: c->green = dn; c->blue = level; break;
    case 4: c->red = up; c->blue = level; break;
    default: c->red = level; c->blue = dn; break;
    }
}

static void led_set_logical(uint32_t logical_pos, uint8_t r, uint8_t g, uint8_t b)
{
    uint32_t chain = kg_led_chain_index(logical_pos);
    PIXEL_COLOR_T c = {0};
    c.red = r; c.green = g; c.blue = b;
    tdl_pixel_set_single_color(s_pixels, chain, 1U, &c);
}

static void leds_update(uint32_t now)
{
    if (!s_ws_ok) {
        return;
    }
    PIXEL_COLOR_T c;
    if (s_led_on && s_led_bright > 0) {
        uint8_t level = (uint8_t)((uint32_t)WS_LEVEL * (uint32_t)s_led_bright / 100U);
        if (level == 0) {
            level = 1;
        }
        ws_hsv(&c, (int32_t)(now / 60U), level);
    } else {
        c.red = c.green = c.blue = 0;
    }
    for (uint32_t i = 1; i <= 7; i++) {
        led_set_logical(i, c.red, c.green, c.blue);
    }
    tdl_pixel_dev_refresh(s_pixels);
}

static void kg_full_flush_done(TDL_DISP_FRAME_BUFF_T *fb)
{
    if (fb != NULL) {
        fb->free_cb = NULL;
    }
}

static TDL_DISP_FRAME_BUFF_T *kg_full_fb_acquire(void)
{
    for (;;) {
        for (uint8_t n = 0U; n < KG_FULL_FB_SLOTS; n++) {
            uint8_t i = (uint8_t)((s_full_next + n) % KG_FULL_FB_SLOTS);
            if (s_full_fbs[i] != NULL && s_full_fbs[i]->free_cb == NULL) {
                s_full_next = (uint8_t)((i + 1U) % KG_FULL_FB_SLOTS);
                return s_full_fbs[i];
            }
        }
        tal_system_sleep(1U);
    }
}

static void lcd_flush(void)
{
    if (!s_lcd_ok || s_frame == NULL) {
        return;
    }

    for (uint8_t i = 0U; i < KG_FULL_FB_SLOTS; i++) {
        if (s_full_fbs[i] == NULL) {
            /* Shadow allocation failed: keep the old direct behaviour. */
            tdl_disp_dev_flush(s_display, s_frame);
            return;
        }
    }

    TDL_DISP_FRAME_BUFF_T *fb = kg_full_fb_acquire();
    memcpy(fb->frame, s_frame->frame, FRAME_BYTES);
    fb->type     = s_frame->type;
    fb->fmt      = s_frame->fmt;
    fb->x_start  = 0U;
    fb->y_start  = 0U;
    fb->width    = SCREEN_W;
    fb->height   = SCREEN_H;
    fb->len      = FRAME_BYTES;
    fb->free_arg = NULL;
    fb->free_cb  = kg_full_flush_done;
    if (tdl_disp_dev_flush(s_display, fb) != OPRT_OK) {
        fb->free_cb = NULL;
    }
}

/* Partial SPI flush: copy each dirty rectangle into a small private buffer
 * and queue that buffer instead of pointing the driver at the shared s_frame.
 * The display task then owns a stable copy, so the render loop never blocks
 * waiting for the transfer and never tears the framebuffer. Slots/buffers are
 * declared near the top (PSRAM-backed) so display_init() can allocate them. */

static void kg_part_flush_done(TDL_DISP_FRAME_BUFF_T *fb)
{
    if (fb != NULL) {
        fb->free_cb = NULL;
    }
}

static uint8_t kg_part_fb_acquire(void)
{
    for (;;) {
        for (uint8_t i = 0U; i < s_part_slots; i++) {
            if (s_part_fbs[i].free_cb == NULL) {
                return i;
            }
        }
        tal_system_sleep(1U); /* all queued; let the display task drain */
    }
}

static void lcd_flush_region(uint16_t x, uint16_t y, uint16_t w, uint16_t h)
{
    if (!s_lcd_ok || s_frame == NULL || s_part_slots == 0U ||
        w == 0U || h == 0U) {
        return;
    }
    if (x >= SCREEN_W || y >= SCREEN_H) {
        return;
    }
    if ((uint32_t)x + w > SCREEN_W) {
        w = (uint16_t)(SCREEN_W - x);
    }
    if ((uint32_t)y + h > SCREEN_H) {
        h = (uint16_t)(SCREEN_H - y);
    }
    if (w > KG_PART_MAX_W) {
        w = KG_PART_MAX_W;
    }
    if (h > KG_PART_MAX_H) {
        h = KG_PART_MAX_H;
    }

    uint8_t idx = kg_part_fb_acquire();
    TDL_DISP_FRAME_BUFF_T *fb = &s_part_fbs[idx];
    uint8_t *dst = s_part_px[idx];
    const uint8_t *src =
        (const uint8_t *)&s_frame->frame[((uint32_t)y * SCREEN_W + x) * 2U];

    for (uint16_t row = 0U; row < h; row++) {
        memcpy(dst + (uint32_t)row * w * 2U,
               src  + (uint32_t)row * SCREEN_W * 2U,
               (size_t)w * 2U);
    }

    fb->type     = s_frame->type;
    fb->fmt      = s_frame->fmt;
    /* The SPI driver uses x_start/y_start as the LCD RAM window. */
    fb->x_start  = x;
    fb->y_start  = y;
    fb->width    = w;
    fb->height   = h;
    fb->frame    = dst;
    fb->len      = (uint32_t)w * h * 2U;
    fb->free_arg = NULL;
    fb->free_cb  = kg_part_flush_done;
    if (tdl_disp_dev_flush(s_display, fb) != OPRT_OK) {
        fb->free_cb = NULL;
    }
}

/* lcd_flush_region() caps one tile at 64x64. Split larger rectangles (e.g.
 * the ~284px score strip) into tiles so a score change never needs a costly
 * full-screen SPI flush just to update one line of text. */
static void lcd_flush_region_tiled(uint16_t x, uint16_t y, uint16_t w, uint16_t h)
{
    for (uint16_t ty = 0U; ty < h; ty += KG_PART_MAX_H) {
        uint16_t ch = (uint16_t)((h - ty < KG_PART_MAX_H) ? (h - ty) : KG_PART_MAX_H);
        for (uint16_t tx = 0U; tx < w; tx += KG_PART_MAX_W) {
            uint16_t cw = (uint16_t)((w - tx < KG_PART_MAX_W) ? (w - tx) : KG_PART_MAX_W);
            lcd_flush_region((uint16_t)(x + tx), (uint16_t)(y + ty), cw, ch);
        }
    }
}

/* Backlight is PWM-driven, so the SDK brightness API is a real dimmer. */
static void lcd_set_brightness(int percent)
{
    if (!s_lcd_ok) {
        return;
    }
    if (percent < 10) {
        percent = 10; /* never let the screen go fully black from settings */
    } else if (percent > 100) {
        percent = 100;
    }
    tdl_disp_set_brightness(s_display, (uint8_t)percent);
}

/* ------------------------------------------------------------ UI helpers */
/* Chinese-capable text plus the reference keyboard's title-bar look: a
 * coloured 22px band under the status bar with a short Chinese app name. */
static void ui_text(uint16_t x, uint16_t y, const char *s, uint16_t fg, uint16_t bg)
{
    kg_gfx_text_global(x, y, tr(s), fg, bg);
}

/* scale is kept for call-site readability; the actual glyph size always comes
 * from the global 12/16 px setting so the font switch is truly global. */
static void ui_text_center(uint16_t y, const char *s, uint16_t fg, uint16_t bg, uint8_t scale)
{
    (void)scale;
    const char *t = tr(s);
    uint16_t w = kg_text_width_global(t);
    kg_gfx_text_global((uint16_t)((SCREEN_W - w) / 2), y, t, fg, bg);
}

/* Back-button confirm popup -------------------------------------------------
 * K5/Back opens a prompt.  While it is up the GAME IS PAUSED and the prompt
 * stays until resolved:
 *   - pressing Back again CANCELS it and resumes the game;
 *   - tapping the KNOB confirms and exits to the game's inner menu.
 * It never times out: the user explicitly wants it to stay until answered. */
static bool back_confirm_active(void)
{
    return s_back_confirm_at != 0U;
}

static void back_confirm_toggle(uint16_t token)
{
    uint32_t now = tal_system_get_millisecond();
    if (back_confirm_active() && s_back_confirm_token == token) {
        /* Second Back press -> cancel, stay in the game.  Billiards paints
         * only the table region on normal frames, so force a full repaint to
         * erase the prompt band drawn over the top info area. */
        s_back_confirm_at = 0U;
        s_back_confirm_token = 0U;
        s_bil_dirty_full = true;
    } else {
        /* First Back press -> open the prompt. */
        s_back_confirm_at = now;
        s_back_confirm_token = token;
    }
    s_dirty = true;
}

static void back_confirm_accept(void)
{
    if (!back_confirm_active()) return;
    uint16_t token = s_back_confirm_token;
    s_back_confirm_at = 0U;
    s_back_confirm_token = 0U;
    if (token >= 1000U && token < 2000U) {
        bd_back_to_mode();       /* gomoku / xiangqi -> their mode menu */
    } else if (token >= 2000U && token < 3000U) {
        bil_back_to_mode();      /* billiards -> its mode menu */
    } else {
        exit_to_menu();          /* arcade mini-games -> main menu */
    }
    s_dirty = true;
}

static void draw_back_confirm(void)
{
    if (!back_confirm_active()) return;
    /* Prompt replaces the top info line (where "你赢了" / turn text lives).
     * Use the raw expression because BD_INFO_Y is defined later in this file. */
    uint16_t y = SB_HEIGHT + 24U;
    kg_gfx_fill_rect(8, y, SCREEN_W - 16U, 18U, KG_RGB565(60, 40, 0));
    kg_gfx_fill_rect(8, y, SCREEN_W - 16U, 1U, KG_YELLOW);
    kg_gfx_fill_rect(8, (uint16_t)(y + 17U), SCREEN_W - 16U, 1U, KG_YELLOW);
    ui_text_center((uint16_t)(y + 1U), tr("返回键=继续  旋钮=退出"), KG_YELLOW,
                   KG_RGB565(60, 40, 0), 0);
    lcd_flush();
}

static void ui_text_box_center(uint16_t x, uint16_t y, uint16_t w,
                               const char *s, uint16_t fg, uint16_t bg)
{
    const char *t = tr(s);
    uint16_t tw = kg_text_width_global(t);
    kg_gfx_text_global((uint16_t)(x + (w > tw ? (w - tw) / 2 : 0)), y, t, fg, bg);
}

/* --------------------------------------------------- menu conversation bubble */
static uint8_t chat_utf8_len(uint8_t lead)
{
    if (lead < 0x80U) {
        return 1;
    }
    if ((lead & 0xE0U) == 0xC0U) {
        return 2;
    }
    if ((lead & 0xF0U) == 0xE0U) {
        return 3;
    }
    if ((lead & 0xF8U) == 0xF0U) {
        return 4;
    }
    return 1;
}

/* Split one UTF-8 string into width-limited lines. CJK glyphs are full-width
 * (12/16 px); printable ASCII is half-width, matching kg_glyph_advance() so
 * English wraps at the same column where it is actually drawn. */
static void chat_add_wrapped(const char *text, uint16_t max_w, uint16_t color)
{
    if (text == NULL || s_chat_line_count >= KG_CHAT_MAX_LINES) {
        return;
    }
    const uint8_t *p = (const uint8_t *)text;
    const uint8_t font_px = kg_gfx_font_px();
    size_t used = 0;
    uint16_t used_w = 0;

    while (*p != 0U) {
        if (*p == (uint8_t)'\n') {
            if (used > 0U) {
                s_chat_line_colors[s_chat_line_count] = color;
                s_chat_line_count++;
                if (s_chat_line_count >= KG_CHAT_MAX_LINES) {
                    return;
                }
            }
            used = 0;
            used_w = 0;
            p++;
            continue;
        }

        uint8_t n = chat_utf8_len(*p);
        uint16_t char_w = kg_glyph_advance(*p < 0x80U ? *p : 0x4E2DU, font_px);
        if ((used + n >= KG_CHAT_LINE_BYTES) ||
            (used > 0U && (uint16_t)(used_w + char_w) > max_w)) {
            s_chat_line_colors[s_chat_line_count] = color;
            s_chat_line_count++;
            if (s_chat_line_count >= KG_CHAT_MAX_LINES) {
                return;
            }
            used = 0;
            used_w = 0;
            continue; /* retry this character on the new line */
        }

        memcpy(&s_chat_lines[s_chat_line_count][used], p, n);
        used += n;
        s_chat_lines[s_chat_line_count][used] = '\0';
        used_w = (uint16_t)(used_w + char_w);
        p += n;
    }

    if (used > 0U) {
        s_chat_line_colors[s_chat_line_count] = color;
        s_chat_line_count++;
    }
}

static void chat_build_lines(const char *said, const char *repl, uint16_t max_w)
{
    char buf[256];
    s_chat_line_count = 0;
    if (said != NULL && said[0] != '\0') {
        snprintf(buf, sizeof(buf), tr("你:%s"), said ? said : "");
        chat_add_wrapped(buf, max_w, KG_YELLOW);
    }
    if (repl != NULL && repl[0] != '\0') {
        snprintf(buf, sizeof(buf), tr("AI:%s"), repl);
        chat_add_wrapped(buf, max_w, KG_GREEN);
    }
}

static void draw_chat_bubble(uint32_t now, bool voice_busy)
{
    if (!voice_busy &&
        (s_chat_updated_ms == 0U ||
         (uint32_t)(now - s_chat_updated_ms) >= KG_CHAT_HIDE_MS)) {
        return; /* no dialogue in the last 5 seconds */
    }

    const char *said = kg_voice_last_text();
    const char *repl = kg_voice_reply_text();
    if ((said == NULL || said[0] == '\0') &&
        (repl == NULL || repl[0] == '\0')) {
        return;
    }

    const uint16_t bx = 8U;
    const uint16_t by = 162U; /* below the app names after cards moved up */
    const uint16_t bw = SCREEN_W - 16U;
    const uint16_t bh = 76U;
    const uint16_t card_bg = KG_RGB565(18, 18, 24);
    kg_gfx_fill_rect(bx, by, bw, bh, card_bg);
    kg_gfx_fill_rect(bx, by, bw, 1U, KG_DKGRAY);

    chat_build_lines(said, repl, (uint16_t)(bw - 8U));

    uint8_t line_h = (uint8_t)(kg_gfx_font_px() + 2U);
    uint8_t visible = (uint8_t)((bh - 8U) / line_h);
    if (visible == 0U) {
        visible = 1U;
    }

    uint8_t offset = 0U;
    if (s_chat_line_count > visible) {
        uint32_t span = (uint32_t)(s_chat_line_count - visible) + 1U;
        uint32_t ticks = (uint32_t)(now - s_chat_updated_ms) / KG_CHAT_SCROLL_MS;
        offset = (uint8_t)(ticks % span);
    }

    for (uint8_t i = 0U; i < visible && (uint8_t)(offset + i) < s_chat_line_count; i++) {
        uint8_t li = (uint8_t)(offset + i);
        ui_text((uint16_t)(bx + 4U), (uint16_t)(by + 4U + i * line_h),
                s_chat_lines[li], s_chat_line_colors[li], card_bg);
    }
}

/* Starts a page: clears the whole content area (otherwise the previous
 * menu cards stay visible behind the new page) and draws the title bar. */
static void ui_title(const char *title, uint16_t bg, uint16_t fg)
{
    kg_gfx_fill_rect(0, SB_HEIGHT, SCREEN_W, (uint16_t)(SCREEN_H - SB_HEIGHT), KG_BLACK);
    kg_gfx_fill_rect(0, SB_HEIGHT, SCREEN_W, 22, bg);
    ui_text(8, SB_HEIGHT + 5, title, fg, bg);
}

/* ------------------------------------------------------------ menu icons */
static void draw_icon_tetris(uint16_t x, uint16_t y, uint8_t cell)
{
    static const uint16_t cols[4] = {KG_CYAN, KG_YELLOW, KG_MAGENTA, KG_GREEN};
    static const uint8_t  pos[4][2] = {{1,0},{0,1},{1,1},{2,1}};
    for (int i = 0; i < 4; i++) {
        kg_gfx_fill_rect((uint16_t)(x + pos[i][0] * cell), (uint16_t)(y + pos[i][1] * cell),
                         (uint8_t)(cell - 1), (uint8_t)(cell - 1), cols[i]);
    }
}

static void draw_icon_snake(uint16_t x, uint16_t y, uint8_t cell)
{
    static const uint8_t pos[4][2] = {{0,2},{1,2},{2,2},{2,1}};
    for (int i = 0; i < 4; i++) {
        kg_gfx_fill_rect((uint16_t)(x + pos[i][0] * cell), (uint16_t)(y + pos[i][1] * cell),
                         (uint8_t)(cell - 1), (uint8_t)(cell - 1),
                         i == 0 ? KG_GREEN : KG_RGB565(40, 160, 60));
    }
    kg_gfx_fill_rect((uint16_t)(x + 3 * cell), (uint16_t)(y + cell),
                     (uint8_t)(cell - 1), (uint8_t)(cell - 1), KG_RED);
}

static void draw_icon_2048(uint16_t x, uint16_t y, uint8_t cell)
{
    kg_gfx_fill_rect(x, y, (uint8_t)(cell * 4 - 1), (uint8_t)(cell * 3 - 1), KG_ORANGE);
    kg_gfx_text((uint16_t)(x + 4), (uint16_t)(y + cell), "2048", KG_WHITE, KG_ORANGE, 1);
}

/* Paddle + brick wall icon for Breakout. */
static void draw_icon_breakout(uint16_t x, uint16_t y, uint8_t cell)
{
    static const uint16_t cols[4] = {KG_RED, KG_YELLOW, KG_GREEN, KG_CYAN};
    for (uint8_t i = 0; i < 4; i++) {
        kg_gfx_fill_rect((uint16_t)(x + i * cell), y,
                         (uint8_t)(cell - 1), (uint8_t)(cell - 1), cols[i]);
    }
    kg_gfx_fill_rect((uint16_t)(x + cell), (uint16_t)(y + 2U * cell),
                     (uint8_t)(cell * 2), (uint8_t)(cell / 2U), KG_YELLOW);
    kg_gfx_fill_rect((uint16_t)(x + cell), (uint16_t)(y + 3U * cell / 2U),
                     2U, 2U, KG_WHITE);
}

/* Microphone icon for the Voice Bridge app. */
static void draw_icon_bridge(uint16_t x, uint16_t y, uint8_t cell)
{
    uint16_t mic_x = (uint16_t)(x + cell);
    kg_gfx_fill_rect(mic_x, y, (uint8_t)(cell * 2), (uint8_t)(cell * 2 + 2), KG_CYAN);       /* capsule */
    kg_gfx_fill_rect((uint16_t)(x + 2), (uint16_t)(y + cell), (uint8_t)(cell * 4 - 4), 1, KG_CYAN); /* stand */
}

/* Gear-ish icon for the Settings app. */
static void draw_icon_setting(uint16_t x, uint16_t y, uint8_t cell)
{
    uint16_t cx = (uint16_t)(x + cell * 2);
    uint16_t cy = (uint16_t)(y + cell * 2);
    kg_gfx_fill_rect((uint16_t)(cx - cell / 2), y, cell, (uint8_t)(cell * 4), KG_YELLOW); /* vertical bar */
    kg_gfx_fill_rect((uint16_t)(cx - cell), (uint16_t)(cy - cell / 2),
                     (uint8_t)(cell * 2), cell, KG_YELLOW);                                  /* horizontal bar */
    kg_gfx_fill_rect((uint16_t)(cx - cell / 2 - 1), (uint16_t)(cy - cell / 2 - 1),
                     (uint8_t)(cell + 2), (uint8_t)(cell + 2), KG_ORANGE);                   /* center knob */
}

/* Board-game icon: a small grid with two stones (black + red / black + white). */
static void draw_icon_board(uint16_t x, uint16_t y, uint8_t cell, bool xiangqi)
{
    for (uint8_t i = 0U; i <= 4U; i++) {
        kg_gfx_fill_rect((uint16_t)(x + i * cell / 2U), y, 1U,
                         (uint8_t)(cell * 2U), KG_DKGRAY);
        kg_gfx_fill_rect(x, (uint16_t)(y + i * cell / 2U),
                         (uint8_t)(cell * 2U), 1U, KG_DKGRAY);
    }
    kg_gfx_fill_rect((uint16_t)(x + cell / 2U - 1U), (uint16_t)(y + cell / 2U - 1U),
                     3U, 3U, KG_DKGRAY);
    kg_gfx_fill_rect((uint16_t)(x + cell / 2U * 3U - 1U),
                     (uint16_t)(y + cell / 2U * 3U - 1U),
                     3U, 3U, xiangqi ? KG_RED : KG_WHITE);
}

static void draw_card(int game, uint16_t cx, uint16_t cy, uint8_t scale, bool selected)
{
    uint16_t size = (uint8_t)(28U * scale);
    uint16_t x = (uint16_t)(cx - size / 2);
    uint16_t y = (uint16_t)(cy - size / 2);
    uint16_t border = selected ? KG_YELLOW : KG_DKGRAY;
    uint16_t bg = selected ? KG_RGB565(30, 34, 48) : KG_RGB565(18, 18, 24);

    kg_gfx_fill_rect((uint16_t)(x - 2), (uint16_t)(y - 2), (uint16_t)(size + 4), (uint16_t)(size + 4), border);
    kg_gfx_fill_rect(x, y, size, size, bg);

    uint8_t cell = (uint8_t)(scale * 5);
    uint16_t ix = (uint16_t)(cx - cell * 2);
    uint16_t iy = (uint16_t)(cy - cell * 2);
    if (game == APP_TETRIS) {
        draw_icon_tetris(ix, iy, cell);
    } else if (game == APP_SNAKE) {
        draw_icon_snake(ix, iy, cell);
    } else if (game == APP_BREAKOUT) {
        draw_icon_breakout(ix, iy, cell);
    } else if (game == APP_2048) {
        draw_icon_2048((uint16_t)(cx - cell * 2), (uint16_t)(cy - cell), cell);
    } else if (game == APP_GOMOKU) {
        draw_icon_board(ix, iy, cell, false);
    } else if (game == APP_XIANGQI) {
        draw_icon_board(ix, iy, cell, true);
    } else if (game == APP_BRIDGE) {
        draw_icon_bridge(ix, iy, cell);
    } else {
        draw_icon_setting(ix, iy, cell);
    }

    static const char *const names[APP_COUNT] = {
        "俄罗斯方块", "贪吃蛇", "打砖块", "2048", "台球", "语音桥接", "设置",
        "五子棋", "中国象棋"
    };
    const char *name = tr(names[game]);
    uint16_t tw = kg_text_width_global(name);
    kg_gfx_text_global((uint16_t)(cx - tw / 2), (uint16_t)(y + size + 8), name,
                       selected ? KG_YELLOW : KG_GRAY, KG_BLACK);
}

static void draw_menu(void)
{
    sb_draw();
    kg_gfx_fill_rect(0, SB_HEIGHT, SCREEN_W, (uint16_t)(SCREEN_H - SB_HEIGHT), KG_BLACK);

    /* Cards sit above the conversation bubble so app names are never covered. */
    for (int i = 0; i < APP_COUNT; i++) {
        int off = (i - s_menu_sel + APP_COUNT) % APP_COUNT;
        if (off == 0) {
            draw_card(i, 160, 94, 3, true);
        } else if (off == 1) {
            draw_card(i, 266, 106, 2, false);
        } else if (off == APP_COUNT - 1) {
            draw_card(i, 54, 106, 2, false);
        }
    }

    voice_state_t vs = kg_voice_state();
    bool voice_busy = (vs == VOICE_RECORDING || vs == VOICE_UPLOADING ||
                       vs == VOICE_THINKING || vs == VOICE_SPEAKING);
    draw_chat_bubble(tal_system_get_millisecond(), voice_busy);
    lcd_flush();
}

/* Short status-bar chip for the voice state (shown on every screen). */
static const char *voice_chip_text(voice_state_t vs, uint16_t *color)
{
    switch (vs) {
    case VOICE_INITIALIZING: *color = KG_YELLOW; return "启动中";
    case VOICE_RECORDING:    *color = KG_RED;    return "录音";
    case VOICE_UPLOADING:    *color = KG_YELLOW; return "识别";
    case VOICE_THINKING:     *color = KG_YELLOW; return "思考";
    case VOICE_SPEAKING:     *color = KG_GREEN;  return "播报";
    case VOICE_READY:        *color = KG_GREEN;  return "就绪";
    case VOICE_ERROR:        *color = KG_RED;    return "错误";
    default:                 return NULL;
    }
}

/* ------------------------------------------------------------ voice / dialogue */
/* VOICE BRIDGE: pure ASR-to-PC mode. No LLM / no TTS / no AI reply display.
 * The words you say are sent as T:<text> to the PC and pasted into the
 * focused input field by tools/bridge/bridge.js. */
static void draw_bridge(void)
{
    sb_draw();
    ui_title("语音桥接", KG_RGB565(18, 96, 108), KG_WHITE);

    voice_state_t vs = kg_voice_state();
    const char *st;
    uint16_t sc;
    if (vs == VOICE_RECORDING) {
        st = "正在听…"; sc = KG_RED;
    } else if (vs == VOICE_UPLOADING || vs == VOICE_INITIALIZING) {
        st = "识别中…"; sc = KG_YELLOW;
    } else if (vs == VOICE_READY) {
        st = "准备就绪"; sc = KG_GREEN;
    } else if (vs == VOICE_ERROR) {
        st = "初始化失败"; sc = KG_RED;
    } else {
        st = kg_provision_online() ? "连接中…" : "云端离线"; sc = KG_GRAY;
    }
    ui_text_center(SB_HEIGHT + 36, st, sc, KG_BLACK, 2);

    /* Last recognised words: this is exactly what is sent to the PC. */
    const char *txt = kg_voice_last_text();
    uint16_t card_y = SB_HEIGHT + 86;
    kg_gfx_fill_rect(16, card_y, SCREEN_W - 32, 68, KG_RGB565(18, 18, 24));
    kg_gfx_fill_rect(16, card_y, SCREEN_W - 32, 1, KG_DKGRAY);
    ui_text(24, (uint16_t)(card_y + 10), "已发送至电脑", KG_GRAY, KG_RGB565(18, 18, 24));
    if (txt != NULL && txt[0] != '\0') {
        ui_text(24, (uint16_t)(card_y + 32), txt, KG_WHITE, KG_RGB565(18, 18, 24));
    } else {
        ui_text(24, (uint16_t)(card_y + 32), "等待说话…", KG_DKGRAY, KG_RGB565(18, 18, 24));
    }
    lcd_flush();
}

/* ------------------------------------------------------------ settings app */
static void draw_setting(void)
{
    sb_draw();
    ui_title("设置", KG_YELLOW, KG_BLACK);

    /* Reference keyboard layout: a scrollable list of rows, label left and
     * value right. The selected row is framed; while editing, new values are
     * yellow until the second knob tap commits them. No key hints on screen. */
    const uint16_t row_x = 12;
    const uint16_t row_w = SCREEN_W - 24;
    const uint8_t  row_h = (s_ui_font_px >= 16) ? 22U : 18U;
    const uint8_t  row_bg = (uint8_t)(row_h - 1U);
    const uint16_t y0 = SB_HEIGHT + 30;

    static const char *const labels[SET_ITEM_COUNT] = {
        "音量", "灯光电源", "灯光亮度", "屏幕亮度", "字号", "语音模式", "语言", "游戏音效"
    };
    char values[SET_ITEM_COUNT][24];
    snprintf(values[SET_ITEM_VOLUME], sizeof(values[0]), "< %3d%% >", s_setting_vol);
    snprintf(values[SET_ITEM_LED_POWER], sizeof(values[0]), "< %s >",
             tr(s_setting_led_on ? "开" : "关"));
    snprintf(values[SET_ITEM_LED_BRIGHT], sizeof(values[0]), "< %3d%% >", s_setting_led_bright);
    snprintf(values[SET_ITEM_SCREEN_BRIGHT], sizeof(values[0]), "< %3d%% >",
             s_setting_screen_bright);
    snprintf(values[SET_ITEM_FONT], sizeof(values[0]), "< %dpx >", s_setting_font_px);
    snprintf(values[SET_ITEM_VOICE_MODE], sizeof(values[0]), "< %s >",
             tr(s_setting_asr_only ? "仅识别" : "对话"));
    snprintf(values[SET_ITEM_LANGUAGE], sizeof(values[0]), "< %s >",
             tr(s_setting_lang_en ? "英文" : "中文"));
    snprintf(values[SET_ITEM_SFX], sizeof(values[0]), "< %s >",
             tr(s_setting_sfx ? "开" : "关"));

    for (int i = 0; i < SET_ITEM_COUNT; i++) {
        uint16_t y  = (uint16_t)(y0 + i * row_h);
        bool     sel = (i == s_setting_sel);
        uint16_t bg  = sel ? KG_RGB565(30, 34, 48) : KG_BLACK;
        uint16_t line = sel ? KG_YELLOW : KG_DKGRAY;
        kg_gfx_fill_rect(row_x, y, row_w, row_bg, bg);
        kg_gfx_fill_rect(row_x, y, row_w, 1, line);
        kg_gfx_fill_rect(row_x, (uint16_t)(y + row_bg - 1), row_w, 1, line);
        kg_gfx_fill_rect(row_x, y, 1, row_bg, line);
        kg_gfx_fill_rect((uint16_t)(row_x + row_w - 1), y, 1, row_bg, line);

        uint16_t label_fg = sel ? KG_WHITE : KG_GRAY;
        uint16_t value_fg = (sel && (s_setting_editing || s_setting_dirty))
                            ? KG_YELLOW : (sel ? KG_GREEN : KG_GRAY);
        ui_text(24, (uint16_t)(y + 2), labels[i], label_fg, bg);
        ui_text(176, (uint16_t)(y + 2), values[i], value_fg, bg);
    }
    lcd_flush();
}

/* ------------------------------------------------------------ tetris draw */
/* The title bar occupies SB_HEIGHT..SB_HEIGHT+22, so the board starts below it
 * and uses a slightly smaller cell to stay inside 240px. */
#define TRS_CELL     8U
#define TRS_BOARD_X  30U
#define TRS_BOARD_Y  (SB_HEIGHT + 24U)

static const uint16_t s_tetris_shapes[7][4] = {
    {0x0F00, 0x2222, 0x00F0, 0x4444},
    {0x06C0, 0x06C0, 0x06C0, 0x06C0},
    {0x0E40, 0x04C0, 0x0380, 0x4640},
    {0x06C0, 0x2640, 0x06C0, 0x2640},
    {0x0C60, 0x4620, 0x0C60, 0x4620},
    {0x0E80, 0x4460, 0x02E0, 0x0622},
    {0x0E20, 0x6440, 0x0740, 0x2260},
};

static void draw_piece_at(int px, int py, int piece, int rot, uint16_t color)
{
    uint16_t mask = s_tetris_shapes[piece][rot & 3];
    for (int row = 0; row < 4; row++) {
        for (int col = 0; col < 4; col++) {
            uint16_t bit = (uint16_t)(1U << (15U - (uint32_t)(row * 4 + col)));
            if ((mask & bit) == 0) {
                continue;
            }
            int bx = px + col;
            int by = py + row;
            if (by < 0 || by >= TRS_ROWS || bx < 0 || bx >= TRS_COLS) {
                continue;
            }
            kg_gfx_fill_rect((uint16_t)(TRS_BOARD_X + bx * TRS_CELL),
                             (uint16_t)(TRS_BOARD_Y + by * TRS_CELL),
                             (uint8_t)(TRS_CELL - 1), (uint8_t)(TRS_CELL - 1), color);
        }
    }
}

static void draw_tetris(void)
{
    sb_draw();
    ui_title("俄罗斯方块", KG_CYAN, KG_BLACK);

    kg_gfx_fill_rect(TRS_BOARD_X - 2, TRS_BOARD_Y - 2,
                     TRS_COLS * TRS_CELL + 4, TRS_ROWS * TRS_CELL + 4, KG_DKGRAY);
    kg_gfx_fill_rect(TRS_BOARD_X, TRS_BOARD_Y,
                     TRS_COLS * TRS_CELL, TRS_ROWS * TRS_CELL, KG_BLACK);

    for (int r = 0; r < TRS_ROWS; r++) {
        for (int c = 0; c < TRS_COLS; c++) {
            uint8_t v = s_tetris.board[r][c];
            if (v != 0) {
                kg_gfx_fill_rect((uint16_t)(TRS_BOARD_X + c * TRS_CELL),
                                 (uint16_t)(TRS_BOARD_Y + r * TRS_CELL),
                                 (uint8_t)(TRS_CELL - 1), (uint8_t)(TRS_CELL - 1), trs_cell_color(v));
            }
        }
    }
    draw_piece_at(s_tetris.x, s_tetris.y, s_tetris.piece, s_tetris.rotation,
                  trs_cell_color((uint8_t)(s_tetris.piece + 1)));

    uint16_t ix = TRS_BOARD_X + TRS_COLS * TRS_CELL + 14;
    char buf[24];
    ui_text(ix, SB_HEIGHT + 34, "分数", KG_GRAY, KG_BLACK);
    snprintf(buf, sizeof(buf), "%lu", (unsigned long)s_tetris.score);
    ui_text(ix, SB_HEIGHT + 52, buf, KG_WHITE, KG_BLACK);
    ui_text(ix, SB_HEIGHT + 84, "行数", KG_GRAY, KG_BLACK);
    snprintf(buf, sizeof(buf), "%lu", (unsigned long)s_tetris.lines);
    ui_text(ix, SB_HEIGHT + 102, buf, KG_WHITE, KG_BLACK);
    ui_text(ix, SB_HEIGHT + 134, "等级", KG_GRAY, KG_BLACK);
    snprintf(buf, sizeof(buf), "%lu", (unsigned long)(s_tetris.level + 1));
    ui_text(ix, SB_HEIGHT + 152, buf, KG_YELLOW, KG_BLACK);

    if (s_tetris.state == TRS_PAUSED) {
        kg_gfx_fill_rect(TRS_BOARD_X + 8, TRS_BOARD_Y + 64, 64, 32, KG_BLACK);
        ui_text_box_center(TRS_BOARD_X + 8, TRS_BOARD_Y + 72, 64, "暂停", KG_YELLOW, KG_BLACK);
    } else if (s_tetris.state == TRS_OVER) {
        kg_gfx_fill_rect(16, 120, SCREEN_W - 32, 50, KG_BLACK);
        ui_text_center(132, "游戏结束", KG_RED, KG_BLACK, 0);
    }
    lcd_flush();
}

/* ------------------------------------------------------------ snake draw */
static void draw_snake(void)
{
    sb_draw();
    ui_title("贪吃蛇", KG_GREEN, KG_BLACK);

    uint16_t ox = 12;
    uint16_t oy = SB_HEIGHT + 26;
    const uint8_t cs = 8;
    kg_gfx_fill_rect((uint16_t)(ox - 1), (uint16_t)(oy - 1),
                     (uint16_t)(SNAKE_COLS * cs + 2), (uint16_t)(SNAKE_ROWS * cs + 2), KG_DKGRAY);
    kg_gfx_fill_rect(ox, oy, (uint16_t)(SNAKE_COLS * cs), (uint16_t)(SNAKE_ROWS * cs), KG_BLACK);

    if (s_snake.food_valid) {
        kg_gfx_fill_rect((uint16_t)(ox + s_snake.food_x * cs), (uint16_t)(oy + s_snake.food_y * cs),
                         (uint8_t)(cs - 1), (uint8_t)(cs - 1), KG_RED);
    }
    for (uint16_t i = 0; i < s_snake.len; i++) {
        uint16_t color = (i == 0) ? KG_YELLOW : KG_RGB565(40, 180, 80);
        kg_gfx_fill_rect((uint16_t)(ox + s_snake.cells[i][0] * cs),
                         (uint16_t)(oy + s_snake.cells[i][1] * cs),
                         (uint8_t)(cs - 1), (uint8_t)(cs - 1), color);
    }

    uint16_t ix = (uint16_t)(ox + SNAKE_COLS * cs + 12);
    char buf[24];
    ui_text(ix, SB_HEIGHT + 34, "分数", KG_GRAY, KG_BLACK);
    snprintf(buf, sizeof(buf), "%lu", (unsigned long)s_snake.score);
    ui_text(ix, SB_HEIGHT + 52, buf, KG_WHITE, KG_BLACK);
    ui_text(ix, SB_HEIGHT + 84, "长度", KG_GRAY, KG_BLACK);
    snprintf(buf, sizeof(buf), "%u", (unsigned)s_snake.len);
    ui_text(ix, SB_HEIGHT + 102, buf, KG_WHITE, KG_BLACK);
    ui_text(ix, SB_HEIGHT + 134, "等级", KG_GRAY, KG_BLACK);
    snprintf(buf, sizeof(buf), "%u", (unsigned)(s_snake.level + 1));
    ui_text(ix, SB_HEIGHT + 152, buf, KG_YELLOW, KG_BLACK);

    if (s_snake.state == SNK_PAUSED) {
        kg_gfx_fill_rect(60, 120, 100, 32, KG_BLACK);
        ui_text_box_center(60, 128, 100, "暂停", KG_YELLOW, KG_BLACK);
    } else if (s_snake.state == SNK_OVER) {
        kg_gfx_fill_rect(24, 118, 136, 52, KG_BLACK);
        ui_text_box_center(24, 130, 136, "游戏结束", KG_RED, KG_BLACK);
    }
    lcd_flush();
}

/* --------------------------------------------------------- breakout draw */
#define BRK_DRAW_X 16U
#define BRK_DRAW_Y 50U
#define BRK_TRAIL_LEN 8U

/* Keep the trail clearly dimmer than the ball: bright 8px dots read as extra
 * balls at the impact point after a bounce. */
static const uint16_t s_brk_trail_colors[BRK_TRAIL_LEN] = {
    KG_RGB565(140, 140, 140), KG_RGB565(125, 125, 125),
    KG_RGB565(110, 110, 110), KG_RGB565(95, 95, 95),
    KG_RGB565(80, 80, 80),   KG_RGB565(65, 65, 65),
    KG_RGB565(50, 50, 50),   KG_RGB565(40, 40, 40),
};
static int      s_brk_trail_x[BRK_TRAIL_LEN];
static int      s_brk_trail_y[BRK_TRAIL_LEN];
static uint8_t  s_brk_trail_count = 0U;
static uint16_t s_brk_ball_bx = 0U, s_brk_ball_by = 0U;
static uint16_t s_brk_ball_bw = 0U, s_brk_ball_bh = 0U;
static bool     s_brk_ball_box_valid = false;
static int      s_brk_prev_paddle_x = -1;
static uint32_t s_brk_last_score = 0U;
static uint16_t s_brk_last_lives = 0U;
static uint16_t s_brk_last_level = 0U;
static brk_state_t s_brk_last_state = BRK_READY;
static uint32_t s_brk_last_event_seq = 0U;
static bool     s_brk_fast_valid = false;

static void brk_draw_score(void)
{
    char buf[48];
    snprintf(buf, sizeof(buf), tr("分数 %lu  生命 %u  关卡 %u"),
             (unsigned long)s_breakout.score,
             (unsigned)s_breakout.lives, (unsigned)s_breakout.level);
    kg_gfx_fill_rect((uint16_t)(BRK_DRAW_X + 2U), (uint16_t)(BRK_DRAW_Y + 2U),
                     (uint16_t)(BRK_FIELD_W - 4U),
                     (uint8_t)(kg_gfx_font_px() + 2U), KG_BLACK);
    ui_text((uint16_t)(BRK_DRAW_X + 4U), (uint16_t)(BRK_DRAW_Y + 2U), buf, KG_WHITE, KG_BLACK);
}

/* Redraw only the bricks intersecting a dirty rectangle. */
static void brk_redraw_bricks_in(uint16_t x, uint16_t y, uint16_t w, uint16_t h)
{
    for (uint8_t r = 0; r < BRK_BRICK_ROWS; r++) {
        uint16_t by = (uint16_t)(BRK_DRAW_Y + BRK_BRICK_TOP +
                                 r * (BRK_BRICK_H + BRK_BRICK_VGAP));
        if ((uint32_t)by + BRK_BRICK_H <= y || by >= (uint32_t)y + h) {
            continue;
        }
        for (uint8_t c = 0; c < BRK_BRICK_COLS; c++) {
            if (!s_breakout.bricks[r][c]) {
                continue;
            }
            uint16_t bx = (uint16_t)(BRK_DRAW_X + c * (BRK_BRICK_W + BRK_BRICK_GAP));
            if ((uint32_t)bx + BRK_BRICK_W <= x || bx >= (uint32_t)x + w) {
                continue;
            }
            kg_gfx_fill_rect(bx, by, BRK_BRICK_W, BRK_BRICK_H, brk_brick_color(r));
            kg_gfx_fill_rect(bx, by, BRK_BRICK_W, 1U, KG_WHITE);
        }
    }
}

static void brk_restore_ball_bg(uint16_t x, uint16_t y, uint16_t w, uint16_t h)
{
    kg_gfx_fill_rect(x, y, w, h, KG_BLACK);
    if (y < (uint16_t)(BRK_DRAW_Y + 18U) &&
        (uint32_t)y + h > (uint32_t)(BRK_DRAW_Y + 2U)) {
        brk_draw_score();
    }
    brk_redraw_bricks_in(x, y, w, h);
}

static void brk_push_trail(void)
{
    /* Only sample when the ball actually moved. The draw loop runs every
     * 5ms while physics runs every 8ms, so duplicate samples would waste
     * trail slots and make the comet tail much shorter than intended. */
    if (s_brk_trail_count > 0U &&
        s_brk_trail_x[0] == s_breakout.ball_x &&
        s_brk_trail_y[0] == s_breakout.ball_y) {
        return;
    }
    for (uint8_t i = BRK_TRAIL_LEN - 1U; i > 0U; i--) {
        s_brk_trail_x[i] = s_brk_trail_x[i - 1U];
        s_brk_trail_y[i] = s_brk_trail_y[i - 1U];
    }
    s_brk_trail_x[0] = s_breakout.ball_x;
    s_brk_trail_y[0] = s_breakout.ball_y;
    if (s_brk_trail_count < BRK_TRAIL_LEN) {
        s_brk_trail_count++;
    }
}

static void brk_calc_ball_box(uint16_t *x, uint16_t *y, uint16_t *w, uint16_t *h)
{
    int min_x = s_breakout.ball_x - (int)BRK_BALL_R - 5;
    int max_x = s_breakout.ball_x + (int)BRK_BALL_R + 5;
    int min_y = s_breakout.ball_y - (int)BRK_BALL_R - 2;
    int max_y = s_breakout.ball_y + (int)BRK_BALL_R + 2;
    for (uint8_t i = 0U; i < s_brk_trail_count; i++) {
        if (s_brk_trail_x[i] - (int)BRK_BALL_R - 2 < min_x) {
            min_x = s_brk_trail_x[i] - (int)BRK_BALL_R - 2;
        }
        if (s_brk_trail_x[i] + (int)BRK_BALL_R + 2 > max_x) {
            max_x = s_brk_trail_x[i] + (int)BRK_BALL_R + 2;
        }
        if (s_brk_trail_y[i] - (int)BRK_BALL_R - 2 < min_y) {
            min_y = s_brk_trail_y[i] - (int)BRK_BALL_R - 2;
        }
        if (s_brk_trail_y[i] + (int)BRK_BALL_R + 2 > max_y) {
            max_y = s_brk_trail_y[i] + (int)BRK_BALL_R + 2;
        }
    }
    if (min_x < 0) min_x = 0;
    if (min_y < 0) min_y = 0;
    if (max_x >= (int)BRK_FIELD_W) max_x = (int)BRK_FIELD_W - 1;
    if (max_y >= (int)BRK_FIELD_H) max_y = (int)BRK_FIELD_H - 1;
    *x = (uint16_t)(BRK_DRAW_X + min_x);
    *y = (uint16_t)(BRK_DRAW_Y + min_y);
    *w = (uint16_t)(max_x - min_x + 1);
    *h = (uint16_t)(max_y - min_y + 1);
}

static void brk_fill_field_rect(int x, int y, int w, int h, uint16_t color)
{
    int x0 = (int)BRK_DRAW_X;
    int y0 = (int)BRK_DRAW_Y;
    int x1 = x0 + (int)BRK_FIELD_W;
    int y1 = y0 + (int)BRK_FIELD_H;
    if (x < x0) { w -= x0 - x; x = x0; }
    if (y < y0) { h -= y0 - y; y = y0; }
    if (x + w > x1) { w = x1 - x; }
    if (y + h > y1) { h = y1 - y; }
    if (w > 0 && h > 0) {
        kg_gfx_fill_rect((uint16_t)x, (uint16_t)y, (uint16_t)w,
                         (uint16_t)h, color);
    }
}

static uint16_t brk_aa_gray(int rem)
{
    int v = (255 * rem) / 16;
    if (v < 0) v = 0;
    if (v > 255) v = 255;
    return KG_RGB565(v, v, v);
}

static void brk_sub_split(int sub, int *off, int *rem)
{
    int q = sub / 16;
    int r = sub % 16;
    if (r < 0) {
        r += 16;
        q--;
    }
    *off = q;
    *rem = r;
}

static void brk_draw_ball_trail(void)
{
    if (s_breakout.state == BRK_RUNNING) {
        for (uint8_t i = s_brk_trail_count; i > 0U; i--) {
            uint8_t idx = (uint8_t)(i - 1U);
            uint8_t sz = (idx < 3U) ? 6U : 4U;
            brk_fill_field_rect((int)BRK_DRAW_X + s_brk_trail_x[idx] - sz / 2,
                                (int)BRK_DRAW_Y + s_brk_trail_y[idx] - sz / 2,
                                sz, sz, s_brk_trail_colors[idx]);
        }
    }

    /* Sub-pixel head: interpolate inside the current physics step so the
     * ball glides between pixel columns instead of snapping 1px at a time. */
    int sub_x = (s_breakout.vx * (int)s_breakout.step_accum * 16) /
                (int)BRK_STEP_MS;
    int sub_y = (s_breakout.vy * (int)s_breakout.step_accum * 16) /
                (int)BRK_STEP_MS;
    int off_x, rem_x, off_y, rem_y;
    brk_sub_split(sub_x, &off_x, &rem_x);
    brk_sub_split(sub_y, &off_y, &rem_y);

    int cx = (int)BRK_DRAW_X + s_breakout.ball_x + off_x - (int)BRK_BALL_R;
    int cy = (int)BRK_DRAW_Y + s_breakout.ball_y + off_y - (int)BRK_BALL_R;

    brk_fill_field_rect(cx - 1, cy - 1, (int)BRK_BALL_R * 2 + 2,
                        (int)BRK_BALL_R * 2 + 2, KG_BLACK);
    brk_fill_field_rect(cx, cy, (int)BRK_BALL_R * 2,
                        (int)BRK_BALL_R * 2, KG_WHITE);

    int edge_x = (s_breakout.vx > 0) ? cx + (int)BRK_BALL_R * 2 : cx - 1;
    int edge_y = (s_breakout.vy > 0) ? cy + (int)BRK_BALL_R * 2 : cy - 1;
    if (rem_x > 0) {
        brk_fill_field_rect(edge_x, cy, 1, (int)BRK_BALL_R * 2,
                            brk_aa_gray(rem_x));
    }
    if (rem_y > 0) {
        brk_fill_field_rect(cx, edge_y, (int)BRK_BALL_R * 2, 1,
                            brk_aa_gray(rem_y));
    }
    if (rem_x > 0 && rem_y > 0) {
        brk_fill_field_rect(edge_x, edge_y, 1, 1,
                            brk_aa_gray(rem_x < rem_y ? rem_x : rem_y));
    }
}

static void draw_breakout(void)
{
    sb_draw();
    ui_title("打砖块", KG_CYAN, KG_BLACK);

    kg_gfx_fill_rect((uint16_t)(BRK_DRAW_X - 2U), (uint16_t)(BRK_DRAW_Y - 2U),
                     (uint16_t)(BRK_FIELD_W + 4U), (uint16_t)(BRK_FIELD_H + 4U), KG_DKGRAY);
    kg_gfx_fill_rect(BRK_DRAW_X, BRK_DRAW_Y, BRK_FIELD_W, BRK_FIELD_H, KG_BLACK);
    brk_draw_score();
    brk_redraw_bricks_in(BRK_DRAW_X, BRK_DRAW_Y, BRK_FIELD_W, BRK_FIELD_H);

    kg_gfx_fill_rect((uint16_t)(BRK_DRAW_X + s_breakout.paddle_x),
                     (uint16_t)(BRK_DRAW_Y + BRK_PADDLE_Y),
                     BRK_PADDLE_W, BRK_PADDLE_H, KG_YELLOW);

    /* Full redraw paints the ball at its CURRENT (post-collision) position.
     * We MUST publish that ball's dirty box afterwards. Previously this code
     * set s_brk_ball_box_valid = false and never rebuilt it, so the next fast
     * frame saw "no old ball" and left this freshly painted ball frozen on
     * the panel -- a permanent extra "ball" at the impact point. That was the
     * real cause of the residual-ball bug across every earlier attempt. */
    s_brk_trail_count = 0U;
    brk_draw_ball_trail();
    brk_calc_ball_box(&s_brk_ball_bx, &s_brk_ball_by,
                      &s_brk_ball_bw, &s_brk_ball_bh);
    s_brk_ball_box_valid = true;
    s_brk_prev_paddle_x = s_breakout.paddle_x;

    if (s_breakout.state == BRK_READY) {
        ui_text_box_center(BRK_DRAW_X + 24U, BRK_DRAW_Y + 80U,
                           BRK_FIELD_W - 48U, "准备开始", KG_YELLOW, KG_BLACK);
    } else if (s_breakout.state == BRK_PAUSED) {
        ui_text_box_center(BRK_DRAW_X + 24U, BRK_DRAW_Y + 80U,
                           BRK_FIELD_W - 48U, "暂停", KG_YELLOW, KG_BLACK);
    } else if (s_breakout.state == BRK_OVER) {
        ui_text_box_center(BRK_DRAW_X + 24U, BRK_DRAW_Y + 80U,
                           BRK_FIELD_W - 48U, "游戏结束", KG_RED, KG_BLACK);
    }

    s_brk_last_score = s_breakout.score;
    s_brk_last_lives = s_breakout.lives;
    s_brk_last_level = s_breakout.level;
    s_brk_last_state = s_breakout.state;
    s_brk_last_event_seq = s_breakout.event_seq;
    s_brk_fast_valid = true;
    lcd_flush();
}

/* Per-frame path: only the moving ball/trail and paddle are redrawn/flushed. */
static void draw_breakout_fast(void)
{
    /* Only rare, whole-screen state changes take the full-redraw path.
     * Brick hits / score / bounces are handled locally below -- a full flush
     * on every hit cost ~25ms and was the source of the visible stutter. */
    if (!s_brk_fast_valid ||
        (s_breakout.state != BRK_RUNNING && s_breakout.state != BRK_READY) ||
        s_breakout.state != s_brk_last_state ||
        s_breakout.lives != s_brk_last_lives ||
        s_breakout.level != s_brk_last_level ||
        s_breakout.bricks_overflow) {
        draw_breakout();
        s_breakout.cleared_count  = 0U; /* full redraw already erased them */
        s_breakout.bricks_overflow = false;
        s_brk_last_score     = s_breakout.score;
        s_brk_last_event_seq = s_breakout.event_seq;
        return;
    }

    /* A bounce clears the trail. Erase of the old box + redraw of the new
     * box is flushed below, so no ghost ball can be left at the impact
     * point even without a full redraw. */
    if (s_brk_last_event_seq != s_breakout.event_seq) {
        s_brk_last_event_seq = s_breakout.event_seq;
        s_brk_trail_count = 0U;
        kg_sfx_play(KG_SFX_MOVE); /* brick/wall/paddle impact */
    }

    /* Destroyed bricks and the score strip are dirty rectangles that sit
     * outside the ball box. Collect them and flush each separately so a
     * brick hit never pays for a full-screen transfer. */
    typedef struct { uint16_t x, y, w, h; } brk_rect_t;
    brk_rect_t extra[BRK_MAX_BRICK_CLEAR + 1U];
    uint8_t extra_n = 0U;

    for (uint8_t i = 0U; i < s_breakout.cleared_count; i++) {
        uint8_t idx = s_breakout.bricks_cleared[i];
        uint8_t r = (uint8_t)(idx / BRK_BRICK_COLS);
        uint8_t c = (uint8_t)(idx % BRK_BRICK_COLS);
        brk_rect_t *rc = &extra[extra_n++];
        rc->x = (uint16_t)(BRK_DRAW_X + c * (BRK_BRICK_W + BRK_BRICK_GAP));
        rc->y = (uint16_t)(BRK_DRAW_Y + BRK_BRICK_TOP +
                           r * (BRK_BRICK_H + BRK_BRICK_VGAP));
        rc->w = BRK_BRICK_W;
        rc->h = BRK_BRICK_H;
        kg_gfx_fill_rect(rc->x, rc->y, rc->w, rc->h, KG_BLACK);
    }
    s_breakout.cleared_count = 0U;

    if (s_brk_last_score != s_breakout.score) {
        s_brk_last_score = s_breakout.score;
        brk_draw_score(); /* fills + redraws the strip itself */
        brk_rect_t *rc = &extra[extra_n++];
        rc->x = (uint16_t)(BRK_DRAW_X + 2U);
        rc->y = (uint16_t)(BRK_DRAW_Y + 2U);
        rc->w = (uint16_t)(BRK_FIELD_W - 4U);
        rc->h = (uint8_t)(kg_gfx_font_px() + 2U);
    }

    uint16_t old_x = s_brk_ball_bx, old_y = s_brk_ball_by;
    uint16_t old_w = s_brk_ball_bw, old_h = s_brk_ball_bh;
    bool had_ball_box = s_brk_ball_box_valid;

    /* Erase last ball/trail while preserving bricks behind it. */
    if (had_ball_box) {
        brk_restore_ball_bg(old_x, old_y, old_w, old_h);
    }

    /* Erase old + new paddle area (bottom band has no bricks). */
    int px = s_breakout.paddle_x;
    int prev_px = (s_brk_prev_paddle_x >= 0) ? s_brk_prev_paddle_x : px;
    int region_x = (px < prev_px) ? px : prev_px;
    int region_end = ((px > prev_px) ? px : prev_px) + (int)BRK_PADDLE_W;
    uint16_t pad_x = (uint16_t)(BRK_DRAW_X + region_x);
    uint16_t pad_w = (uint16_t)(region_end - region_x);
    uint16_t pad_y = (uint16_t)(BRK_DRAW_Y + BRK_PADDLE_Y - 1U);
    kg_gfx_fill_rect(pad_x, pad_y, pad_w, (uint8_t)(BRK_PADDLE_H + 2U), KG_BLACK);

    /* READY has no running ball trajectory, so never draw a trail there. */
    if (s_breakout.state == BRK_RUNNING) {
        brk_push_trail();
    }
    brk_calc_ball_box(&s_brk_ball_bx, &s_brk_ball_by,
                      &s_brk_ball_bw, &s_brk_ball_bh);

    kg_gfx_fill_rect((uint16_t)(BRK_DRAW_X + px),
                     (uint16_t)(BRK_DRAW_Y + BRK_PADDLE_Y),
                     BRK_PADDLE_W, BRK_PADDLE_H, KG_YELLOW);
    brk_draw_ball_trail();

    /* The panel must receive every pixel we just changed in the framebuffer.
     * erasing only in memory leaves the old ball/trail glowing on screen -- in
     * READY that reads as a trail behind the paddle-following ball. Flush the
     * union of the erased box and the new box. */
    uint16_t fx = s_brk_ball_bx, fy = s_brk_ball_by;
    uint16_t fw = s_brk_ball_bw, fh = s_brk_ball_bh;
    if (had_ball_box) {
        uint16_t x0 = (old_x < fx) ? old_x : fx;
        uint16_t y0 = (old_y < fy) ? old_y : fy;
        uint16_t x1 = old_x + old_w;
        uint16_t y1 = old_y + old_h;
        if ((uint16_t)(fx + fw) > x1) x1 = fx + fw;
        if ((uint16_t)(fy + fh) > y1) y1 = fy + fh;
        fx = x0;
        fy = y0;
        fw = (uint16_t)(x1 - x0);
        fh = (uint16_t)(y1 - y0);
    }
    lcd_flush_region_tiled(fx, fy, fw, fh);
    lcd_flush_region_tiled(pad_x, pad_y, pad_w, (uint8_t)(BRK_PADDLE_H + 2U));
    /* Brick erasures + score strip (the score strip is wider than 64px,
     * hence the tiled variant). */
    for (uint8_t i = 0U; i < extra_n; i++) {
        lcd_flush_region_tiled(extra[i].x, extra[i].y, extra[i].w, extra[i].h);
    }
    s_brk_ball_box_valid = true;
    s_brk_prev_paddle_x = px;
}

/* ------------------------------------------------------------ 2048 draw */
static uint16_t cell_color(uint32_t v)
{
    switch (v) {
    case 0:    return KG_DKGRAY;
    case 2:    return KG_RGB565(40, 40, 48);
    case 4:    return KG_RGB565(60, 60, 70);
    case 8:    return KG_ORANGE;
    case 16:   return KG_RGB565(220, 140, 40);
    case 32:   return KG_RED;
    case 64:   return KG_RGB565(220, 60, 40);
    case 128:  return KG_YELLOW;
    case 256:  return KG_RGB565(220, 200, 60);
    case 512:  return KG_GREEN;
    default:   return KG_PURPLE;
    }
}

static void draw_2048(void)
{
    sb_draw();
    ui_title("2048", KG_ORANGE, KG_BLACK);

    const uint16_t ox = 16;
    const uint16_t oy = SB_HEIGHT + 26;
    const uint16_t cs = 42;
    const uint16_t gap = 4;

    kg_gfx_fill_rect((uint16_t)(ox - 4), (uint16_t)(oy - 4),
                     (uint16_t)(G2048_SIZE * (cs + gap) + 4),
                     (uint16_t)(G2048_SIZE * (cs + gap) + 4), KG_DKGRAY);

    for (int r = 0; r < G2048_SIZE; r++) {
        for (int c = 0; c < G2048_SIZE; c++) {
            uint32_t v = s_2048.cells[r][c];
            uint16_t x = (uint16_t)(ox + c * (cs + gap));
            uint16_t y = (uint16_t)(oy + r * (cs + gap));
            kg_gfx_fill_rect(x, y, cs, cs, cell_color(v));
            if (v != 0) {
                char buf[12];
                snprintf(buf, sizeof(buf), "%lu", (unsigned long)v);
                uint8_t scale = (v >= 1000) ? 1 : 2;
                uint16_t tw = kg_text_width(buf, scale);
                kg_gfx_text((uint16_t)(x + (cs - tw) / 2), (uint16_t)(y + cs / 2 - 4),
                            buf, KG_WHITE, cell_color(v), scale);
            }
        }
    }

    uint16_t ix = (uint16_t)(ox + G2048_SIZE * (cs + gap) + 12);
    char buf[24];
    ui_text(ix, SB_HEIGHT + 34, "分数", KG_GRAY, KG_BLACK);
    snprintf(buf, sizeof(buf), "%lu", (unsigned long)s_2048.score);
    ui_text(ix, SB_HEIGHT + 52, buf, KG_WHITE, KG_BLACK);

    if (s_2048.over) {
        kg_gfx_fill_rect(24, 126, 168, 48, KG_BLACK);
        ui_text_box_center(24, 138, 168, "游戏结束", KG_RED, KG_BLACK);
    } else if (s_2048.won) {
        kg_gfx_fill_rect(64, 132, 100, 40, KG_BLACK);
        ui_text_box_center(64, 142, 100, "通关", KG_YELLOW, KG_BLACK);
    }
    lcd_flush();
}

/* ------------------------------------------------------------ billiards UI */
#define BIL_OX   20U
#define BIL_OY   (SB_HEIGHT + 36U)

/* Ball colours depend on the active rule set.  Snooker uses its traditional
 * 22-ball palette; Chinese 8-ball uses the printed-number palette (solids
 * 1..7, black 8, stripes 9..15). */
static uint16_t bil_ball_color(uint8_t color)
{
    if (s_billiards.rule == BIL_RULE_CHINESE8) {
        switch (color) {
        case 0U:  return KG_WHITE;                        /* cue     */
        case 1U:  return KG_YELLOW;                       /* 1       */
        case 2U:  return KG_BLUE;                         /* 2       */
        case 3U:  return KG_RED;                          /* 3       */
        case 4U:  return KG_PURPLE;                       /* 4       */
        case 5U:  return KG_ORANGE;                       /* 5       */
        case 6U:  return KG_GREEN;                        /* 6       */
        case 7U:  return KG_RGB565(0x78U, 0x10U, 0x10U);  /* 7 maroon */
        case 8U:  return KG_RGB565(0x28U, 0x28U, 0x28U);  /* 8 black  */
        case 9U:  return KG_YELLOW;                       /* 9  stripe */
        case 10U: return KG_BLUE;                         /* 10 stripe */
        case 11U: return KG_RED;                          /* 11 stripe */
        case 12U: return KG_PURPLE;                       /* 12 stripe */
        case 13U: return KG_ORANGE;                       /* 13 stripe */
        case 14U: return KG_GREEN;                        /* 14 stripe */
        case 15U: return KG_RGB565(0x78U, 0x10U, 0x10U);  /* 15 stripe */
        default:  return KG_GRAY;
        }
    }
    switch (color) {
    case 0U:  return KG_WHITE;                        /* cue            */
    case 1U:  return KG_RED;                          /* red            */
    case 2U:  return KG_YELLOW;                       /* yellow         */
    case 3U:  return KG_GREEN;                        /* green          */
    case 4U:  return KG_RGB565(0x78U, 0x3CU, 0x10U);  /* brown          */
    case 5U:  return KG_BLUE;                         /* blue           */
    case 6U:  return KG_RGB565(0xFFU, 0x98U, 0xB0U);  /* pink           */
    case 7U:  return KG_RGB565(0x28U, 0x28U, 0x28U);  /* black          */
    default:  return KG_GRAY;
    }
}

/* Round ball drawn row-by-row from a 9x9 circle mask (half-width per row).
 * A plain fill_rect looked like a square; this reads as a sphere.
 * flash=true renders the ball white for a moment so a hit is visible.
 * Trail sampling arrays live with the renderer below. */

static uint16_t bil_dim(uint16_t c, uint8_t num, uint8_t den)
{
    uint16_t r = (((c >> 11) & 0x1FU) * num) / den;
    uint16_t g = (((c >> 5) & 0x3FU) * num) / den;
    uint16_t b = ((c & 0x1FU) * num) / den;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

/* Per-ball dirty boxes: the breakout renderer keeps ONE small box around the
 * ball, restores it from the background, redraws, and flushes only the union
 * of the old and new boxes (~2KB).  The old billiards renderer instead unioned
 * every ball/trail/aim rect into a single bbox that usually covered the whole
 * 280x132 table (~74KB per frame), starving the display queue and making the
 * balls freeze between collisions.  Each ball now owns its own box. */
/* ---- Billiards render: full-table redraw each frame ----
 * The previous version kept a per-ball dirty-box state machine. Whenever a
 * state change (ROLLING -> TURN_END) skipped a redraw, the last trail was
 * never restored and stayed on the LCD forever -- the vertical ghost streaks
 * in the photo.  A full 280x132 table restore is a single PSRAM memcpy per
 * row (~0.1ms) and the whole table is just 12 SPI tiles; the serial log shows
 * rolling already ran at 90fps, so this stays smooth while making ghosting
 * logically impossible. */
#define BIL_TRAIL_N  2U
static int16_t s_bil_trail[BIL_BALL_COUNT][BIL_TRAIL_N][2];
static uint8_t s_bil_trail_len[BIL_BALL_COUNT];
static uint8_t s_bil_trail_head[BIL_BALL_COUNT];
static uint16_t s_bil_prev_power = 0U;
static bool    s_bil_bar_dirty = false;

/* Restore the whole table from the pre-rendered background. */
static void bil_restore_table(void)
{
    if (s_bil_bg_px == NULL || s_frame == NULL) return;
    for (int16_t row = 0; row < (int16_t)BIL_TABLE_H; row++) {
        const uint16_t *src = s_bil_bg_px +
            (uint32_t)(BIL_RAIL + row) * BIL_FB_W + BIL_RAIL;
        uint16_t *dst = (uint16_t *)s_frame->frame +
            (uint32_t)(BIL_OY + row) * SCREEN_W + BIL_OX;
        memcpy(dst, src, (size_t)BIL_TABLE_W * 2U);
    }
}

/* Clamped table draw on the live shadow framebuffer. */
static void bil_rect(int16_t tx, int16_t ty, int16_t w, int16_t h, uint16_t c)
{
    int16_t x0 = tx < 0 ? 0 : tx;
    int16_t y0 = ty < 0 ? 0 : ty;
    int32_t x1 = (int32_t)tx + w; if (x1 > BIL_TABLE_W) x1 = BIL_TABLE_W;
    int32_t y1 = (int32_t)ty + h; if (y1 > BIL_TABLE_H) y1 = BIL_TABLE_H;
    if (x0 >= x1 || y0 >= y1) return;
    kg_gfx_fill_rect((uint16_t)(BIL_OX + x0), (uint16_t)(BIL_OY + y0),
                     (uint16_t)(x1 - x0), (uint16_t)(y1 - y0), c);
}

/* Sub-pixel centre in 1/16 table px, interpolated within the physics step. */
static void bil_ball_visual16(const bil_ball_t *b, uint32_t accum,
                              int32_t *out_x, int32_t *out_y)
{
    int32_t x16 = ((int32_t)b->x << 4) + (int32_t)b->sub_x +
                  (int32_t)b->vx * (int32_t)accum / (int32_t)BIL_STEP_MS;
    int32_t y16 = ((int32_t)b->y << 4) + (int32_t)b->sub_y +
                  (int32_t)b->vy * (int32_t)accum / (int32_t)BIL_STEP_MS;
    if (x16 < (int32_t)BIL_BALL_R * 16) x16 = (int32_t)BIL_BALL_R * 16;
    if (y16 < (int32_t)BIL_BALL_R * 16) y16 = (int32_t)BIL_BALL_R * 16;
    if (x16 > (int32_t)(BIL_TABLE_W - BIL_BALL_R) * 16)
        x16 = (int32_t)(BIL_TABLE_W - BIL_BALL_R) * 16;
    if (y16 > (int32_t)(BIL_TABLE_H - BIL_BALL_R) * 16)
        y16 = (int32_t)(BIL_TABLE_H - BIL_BALL_R) * 16;
    *out_x = x16;
    *out_y = y16;
}

/* Draw a ball.  stripe=true renders a Chinese-8 "stripe": white body with a
 * coloured band across the middle, so 9-15 are instantly distinguishable
 * from the solid 1-7 that share the same hue.  Solids/snooker balls stay
 * fully filled. */
static void bil_draw_ball16(int32_t x16, int32_t y16, uint16_t c, bool stripe)
{
    static const uint8_t half[9] = {2U, 3U, 4U, 4U, 4U, 4U, 4U, 3U, 2U};
    int16_t tx = (int16_t)(x16 >> 4);
    int16_t ty = (int16_t)(y16 >> 4);
    for (uint8_t row = 0U; row < 9U; row++) {
        uint8_t hw = half[row];
        /* Rows 3..5 are the coloured band; the rest is the white body. */
        uint16_t row_c = (stripe && row >= 3U && row <= 5U) ? c :
                         (stripe ? KG_WHITE : c);
        bil_rect((int16_t)(tx - hw), (int16_t)(ty - 4 + (int16_t)row),
                 (int16_t)(hw * 2U + 1U), 1U, row_c);
    }
    /* Small highlight for a spherical look; keep it off the band centre so
     * the stripe remains legible. */
    bil_rect((int16_t)(tx - 2), (int16_t)(ty - 3), 2U, 1U, KG_WHITE);
}

static void bil_trail_push(void)
{
    bool rolling = (s_billiards.state == BIL_ROLLING);
    for (uint8_t i = 0U; i < BIL_BALL_COUNT; i++) {
        const bil_ball_t *b = &s_billiards.balls[i];
        if (!rolling || !b->active) {
            s_bil_trail_len[i] = 0U;
            continue;
        }
        s_bil_trail[i][s_bil_trail_head[i]][0] = b->x;
        s_bil_trail[i][s_bil_trail_head[i]][1] = b->y;
        s_bil_trail_head[i] = (uint8_t)((s_bil_trail_head[i] + 1U) % BIL_TRAIL_N);
        if (s_bil_trail_len[i] < BIL_TRAIL_N) s_bil_trail_len[i]++;
    }
}

static void bil_draw_balls(uint32_t accum)
{
    static const uint8_t tr_w[BIL_TRAIL_N] = {4U, 6U};
    static const uint8_t tr_num[BIL_TRAIL_N] = {3U, 7U};
    for (uint8_t i = 0U; i < BIL_BALL_COUNT; i++) {
        const bil_ball_t *b = &s_billiards.balls[i];
        if (!b->active) continue;
        if (s_billiards.state == BIL_ROLLING) {
            uint16_t base = bil_ball_color(b->color);
            for (uint8_t k = 0U; k < s_bil_trail_len[i]; k++) {
                uint8_t idx = (uint8_t)((s_bil_trail_head[i] + BIL_TRAIL_N -
                                         1U - k) % BIL_TRAIL_N);
                int16_t tx = s_bil_trail[i][idx][0];
                int16_t ty = s_bil_trail[i][idx][1];
                uint8_t tw = tr_w[k];
                bil_rect((int16_t)(tx - tw / 2U), (int16_t)(ty - tw / 2U),
                         tw, tw, bil_dim(base, tr_num[k], 10U));
            }
        }
        int32_t x16, y16;
        bil_ball_visual16(b, accum, &x16, &y16);
        /* Chinese 8-ball: 9..15 are stripes (white body + coloured band),
         * 1..7 solids and the black 8 stay fully filled.  Snooker never uses
         * stripes.  Ball colour stays stable on impact (no white flash). */
        bool stripe = (s_billiards.rule == BIL_RULE_CHINESE8 &&
                       b->color >= 9U && b->color <= 15U);
        bil_draw_ball16(x16, y16, bil_ball_color(b->color), stripe);
    }
}

/* Integer square root (Newton), used only while aiming to normalise the
 * predicted target-ball direction.  Cheap: it runs once per aim redraw. */
static int32_t bil_isqrt(int32_t v)
{
    if (v <= 0) return 0;
    int32_t x = v, y = (x + 1) >> 1;
    while (y < x) { x = y; y = (x + v / x) >> 1; }
    return x;
}

/* Dashed ray from (sx,sy) along the x1000 unit vector (dx,dy).  t is in
 * 1/16 px, so 96 == 6px between dashes and 16 == 1px of travel. */
static void bil_dashed_ray(int16_t sx, int16_t sy, int32_t dx, int32_t dy,
                           int32_t t0, int32_t t1, uint16_t c)
{
    for (int32_t t = t0; t <= t1; t += 96) {
        int16_t px = (int16_t)(sx + dx * t / 16000);
        int16_t py = (int16_t)(sy + dy * t / 16000);
        if (px < 0 || px >= (int16_t)BIL_TABLE_W ||
            py < 0 || py >= (int16_t)BIL_TABLE_H) break;
        bil_rect((int16_t)(px - 1), (int16_t)(py - 1), 3U, 3U, c);
    }
}

/* Aim guide with ray-cast contact + one-bounce prediction:
 *  - march the ray 1px at a time until it meets a ball or a cushion;
 *  - draw a solid yellow dashed main line only up to that contact;
 *  - draw a cyan prediction: for a ball hit, the target ball's departure
 *    direction (the normal through the ghost-ball centre); for a cushion,
 *    the mirrored rebound direction.  The guide never runs past a contact
 *    any more, and every knob detent visibly moves it. */
static void bil_draw_aim(void)
{
    if (s_billiards.state != BIL_READY && s_billiards.state != BIL_CHARGING) return;
    /* Only the player whose turn it is may see the aim guide.  While the
     * other side is aiming/charging (or the balls are rolling, which the
     * state check above already covers), the table is drawn clean -- no
     * yellow/cyan guide following the other device's angle. */
    if (s_bil_started && s_billiards.player_count > 1U && !bil_is_my_turn()) return;
    const bil_ball_t *cue = &s_billiards.balls[0];
    if (!cue->active) return;

    int32_t dx = bil_cos1000(s_billiards.angle_deg);
    int32_t dy = bil_sin1000(s_billiards.angle_deg);
    const int32_t min_d = (int32_t)(BIL_BALL_R * 2U);
    const int32_t min_d2 = min_d * min_d;

    int32_t hit_t = -1;
    int16_t hx = 0, hy = 0;
    int hit_ball = -1;
    for (int32_t t = (int32_t)(BIL_BALL_R + 1U) * 16; t <= 5200; t += 16) {
        int16_t px = (int16_t)(cue->x + dx * t / 16000);
        int16_t py = (int16_t)(cue->y + dy * t / 16000);
        if (px <= (int16_t)BIL_BALL_R ||
            px >= (int16_t)(BIL_TABLE_W - BIL_BALL_R) ||
            py <= (int16_t)BIL_BALL_R ||
            py >= (int16_t)(BIL_TABLE_H - BIL_BALL_R)) {
            hit_t = t; hx = px; hy = py; break;              /* cushion */
        }
        for (uint8_t i = 1U; i < BIL_BALL_COUNT; i++) {
            const bil_ball_t *b = &s_billiards.balls[i];
            if (!b->active) continue;
            int32_t ex = (int32_t)px - b->x;
            int32_t ey = (int32_t)py - b->y;
            if (ex * ex + ey * ey <= min_d2) {
                hit_t = t; hx = px; hy = py; hit_ball = (int)i; break;
            }
        }
        if (hit_t >= 0) break;
    }
    if (hit_t < 0) hit_t = 5200;

    /* Main yellow guide: cue ball -> first contact, never beyond it. */
    bil_dashed_ray(cue->x, cue->y, dx, dy,
                   (int32_t)(BIL_BALL_R + 2U) * 16, hit_t - 16, KG_YELLOW);

    /* Cyan prediction of where the shot goes after contact. */
    if (hit_ball >= 0) {
        const bil_ball_t *tb = &s_billiards.balls[hit_ball];
        /* Ghost-ball centre = contact point pushed back by one radius. */
        int32_t gx = (int32_t)hx - dx * (int32_t)BIL_BALL_R / 1000;
        int32_t gy = (int32_t)hy - dy * (int32_t)BIL_BALL_R / 1000;
        int32_t nx = (int32_t)tb->x - gx;
        int32_t ny = (int32_t)tb->y - gy;
        int32_t len = bil_isqrt(nx * nx + ny * ny);
        if (len > 0) {
            int32_t pdx = nx * 1000 / len;
            int32_t pdy = ny * 1000 / len;
            bil_dashed_ray(tb->x, tb->y, pdx, pdy, 16 * 7, 16 * 55, KG_CYAN);
        }
    } else {
        int32_t rdx = dx, rdy = dy;
        if (hx <= (int16_t)BIL_BALL_R ||
            hx >= (int16_t)(BIL_TABLE_W - BIL_BALL_R)) rdx = -rdx;
        if (hy <= (int16_t)BIL_BALL_R ||
            hy >= (int16_t)(BIL_TABLE_H - BIL_BALL_R)) rdy = -rdy;
        bil_dashed_ray(hx, hy, rdx, rdy, 16, 16 * 50, KG_CYAN);
    }
}

#define BIL_BAR_W     240U
#define BIL_BAR_H     5U
#define BIL_BAR_X     (BIL_OX - BIL_RAIL + 4U)
#define BIL_BAR_Y     (BIL_OY + BIL_TABLE_H + BIL_RAIL + 6U)
#define BIL_HINT_Y    (BIL_BAR_Y + BIL_BAR_H + 2U)  /* turn indicator row */

/* Turn indicator: multi-player only.  Shows whose seat is up and whether it
 * is ours, so a locked-out player understands why the knob does nothing. */
static uint8_t s_bil_prev_turn = 0xFFU;

static void bil_draw_turn_hint(void)
{
    if (!s_bil_started) return;

    /* Game over: show the result.  Snooker ends with a cleared table, 8-ball
     * with a winner seat (which can be the other player). */
    if (s_billiards.state == BIL_OVER) {
        char buf[32];
        if (s_billiards.rule == BIL_RULE_CHINESE8 &&
            s_billiards.winner != BIL_NO_PLAYER) {
            bool won = (s_billiards.winner == bil_local_seat());
            snprintf(buf, sizeof(buf), "P%u %s",
                     (unsigned)(s_billiards.winner + 1U),
                     won ? tr("获胜") : tr("获胜"));
        } else {
            snprintf(buf, sizeof(buf), "%s", tr("清台！"));
        }
        ui_text(BIL_BAR_X, BIL_HINT_Y, buf, KG_YELLOW, KG_BLACK);
        s_bil_prev_turn = 0xFEU; /* force a flush once */
        s_bil_bar_dirty = true;
        return;
    }

    if (s_billiards.player_count <= 1U) return;
    bool mine = (s_billiards.current_player == bil_local_seat());
    char buf[32];
    /* Chinese 8-ball: append my group so each player knows which balls are
     * legal (solids 1-7 / stripes 9-15); show "8" when only the 8 is left. */
    const char *grp = "";
    if (s_billiards.rule == BIL_RULE_CHINESE8) {
        uint8_t g = s_billiards.player_group[bil_local_seat()];
        if (g == BIL_GROUP_SOLID) {
            grp = bil_group_cleared(&s_billiards, g) ? " 8" : tr("全色");
        } else if (g == BIL_GROUP_STRIPE) {
            grp = bil_group_cleared(&s_billiards, g) ? " 8" : tr("花色");
        }
    }
    snprintf(buf, sizeof(buf), "P%u: %s %s",
             (unsigned)(s_billiards.current_player + 1U),
             mine ? tr("你的回合") : tr("等待对方"), grp);
    ui_text(BIL_BAR_X, BIL_HINT_Y, buf,
            mine ? KG_YELLOW : KG_GRAY, KG_BLACK);
    uint8_t key = (uint8_t)((s_billiards.current_player << 1) | (mine ? 1U : 0U));
    if (key != s_bil_prev_turn) {
        s_bil_prev_turn = key;
        s_bil_bar_dirty = true; /* force flush of the hint row */
    }
}

static void bil_draw_table(uint32_t accum)
{
    bil_restore_table();
    bil_draw_aim();
    bil_draw_balls(accum);
    bil_draw_turn_hint();

    /* Redraw the full bar whenever power changes, so the filled width has
     * no leftover pixels from the previous charge level. */
    if (s_bil_prev_power != s_billiards.power) {
        uint32_t fill = (uint32_t)BIL_BAR_W * s_billiards.power / BIL_POWER_MAX;
        kg_gfx_fill_rect(BIL_BAR_X, BIL_BAR_Y, BIL_BAR_W, BIL_BAR_H, KG_DKGRAY);
        if (fill > 0U) {
            kg_gfx_fill_rect(BIL_BAR_X, BIL_BAR_Y, (uint16_t)fill, BIL_BAR_H, KG_YELLOW);
        }
        s_bil_prev_power = s_billiards.power;
        s_bil_bar_dirty = true;
    }
}

/* Rule picker: shown for single player and for the host right before the
 * match starts.  The chosen value is broadcast in START so guests match. */
static void bil_draw_rule(void)
{
    ui_text_center(SB_HEIGHT + 34, tr("选择规则"), KG_WHITE, KG_BLACK, 0);
    ui_text_box_center(24, SB_HEIGHT + 76, 272, tr("斯诺克"),
                       s_bil_rule_sel == 0U ? KG_YELLOW : KG_GRAY, KG_BLACK);
    ui_text_box_center(24, SB_HEIGHT + 116, 272, tr("中式黑8"),
                       s_bil_rule_sel == 1U ? KG_YELLOW : KG_GRAY, KG_BLACK);
    ui_text_center(214, tr("开始游戏"), KG_CYAN, KG_BLACK, 0);
    lcd_flush();
}

static void bil_draw_mode(void)
{
    ui_text_center(SB_HEIGHT + 34, tr("请选择模式"), KG_WHITE, KG_BLACK, 0);
    if (s_bil_peer_left_note) {
        /* Timed feedback: the other player left the match. */
        ui_text_center(SB_HEIGHT + 54, tr("对方已退出游戏"),
                       KG_RED, KG_BLACK, 0);
    }
    ui_text_box_center(24, SB_HEIGHT + 68, 272, tr("单人游戏"),
                       s_bil_scan_sel == BIL_MENU_SINGLE ? KG_YELLOW : KG_GRAY, KG_BLACK);
    ui_text_box_center(24, SB_HEIGHT + 100, 272, tr("创建房间"),
                       s_bil_scan_sel == BIL_MENU_CREATE ? KG_YELLOW : KG_GRAY, KG_BLACK);
    ui_text_box_center(24, SB_HEIGHT + 132, 272, tr("加入游戏"),
                       s_bil_scan_sel == BIL_MENU_JOIN ? KG_YELLOW : KG_GRAY, KG_BLACK);
    lcd_flush();
}

static void bil_draw_scan(void)
{
    ui_text_center(SB_HEIGHT + 34, tr("扫描房间中…"), KG_YELLOW, KG_BLACK, 0);

    kg_mp_room_t rooms[KG_MP_MAX_ROOMS];
    uint8_t n = kg_mp_rooms(rooms, KG_MP_MAX_ROOMS);
    uint8_t shown = 0U;
    for (uint8_t i = 0U; i < n && shown < 4U; i++) {
        if (rooms[i].game_id != KG_MP_GAME_BILLIARD) continue; /* hide chess rooms */
        char buf[48];
        snprintf(buf, sizeof(buf), "%s  %uP", rooms[i].name,
                 (unsigned)rooms[i].players);
        ui_text_box_center(20, (uint16_t)(SB_HEIGHT + 66U + shown * 26U), 280,
                           buf, shown == s_bil_scan_sel ? KG_YELLOW : KG_GRAY, KG_BLACK);
        shown++;
    }
    if (shown == 0U) {
        ui_text_center(SB_HEIGHT + 80, tr("未发现房间"), KG_GRAY, KG_BLACK, 0);
    }
    ui_text_center(214, tr("加入房间"), KG_CYAN, KG_BLACK, 0);
    lcd_flush();
}

/* Shared lobby player list: one boxed row per player, row 0 is the host. */
static void bil_draw_player_list(uint16_t y, uint8_t count, uint16_t host_color)
{
    for (uint8_t i = 0U; i < count && i < KG_MP_MAX_PLAYERS; i++) {
        char buf[32];
        if (i == 0U) {
            snprintf(buf, sizeof(buf), "%s 1 (%s)", tr("玩家"), tr("主机"));
        } else {
            snprintf(buf, sizeof(buf), "%s %u", tr("玩家"), (unsigned)(i + 1U));
        }
        ui_text_box_center(40, (uint16_t)(y + i * 20U), 240, buf,
                           i == 0U ? host_color : KG_GRAY, KG_BLACK);
    }
}

static void bil_draw_host_wait(void)
{
    char buf[40];
    ui_text_center(SB_HEIGHT + 38, tr("房间已创建"), KG_GREEN, KG_BLACK, 0);
    snprintf(buf, sizeof(buf), "%s %u/%u", tr("玩家"),
             (unsigned)kg_mp_player_count(), (unsigned)KG_MP_MAX_PLAYERS);
    ui_text_center(SB_HEIGHT + 58, buf, KG_WHITE, KG_BLACK, 0);
    bil_draw_player_list((uint16_t)(SB_HEIGHT + 76U), kg_mp_player_count(), KG_YELLOW);
    ui_text_box_center(60, SB_HEIGHT + 188U, 200, tr("开始游戏"), KG_YELLOW, KG_BLACK);
    lcd_flush();
}

static void bil_draw_guest_wait(void)
{
    char buf[40];
    ui_text_center(SB_HEIGHT + 38, tr("已加入房间"), KG_GREEN, KG_BLACK, 0);
    ui_text_center(SB_HEIGHT + 58, tr("等待房主开始游戏…"), KG_YELLOW, KG_BLACK, 0);
    if (kg_mp_player_count() == 0U) {
        snprintf(buf, sizeof(buf), "%s…", tr("加入中"));
    } else {
        snprintf(buf, sizeof(buf), "%s %u", tr("玩家"), (unsigned)kg_mp_player_count());
    }
    ui_text_center(SB_HEIGHT + 76, buf, KG_WHITE, KG_BLACK, 0);
    bil_draw_player_list((uint16_t)(SB_HEIGHT + 94U), kg_mp_player_count(), KG_CYAN);
    lcd_flush();
}

/* PLAY keeps a snapshot of the last painted table so only the union of the
 * old/new ball boxes (plus the aim line and power bar) is pushed over SPI.
 * A full table flush costs ~65KB per frame and was the remaining stutter;
 * the ball-level dirty rects typically push under 10KB. */
/* ---- breakout-style partial rendering over a static background ----
 *
 * s_bil_bg holds a prerendered clean table (rails + felt + pockets), stored
 * in the display's byte order (is_swap) so bg -> s_frame memcpy is exact.
 * Every frame:
 *   1. restore the rects touched last frame (row memcpy from the bg fb)
 *   2. draw trails / aim line / balls through kg_gfx, clamped to the table
 *      so nothing can ever paint into the title strip (the field-photo bug)
 *   3. record the new touched rects and flush their union bbox through the
 *      small-tile channel (a few KB per frame -- the regime that keeps the
 *      breakout ball smooth) */


static void draw_billiards(void)
{
    if (s_bil_ui == BIL_UI_MODE) {
        sb_draw();
        ui_title("台球", KG_RGB565(18, 90, 52), KG_WHITE);
        bil_draw_mode();
        return; /* flushes itself */
    } else if (s_bil_ui == BIL_UI_RULE) {
        sb_draw();
        ui_title("台球", KG_RGB565(18, 90, 52), KG_WHITE);
        bil_draw_rule();
        return; /* flushes itself */
    } else if (s_bil_ui == BIL_UI_SCAN) {
        sb_draw();
        ui_title("台球", KG_RGB565(18, 90, 52), KG_WHITE);
        bil_draw_scan();
        return; /* flushes itself */
    } else if (s_bil_ui == BIL_UI_HOST_WAIT) {
        sb_draw();
        ui_title("台球", KG_RGB565(18, 90, 52), KG_WHITE);
        bil_draw_host_wait();
        return; /* flushes itself */
    } else if (s_bil_ui == BIL_UI_GUEST_WAIT) {
        sb_draw();
        ui_title("台球", KG_RGB565(18, 90, 52), KG_WHITE);
        bil_draw_guest_wait();
        return; /* flushes itself */
    }

    uint32_t accum = s_billiards.step_accum;

    /* One full frame on entry: status bar, title and the whole table. */
    if (s_bil_dirty_full || s_bil_bg_px == NULL) {
        sb_draw();
        ui_title("台球", KG_RGB565(18, 90, 52), KG_WHITE);
        if (s_bil_bg_px != NULL) {
            for (int16_t row = 0; row < (int16_t)(BIL_TABLE_H + BIL_RAIL * 2); row++) {
                const uint16_t *src = s_bil_bg_px + (uint32_t)row * BIL_FB_W;
                uint16_t *dst = (uint16_t *)s_frame->frame +
                    (uint32_t)(BIL_OY - BIL_RAIL + row) * SCREEN_W +
                    (BIL_OX - BIL_RAIL);
                memcpy(dst, src, (size_t)BIL_FB_W * 2U);
            }
        }
        s_bil_prev_power = s_billiards.power;
        s_bil_bar_dirty = false;
        bil_draw_aim();
        bil_draw_balls(accum);
        lcd_flush_region_tiled(0U, 0U, SCREEN_W, SCREEN_H);
        s_bil_dirty_full = false;
        bil_trail_push();
        return;
    }

    /* Every frame: restore the whole table from bg, redraw all dynamic
     * elements, then push the table as small tiles.  No per-ball box state
     * means no stale pixels can survive a skipped frame. */
    bil_draw_table(accum);
    lcd_flush_region_tiled(BIL_OX, BIL_OY, BIL_TABLE_W, BIL_TABLE_H);
    if (s_bil_bar_dirty) {
        /* Flush bar + turn-hint row together (both live below the table). */
        lcd_flush_region_tiled(BIL_BAR_X, BIL_BAR_Y, BIL_BAR_W,
                               (uint16_t)(BIL_HINT_Y + 18U - BIL_BAR_Y));
        s_bil_bar_dirty = false;
    }

    /* frame-interval telemetry: real measurements beat guesswork */
    {
        uint32_t now = tal_system_get_millisecond();
        uint32_t interval = now - s_bil_last_frame;
        s_bil_last_frame = now;
        if (interval > s_bil_frame_max) s_bil_frame_max = interval;
        s_bil_frame_sum += interval;
        s_bil_frame_cnt++;
        if (s_bil_frame_cnt >= 30U &&
            (uint32_t)(now - s_bil_frame_log_at) >= BIL_FRAME_LOG_MS) {
            PR_INFO("bil fps: avg %u ms (%u fps), max %u ms over %u frames",
                    (unsigned)(s_bil_frame_sum / s_bil_frame_cnt),
                    (unsigned)(s_bil_frame_sum / s_bil_frame_cnt
                                   ? 1000U / (s_bil_frame_sum / s_bil_frame_cnt)
                                   : 0U),
                    (unsigned)s_bil_frame_max, (unsigned)s_bil_frame_cnt);
            s_bil_frame_sum = 0U;
            s_bil_frame_max = 0U;
            s_bil_frame_cnt = 0U;
            s_bil_frame_log_at = now;
        }
    }

    bil_trail_push(); /* sample once per drawn frame */
}

/* ============================================================ board games */
/* Shared room flow + rendering for Gomoku and Xiangqi.  Both games reuse the
 * billiards UDP room module (kg_mp_*); the game kind is carried in START /
 * ROOM payloads so the two chess rooms never mix with billiards rooms. */

/* Board origins: centre each board horizontally on the 320px screen.
 * Gomoku grid = 15*10=150px -> x=(320-150)/2=85; Xiangqi = 8*17=136px ->
 * x=(320-136)/2=92.  The old constant 24/30 pinned both boards to the left. */
#define BD_BOARD_X   85U
#define BD_XQ_X      92U
/* Title bar occupies SB_HEIGHT..SB_HEIGHT+22.  The turn-info strip must sit
 * BELOW it (was SB_HEIGHT+6, overlapping and covering the title text). */
#define BD_INFO_Y    (SB_HEIGHT + 24U)
#define BD_BOARD_Y   (SB_HEIGHT + 44U)

/* Number of visible rooms for the active board game. */
static uint8_t bd_room_count(void)
{
    kg_mp_room_t rooms[KG_MP_MAX_ROOMS];
    uint8_t n = kg_mp_rooms(rooms, KG_MP_MAX_ROOMS);
    uint8_t want = s_bd_is_xiangqi ? KG_MP_GAME_XIANGQI : KG_MP_GAME_GOMOKU;
    uint8_t cnt = 0U;
    for (uint8_t i = 0U; i < n; i++) {
        if (rooms[i].game_id == want) cnt++;
    }
    return cnt;
}

/* Move the cursor of the active board. */
static void bd_cursor(int dx, int dy)
{
    /* In the guest's rotated xiangqi view a screen "left" is a logical
     * "right", so invert both axes before touching the logical cursor. */
    if (s_bd_is_xiangqi && bd_xq_flipped()) {
        dx = -dx; dy = -dy;
    }
    bool changed = s_bd_is_xiangqi ? xq_cursor(&s_xiangqi, dx, dy)
                                   : gmo_cursor(&s_gomoku, dx, dy);
    if (changed) s_dirty = true;
}

static uint8_t bd_local_seat(void)
{
    if (kg_mp_role() == KG_MP_IDLE) return 0U;
    if (kg_mp_is_host()) return 0U;
    uint8_t idx = kg_mp_local_index();
    if (idx >= 1U && idx < 3U) return idx;
    return 1U; /* 1v1 guest fallback */
}

static bool bd_is_my_turn(void)
{
    if (!s_bd_started || s_bd_vs_ai) return false;
    uint8_t turn = s_bd_is_xiangqi ? s_xiangqi.turn : s_gomoku.turn;
    uint8_t mine = s_bd_is_xiangqi
        ? (bd_local_seat() == 0U ? XQ_RED : XQ_BLACK)
        : (bd_local_seat() == 0U ? GMO_BLACK : GMO_WHITE);
    return turn == mine;
}

/* ---------- renders ---------- */
static void bd_draw_room_list(uint16_t y)
{
    kg_mp_room_t rooms[KG_MP_MAX_ROOMS];
    uint8_t n = kg_mp_rooms(rooms, KG_MP_MAX_ROOMS);
    uint8_t want = s_bd_is_xiangqi ? KG_MP_GAME_XIANGQI : KG_MP_GAME_GOMOKU;
    uint8_t shown = 0U;
    for (uint8_t i = 0U; i < n && shown < 4U; i++) {
        if (rooms[i].game_id != want) continue; /* hide other games' rooms */
        char buf[40];
        snprintf(buf, sizeof(buf), "%s %uP", rooms[i].name,
                 (unsigned)rooms[i].players);
        ui_text_box_center(20, (uint16_t)(y + shown * 24U), 280, buf,
                           shown == s_bd_sel ? KG_YELLOW : KG_GRAY, KG_BLACK);
        shown++;
    }
    if (shown == 0U) {
        ui_text_center(y + 20U, tr("未发现房间"), KG_GRAY, KG_BLACK, 0);
    }
}

static void bd_draw_mode(void)
{
    ui_text_center(SB_HEIGHT + 30, tr("选择模式"), KG_WHITE, KG_BLACK, 0);
    if (s_bd_peer_left_note) {
        ui_text_center(SB_HEIGHT + 50, tr("对方已退出游戏"), KG_RED, KG_BLACK, 0);
    }
    ui_text_box_center(24, SB_HEIGHT + 70, 272, tr("单人游戏(对战AI)"),
                       s_bd_sel == BD_MENU_SINGLE ? KG_YELLOW : KG_GRAY, KG_BLACK);
    ui_text_box_center(24, SB_HEIGHT + 104, 272, tr("创建房间"),
                       s_bd_sel == BD_MENU_CREATE ? KG_YELLOW : KG_GRAY, KG_BLACK);
    ui_text_box_center(24, SB_HEIGHT + 138, 272, tr("加入游戏"),
                       s_bd_sel == BD_MENU_JOIN ? KG_YELLOW : KG_GRAY, KG_BLACK);
    lcd_flush();
}

static void bd_draw_scan(void)
{
    ui_text_center(SB_HEIGHT + 30, tr("扫描房间中…"), KG_YELLOW, KG_BLACK, 0);
    bd_draw_room_list(SB_HEIGHT + 62U);
    ui_text_center(214, tr("加入房间"), KG_CYAN, KG_BLACK, 0);
    lcd_flush();
}

static void bd_draw_wait(bool host)
{
    char buf[40];
    ui_text_center(SB_HEIGHT + 32, host ? tr("房间已创建") : tr("已加入房间"),
                   KG_GREEN, KG_BLACK, 0);
    ui_text_center(SB_HEIGHT + 60, host ? tr("等待对手加入…") : tr("等待房主开始…"),
                   KG_YELLOW, KG_BLACK, 0);
    snprintf(buf, sizeof(buf), "%s %u", tr("玩家"), (unsigned)kg_mp_player_count());
    ui_text_center(SB_HEIGHT + 88, buf, KG_WHITE, KG_BLACK, 0);
    if (host) {
        ui_text_box_center(60, SB_HEIGHT + 150U, 200, tr("开始游戏"),
                           KG_YELLOW, KG_BLACK);
    }
    lcd_flush();
}

/* Draw a 9x9 round stone with a Chinese glyph in the middle. */
static void bd_draw_stone(uint16_t cx, uint16_t cy, uint16_t body,
                          const char *glyph, uint16_t txt)
{
    static const uint8_t half[9] = {2,3,4,4,4,4,4,3,2};
    for (uint8_t r = 0U; r < 9U; r++) {
        kg_gfx_fill_rect((uint16_t)(cx - half[r]), (uint16_t)(cy - 4U + r),
                         (uint16_t)(half[r] * 2U + 1U), 1U, body);
    }
    if (glyph != NULL && glyph[0] != '\0') {
        uint16_t tw = kg_text_width_global(glyph);
        kg_gfx_text_global((uint16_t)(cx - tw / 2U), (uint16_t)(cy - 6U),
                           glyph, txt, body);
    }
}

/* Board palette: light wood face + dark lines + a bright frame.  The old
 * version drew a dark-wood frame over a black (unfilled) face with dark-grey
 * lines -- nearly invisible on the 320x240 panel. */
#define BD_FRAME  KG_RGB565(0x9A, 0x6A, 0x38)
#define BD_FACE   KG_RGB565(0xE8, 0xC8, 0x92)
#define BD_LINE   KG_RGB565(0x4A, 0x30, 0x18)

static void bd_draw_gomoku(void)
{
    /* 15x15 grid, 10px pitch = 150px square. */
    const uint16_t cell = 10U;
    const uint16_t n = GMO_SIZE;
    kg_gfx_fill_rect(BD_BOARD_X - 4U, BD_BOARD_Y - 4U,
                     (uint16_t)(n * cell + 8U), (uint16_t)(n * cell + 8U),
                     BD_FRAME);
    kg_gfx_fill_rect(BD_BOARD_X, BD_BOARD_Y,
                     (uint16_t)(n * cell), (uint16_t)(n * cell), BD_FACE);
    for (uint8_t i = 0U; i < n; i++) {
        kg_gfx_fill_rect((uint16_t)(BD_BOARD_X + i * cell), BD_BOARD_Y,
                         1U, (uint16_t)(n * cell), BD_LINE);
        kg_gfx_fill_rect(BD_BOARD_X, (uint16_t)(BD_BOARD_Y + i * cell),
                         (uint16_t)(n * cell), 1U, BD_LINE);
    }
    /* stones */
    for (uint8_t y = 0U; y < n; y++) {
        for (uint8_t x = 0U; x < n; x++) {
            uint8_t p = s_gomoku.board[y][x];
            if (p == GMO_EMPTY) continue;
            uint16_t cx = (uint16_t)(BD_BOARD_X + x * cell + cell / 2U);
            uint16_t cy = (uint16_t)(BD_BOARD_Y + y * cell + cell / 2U);
            bd_draw_stone(cx, cy, (p == GMO_BLACK) ? KG_BLACK : KG_WHITE, NULL, 0);
        }
    }
    /* cursor crosshair */
    uint16_t ccx = (uint16_t)(BD_BOARD_X + s_gomoku.cursor_x * cell + cell / 2U);
    uint16_t ccy = (uint16_t)(BD_BOARD_Y + s_gomoku.cursor_y * cell + cell / 2U);
    kg_gfx_fill_rect((uint16_t)(ccx - 4U), (uint16_t)(ccy - 4U), 9U, 1U, KG_YELLOW);
    kg_gfx_fill_rect((uint16_t)(ccx - 4U), (uint16_t)(ccy + 4U), 9U, 1U, KG_YELLOW);
    kg_gfx_fill_rect((uint16_t)(ccx - 4U), (uint16_t)(ccy - 4U), 1U, 9U, KG_YELLOW);
    kg_gfx_fill_rect((uint16_t)(ccx + 4U), (uint16_t)(ccy - 4U), 1U, 9U, KG_YELLOW);
    lcd_flush();
}

/* First-person board view.  The logical board always has RED at the bottom
 * (row 9) and BLACK at the top (row 0).  The host (seat 0, RED) sees it as-is;
 * the guest (seat 1, BLACK) sees a 180-degree rotation so its own BLACK pieces
 * are at the bottom.  Only RENDERING/cursor display is flipped -- all move
 * payloads stay in logical coordinates so both devices agree on the board. */
static bool bd_xq_flipped(void)
{
    return (!s_bd_vs_ai) && s_bd_started && (bd_local_seat() == 1U);
}

static void bd_xq_view(uint8_t lx, uint8_t ly, uint8_t *vx, uint8_t *vy)
{
    if (bd_xq_flipped()) {
        *vx = (uint8_t)(XQ_COLS - 1U - lx);
        *vy = (uint8_t)(XQ_ROWS - 1U - ly);
    } else {
        *vx = lx; *vy = ly;
    }
}

/* Draw a diagonal between two board intersections (Bresenham, 1px).  Used for
 * the palace X-lines; works for any corner order so the guest's 180-degree
 * rotated view needs no special casing. */
static void xq_draw_diag(uint16_t x0, uint16_t y0, uint16_t cell,
                         uint8_t vx1, uint8_t vy1, uint8_t vx2, uint8_t vy2)
{
    int x1 = (int)(x0 + vx1 * cell), y1 = (int)(y0 + vy1 * cell);
    int x2 = (int)(x0 + vx2 * cell), y2 = (int)(y0 + vy2 * cell);
    int dx = (x2 > x1) ? (x2 - x1) : (x1 - x2);
    int dy = (y2 > y1) ? (y2 - y1) : (y1 - y2);
    int sx = (x1 < x2) ? 1 : -1, sy = (y1 < y2) ? 1 : -1;
    int err = dx - dy;
    while (true) {
        kg_gfx_fill_rect((uint16_t)x1, (uint16_t)y1, 1U, 1U, BD_LINE);
        if (x1 == x2 && y1 == y2) break;
        int e2 = 2 * err;
        if (e2 > -dy) { err -= dy; x1 += sx; }
        if (e2 <  dx) { err += dx; y1 += sy; }
    }
}

static void bd_draw_xiangqi(void)
{
    /* 9x10 intersections, 17px pitch = 136x153. */
    const uint16_t cell = 17U;
    const uint16_t x0 = BD_XQ_X, y0 = BD_BOARD_Y;
    kg_gfx_fill_rect(x0 - 4U, y0 - 4U, (uint16_t)(8U * cell + 8U),
                     (uint16_t)(9U * cell + 8U), BD_FRAME);
    kg_gfx_fill_rect(x0, y0, (uint16_t)(8U * cell), (uint16_t)(9U * cell), BD_FACE);
    /* vertical lines split by the river (columns 0 and 8 are full) */
    for (uint8_t c = 0U; c < XQ_COLS; c++) {
        uint16_t x = (uint16_t)(x0 + c * cell);
        if (c == 0U || c == XQ_COLS - 1U) {
            kg_gfx_fill_rect(x, y0, 1U, (uint16_t)(9U * cell), BD_LINE);
        } else {
            kg_gfx_fill_rect(x, y0, 1U, (uint16_t)(4U * cell), BD_LINE);
            kg_gfx_fill_rect(x, (uint16_t)(y0 + 5U * cell), 1U,
                             (uint16_t)(4U * cell), BD_LINE);
        }
    }
    for (uint8_t r = 0U; r < XQ_ROWS; r++) {
        kg_gfx_fill_rect(x0, (uint16_t)(y0 + r * cell),
                         (uint16_t)(8U * cell), 1U, BD_LINE);
    }
    /* Palace diagonals: the 3x3 palace is where the King/Advisor move.
     * Draw both X cross-lines in each palace so the "将帅/士" range is obvious.
     * Coordinates are mapped through bd_xq_view so the guest's rotated board
     * shows the palaces on the correct (first-person) side. */
    {
        static const uint8_t palace_col[2] = {3U, 5U};
        /* Only TWO palaces: black rows 0..2, red rows 7..9.  The previous
         * {0,2,7,9} drew four (two bogus, one off-board) -> extra cross-lines
         * on the black side. */
        static const uint8_t palace_row[2] = {0U, 7U};
        for (uint8_t p = 0U; p < 2U; p++) {
            uint8_t vx1, vy1, vx2, vy2;
            bd_xq_view(palace_col[0], palace_row[p], &vx1, &vy1);
            bd_xq_view(palace_col[1], (uint8_t)(palace_row[p] + 2U), &vx2, &vy2);
            xq_draw_diag(x0, y0, cell, vx1, vy1, vx2, vy2);
            bd_xq_view(palace_col[1], palace_row[p], &vx1, &vy1);
            bd_xq_view(palace_col[0], (uint8_t)(palace_row[p] + 2U), &vx2, &vy2);
            xq_draw_diag(x0, y0, cell, vx1, vy1, vx2, vy2);
        }
    }
    /* River label.  The label's opaque background erases the row-4/row-5
     * grid lines in the middle of the river, so redraw those two lines on the
     * left/right of the label (standard Xiangqi boards split them here). */
    ui_text_center((uint16_t)(y0 + 4U * cell + 1U), tr("楚河汉界"),
                   BD_LINE, BD_FACE, 0);
    {
        uint16_t tw = kg_text_width_global(tr("楚河汉界"));
        uint16_t tx1 = (uint16_t)((SCREEN_W - tw) / 2U);
        uint16_t tx2 = (uint16_t)(tx1 + tw);
        uint16_t board_right = (uint16_t)(x0 + 8U * cell);
        for (uint8_t r = 4U; r <= 5U; r++) {
            uint16_t ly = (uint16_t)(y0 + r * cell);
            if (tx1 > x0) kg_gfx_fill_rect(x0, ly, (uint16_t)(tx1 - x0), 1U, BD_LINE);
            if (tx2 < board_right)
                kg_gfx_fill_rect(tx2, ly, (uint16_t)(board_right - tx2), 1U, BD_LINE);
        }
    }
    /* pieces (logical -> view mapped for the guest's first-person view) */
    for (uint8_t y = 0U; y < XQ_ROWS; y++) {
        for (uint8_t x = 0U; x < XQ_COLS; x++) {
            uint8_t p = s_xiangqi.board[y][x];
            if (p == XQ_EMPTY) continue;
            uint8_t vx, vy;
            bd_xq_view(x, y, &vx, &vy);
            uint16_t cx = (uint16_t)(x0 + vx * cell);
            uint16_t cy = (uint16_t)(y0 + vy * cell);
            uint8_t color = XQ_COLOR(p);
            bool selected = (x == s_xiangqi.sel_x && y == s_xiangqi.sel_y);
            uint16_t body = (color == XQ_RED) ? KG_RED : KG_BLACK;
            uint16_t txt  = KG_WHITE;
            if (selected) { body = KG_YELLOW; txt = KG_BLACK; }
            bd_draw_stone(cx, cy, body, xq_piece_glyph(p), txt);
        }
    }
    /* cursor: internal cursor is a logical cell; map to the view position */
    uint8_t cvx, cvy;
    bd_xq_view(s_xiangqi.cursor_x, s_xiangqi.cursor_y, &cvx, &cvy);
    uint16_t ccx = (uint16_t)(x0 + cvx * cell);
    uint16_t ccy = (uint16_t)(y0 + cvy * cell);
    kg_gfx_fill_rect((uint16_t)(ccx - 6U), (uint16_t)(ccy - 6U), 13U, 1U, KG_CYAN);
    kg_gfx_fill_rect((uint16_t)(ccx - 6U), (uint16_t)(ccy + 6U), 13U, 1U, KG_CYAN);
    kg_gfx_fill_rect((uint16_t)(ccx - 6U), (uint16_t)(ccy - 6U), 1U, 13U, KG_CYAN);
    kg_gfx_fill_rect((uint16_t)(ccx + 6U), (uint16_t)(ccy - 6U), 1U, 13U, KG_CYAN);
    lcd_flush();
}

static void bd_draw_result(void)
{
    if (s_bd_is_xiangqi) bd_draw_xiangqi();
    else bd_draw_gomoku();
    char buf[32];
    uint8_t winner = s_bd_is_xiangqi ? s_xiangqi.winner : s_gomoku.winner;
    uint8_t me = s_bd_vs_ai ? (s_bd_is_xiangqi ? XQ_RED : GMO_BLACK)
                            : (bd_local_seat() == 0U
                               ? (s_bd_is_xiangqi ? XQ_RED : GMO_BLACK)
                               : (s_bd_is_xiangqi ? XQ_BLACK : GMO_WHITE));
    bool draw = s_bd_is_xiangqi
        ? (winner == XQ_EMPTY)
        : (winner == GMO_EMPTY || winner == GMO_DRAW);
    if (draw) {
        snprintf(buf, sizeof(buf), "%s", tr("和棋"));
    } else if (winner == me) {
        snprintf(buf, sizeof(buf), "%s", tr("你赢了"));
    } else {
        snprintf(buf, sizeof(buf), "%s", tr("你输了"));
    }
    kg_gfx_fill_rect(24, BD_INFO_Y, 272, 18U, KG_BLACK);
    ui_text_center(BD_INFO_Y, buf, KG_YELLOW, KG_BLACK, 0);
    lcd_flush();
}

static void draw_board(void)
{
    sb_draw();
    ui_title(s_bd_is_xiangqi ? "中国象棋" : "五子棋",
             KG_RGB565(18, 90, 52), KG_WHITE);

    if (s_bd_ui == BD_UI_MODE) { bd_draw_mode(); return; }
    if (s_bd_ui == BD_UI_SCAN) { bd_draw_scan(); return; }
    if (s_bd_ui == BD_UI_HOST_WAIT) { bd_draw_wait(true); return; }
    if (s_bd_ui == BD_UI_GUEST_WAIT) { bd_draw_wait(false); return; }
    if (s_bd_ui == BD_UI_RESULT) { bd_draw_result(); return; }

    /* PLAY: status line + board */
    char buf[40];
    uint8_t turn = s_bd_is_xiangqi ? s_xiangqi.turn : s_gomoku.turn;
    const char *who = s_bd_is_xiangqi
        ? (turn == XQ_RED ? tr("红方") : tr("黑方"))
        : (turn == GMO_BLACK ? tr("黑方") : tr("白方"));
    /* Single player: the human plays the FIRST colour (xiangqi RED / gomoku
     * BLACK) and the AI plays the second.  The old condition was inverted,
     * showing "电脑" on the human's own turn. */
    const char *mine = s_bd_vs_ai
        ? (turn == (s_bd_is_xiangqi ? XQ_RED : GMO_BLACK) ? tr("你") : tr("电脑"))
        : (bd_is_my_turn() ? tr("你的回合") : tr("等待对方"));
    snprintf(buf, sizeof(buf), "%s - %s", who, mine);
    uint16_t info_fg = KG_YELLOW;
    if (s_bd_is_xiangqi && s_bd_vs_ai && xq_in_check(&s_xiangqi, turn)) {
        /* Xiangqi check warning: make it obvious whose king is under attack.
         * Red=our king in check (danger), cyan=computer in check. */
        snprintf(buf, sizeof(buf), "!! %s !!",
                 (turn == XQ_RED) ? tr("将军！你将") : tr("将军！电脑"));
        info_fg = (turn == XQ_RED) ? KG_RED : KG_CYAN;
    }
    kg_gfx_fill_rect(24, BD_INFO_Y, 272, 18U, KG_BLACK);
    ui_text_center(BD_INFO_Y, buf, info_fg, KG_BLACK, 0);
    if (s_bd_is_xiangqi) bd_draw_xiangqi();
    else bd_draw_gomoku();
}

/* ---------- flow control ---------- */
static void bd_enter_mode(void)
{
    s_bd_ui = BD_UI_MODE;
    s_bd_sel = 0U;
    s_bd_hold_dx = s_bd_hold_dy = 0; /* no stale key repeat */
    s_bd_pending = false;
    s_bd_started = false;
    s_bd_peer_left_note = false;
    s_bd_dirty_full = true;
    s_bd_voice_suppressed = true;
    kg_mp_leave();
    kg_mp_set_game(s_bd_is_xiangqi ? KG_MP_GAME_XIANGQI : KG_MP_GAME_GOMOKU);
    s_dirty = true;
}

static void bd_start_game(bool vs_ai)
{
    s_bd_vs_ai = vs_ai;
    s_bd_started = true;
    s_bd_hold_dx = s_bd_hold_dy = 0;
    s_bd_pending = false;
    s_bd_ui = BD_UI_PLAY;
    s_bd_dirty_full = true;
    s_bd_turn_end_at = 0U;
    if (s_bd_is_xiangqi) xq_init(&s_xiangqi);
    else gmo_init(&s_gomoku);
    s_dirty = true;
}

static void bd_back_to_mode(void)
{
    kg_mp_leave();
    s_bd_ui = BD_UI_MODE;
    s_bd_sel = 0U;
    s_bd_started = false;
    s_bd_dirty_full = true;
    s_bd_voice_suppressed = true;
    s_dirty = true;
}

/* Apply a local move (from cursor / AI), updates AI turn + result state. */
static void bd_apply_local_move(uint8_t fx, uint8_t fy, uint8_t tx, uint8_t ty,
                                uint8_t color)
{
    bool captured = s_bd_is_xiangqi && (tx < XQ_COLS && ty < XQ_ROWS) &&
                    (s_xiangqi.board[ty][tx] != XQ_EMPTY);
    bool ok = s_bd_is_xiangqi
        ? xq_move(&s_xiangqi, fx, fy, tx, ty, color)
        : gmo_place(&s_gomoku, tx, ty, color);
    if (!ok) return;
    s_dirty = true;

    /* Sound: victory/defeat on game end, otherwise a move/capture tone. */
    uint8_t st = s_bd_is_xiangqi ? (uint8_t)s_xiangqi.state : (uint8_t)s_gomoku.state;
    uint8_t over = s_bd_is_xiangqi ? (uint8_t)XQ_CHECKMATE : (uint8_t)GMO_WIN;
    uint8_t draw = s_bd_is_xiangqi ? (uint8_t)XQ_DRAW_END : (uint8_t)GMO_DRAW_END;
    if (st == over || st == draw) {
        kg_sfx_play(KG_SFX_WIN); /* result tone; fine-grained win/lose below */
    } else if (s_bd_is_xiangqi) {
        kg_sfx_play(xq_in_check(&s_xiangqi, XQ_COLOR(color) == XQ_RED ? XQ_BLACK : XQ_RED)
                    ? KG_SFX_CHECK : (captured ? KG_SFX_CAPTURE : KG_SFX_MOVE));
    } else {
        kg_sfx_play(KG_SFX_MOVE);
    }

    if (st == over || st == draw) {
        s_bd_ui = BD_UI_RESULT;
        return;
    }
    /* Single-player: trigger the AI reply on the next tick. */
    if (s_bd_vs_ai) {
        s_bd_turn_end_at = 1U; /* pending flag */
    }
}

/* ---------- AI helpers (called from main loop) ---------- */
static void bd_ai_move(void)
{
    if (!s_bd_vs_ai || s_bd_ui != BD_UI_PLAY) return;
    if (s_bd_is_xiangqi) {
        uint8_t fx, fy, tx, ty;
        if (s_xiangqi.turn == XQ_BLACK &&
            xq_ai_pick(&s_xiangqi, XQ_BLACK, &fx, &fy, &tx, &ty)) {
            uint8_t color = s_xiangqi.turn;
            bd_apply_local_move(fx, fy, tx, ty, color);
        }
    } else {
        uint8_t x, y;
        if (s_gomoku.turn == GMO_WHITE &&
            gmo_ai_pick(&s_gomoku, GMO_WHITE, &x, &y)) {
            uint8_t color = s_gomoku.turn;
            bd_apply_local_move(x, y, x, y, color);
        }
    }
    s_bd_turn_end_at = 0U;
}

/* ---------- network helpers ---------- */
/* Send a rematch request/ack.  Payload [cmd, game_id, seat] is deliberately
 * short and uses a command byte that can never be a valid move coordinate. */
static void bd_send_rematch(bool ack)
{
    uint8_t p[3];
    p[0] = ack ? BD_REMATCH_ACK : BD_REMATCH_CMD;
    p[1] = s_bd_is_xiangqi ? KG_MP_GAME_XIANGQI : KG_MP_GAME_GOMOKU;
    p[2] = bd_local_seat();
    (void)kg_mp_send(KG_MP_EVT_INPUT, p, sizeof(p));
    s_bd_rematch_at = tal_system_get_millisecond();
}

/* Handle an incoming rematch command/ack.  Returns true if it was one. */
static bool bd_on_rematch(const kg_mp_msg_t *m)
{
    if (m->type != KG_MP_EVT_INPUT || m->payload_len < 3U) return false;
    if (m->payload[0] != BD_REMATCH_CMD && m->payload[0] != BD_REMATCH_ACK) return false;
    if (m->payload[1] != (s_bd_is_xiangqi ? KG_MP_GAME_XIANGQI : KG_MP_GAME_GOMOKU)) {
        return false; /* other game's rematch */
    }
    uint32_t now = tal_system_get_millisecond();
    /* Ignore self echo / stale duplicates. */
    if (m->payload[2] == bd_local_seat()) return true;
    if ((now - s_bd_rematch_at) < BD_REMATCH_DEBOUNCE_MS) return true;
    bool ack = (m->payload[0] == BD_REMATCH_ACK);
    /* Reply with ACK to a fresh request, then restart both sides. */
    if (!ack) bd_send_rematch(true);
    bd_start_game(false);
    return true;
}

static void bd_send_move(uint8_t fx, uint8_t fy, uint8_t tx, uint8_t ty,
                         uint8_t color)
{
    uint8_t buf[10];
    uint16_t n;
    if (s_bd_is_xiangqi) {
        n = xq_serialize_move(&s_xiangqi, fx, fy, tx, ty, color, buf, sizeof(buf));
    } else {
        n = gmo_serialize_move(&s_gomoku, tx, ty, color, buf, sizeof(buf));
    }
    if (n == 0U) return;

    if (kg_mp_is_host()) {
        /* HOST is the authority: its own move must be broadcast as STATE.
         * Sending it as INPUT was the desync root cause -- the host filters
         * out its own broadcast, so the guest never saw a host move.
         * Remember it so a dropped packet can be rebroadcast. */
        memcpy(s_bd_last_tx, buf, n);
        s_bd_last_tx_len = n;
        s_bd_last_tx_at = tal_system_get_millisecond();
        (void)kg_mp_send(KG_MP_EVT_STATE, buf, n);
        return;
    }

    /* Guest: send INPUT to the host WITHOUT moving locally.  The guest waits
     * for the host's authoritative STATE before applying the move, so its
     * board can never drift ahead of the host's.  The move sequence number
     * must be (local move_no + 1): we have not advanced locally, whereas the
     * serialize helper writes the current (unadvanced) move_no. */
    uint16_t next_mv = (uint16_t)((s_bd_is_xiangqi ? s_xiangqi.move_no
                                                   : s_gomoku.move_no) + 1U);
    uint8_t mv_lo = (uint8_t)(next_mv & 0xFFU);
    uint8_t mv_hi = (uint8_t)((next_mv >> 8) & 0xFFU);
    if (s_bd_is_xiangqi) {
        buf[5] = mv_lo; buf[6] = mv_hi;
    } else {
        buf[3] = mv_lo; buf[4] = mv_hi;
    }
    buf[n++] = bd_local_seat();
    buf[n++] = color; /* turn token = the moving colour */
    (void)kg_mp_send(KG_MP_EVT_INPUT, buf, n);
}

/* Host: validate a guest INPUT and apply the move authoritatively. */
static void bd_host_on_input(const kg_mp_msg_t *m)
{
    if (s_bd_ui != BD_UI_PLAY || s_bd_vs_ai) return;
    uint8_t need = s_bd_is_xiangqi ? 9U : 7U; /* move bytes + seat + token */
    if (m->payload_len < need) return;
    uint8_t seat = kg_mp_index_of_id(m->id);
    uint8_t cur = s_bd_is_xiangqi ? s_xiangqi.turn : s_gomoku.turn;
    /* Validate the sender is the guest seat and that it matches the side
     * whose turn it is.  Be tolerant of the MAC->seat lookup returning 0xFF
     * (a lost/duplicated ACCEPT) by falling back to the seat in the payload:
     * the authoritative rule engine (xq_move/gmo_place) still rejects any
     * illegal move, and the move_no check rejects out-of-order packets.
     * The old hard `seat != 1` check silently dropped every guest move when
     * the host's player table had the guest at a different index. */
    uint8_t claimed_seat = m->payload[need - 2U];
    bool seat_ok = (seat == claimed_seat) || (seat == 0xFFU && claimed_seat != 0U);
    uint8_t expect_color = (claimed_seat == 0U)
        ? (s_bd_is_xiangqi ? XQ_RED : GMO_BLACK)
        : (s_bd_is_xiangqi ? XQ_BLACK : GMO_WHITE);
    if (!seat_ok || m->payload[need - 1U] != cur || cur != expect_color) {
        /* Reject: rebroadcast our last authoritative state so the guest's
         * optimistic move is rolled back instead of leaving the boards split. */
        if (s_bd_last_tx_len > 0U) {
            (void)kg_mp_send(KG_MP_EVT_STATE, s_bd_last_tx, s_bd_last_tx_len);
        }
        return;
    }
    bool applied = s_bd_is_xiangqi
        ? xq_deserialize_move(&s_xiangqi, m->payload, need - 2U)
        : gmo_deserialize_move(&s_gomoku, m->payload, need - 2U);
    if (!applied) return;
    s_dirty = true;
    uint8_t state = s_bd_is_xiangqi ? (uint8_t)s_xiangqi.state : (uint8_t)s_gomoku.state;
    uint8_t over = s_bd_is_xiangqi ? (uint8_t)XQ_CHECKMATE : (uint8_t)GMO_WIN;
    uint8_t draw = s_bd_is_xiangqi ? (uint8_t)XQ_DRAW_END : (uint8_t)GMO_DRAW_END;
    if (state == over || state == draw) {
        /* Broadcast the game-ending move too, so the guest sees the result
         * instead of staying stuck waiting for a confirmation. */
        uint8_t fin[8];
        uint16_t fn = s_bd_is_xiangqi
            ? xq_serialize_move(&s_xiangqi, m->payload[0], m->payload[1],
                                m->payload[2], m->payload[3], cur, fin, sizeof(fin))
            : gmo_serialize_move(&s_gomoku, m->payload[0], m->payload[1],
                                 cur, fin, sizeof(fin));
        memcpy(s_bd_last_tx, fin, fn);
        s_bd_last_tx_len = fn;
        s_bd_last_tx_at = tal_system_get_millisecond();
        (void)kg_mp_send(KG_MP_EVT_STATE, fin, fn);
        s_bd_ui = BD_UI_RESULT;
        return;
    }
    /* Re-broadcast the authoritative move to the guest, and CRITICALLY record
     * it as the new last_tx.  The old code left s_bd_last_tx pointing at the
     * host's PREVIOUS move, so the 150ms heartbeat kept replaying a stale
     * snapshot: the guest rejected it, the host re-sent it again, and the
     * guest stayed stuck waiting for a confirmation that never came --
     * "the other side can no longer move". */
    uint8_t out[8];
    uint16_t on = s_bd_is_xiangqi
        ? xq_serialize_move(&s_xiangqi, m->payload[0], m->payload[1],
                            m->payload[2], m->payload[3], cur, out, sizeof(out))
        : gmo_serialize_move(&s_gomoku, m->payload[0], m->payload[1],
                             cur, out, sizeof(out));
    memcpy(s_bd_last_tx, out, on);
    s_bd_last_tx_len = on;
    s_bd_last_tx_at = tal_system_get_millisecond();
    (void)kg_mp_send(KG_MP_EVT_STATE, out, on);
}

static void bd_on_activate(void)
{
    if (!s_bd_started || s_bd_ui != BD_UI_PLAY) return;
    /* Guest waiting for the host's confirmation: ignore all taps so a second
     * INPUT with a duplicate move_no cannot be fired. */
    if (s_bd_pending) return;
    if (!s_bd_vs_ai && !bd_is_my_turn()) return;

    uint8_t my_color = s_bd_is_xiangqi
        ? (bd_local_seat() == 0U ? XQ_RED : XQ_BLACK)
        : (bd_local_seat() == 0U ? GMO_BLACK : GMO_WHITE);
    if (s_bd_vs_ai) {
        my_color = s_bd_is_xiangqi ? XQ_RED : GMO_BLACK; /* human plays first */
    }
    uint8_t cur = s_bd_is_xiangqi ? s_xiangqi.turn : s_gomoku.turn;
    if (cur != my_color) return;

    /* In a LAN game the GUEST does not move locally: it only sends INPUT and
     * waits for the host's authoritative STATE.  This keeps the guest's board
     * an exact copy of the host's and removes the optimistic-move rollback
     * problem that caused the two screens to diverge. */
    bool guest_net = (!s_bd_vs_ai) && (!kg_mp_is_host());

    if (s_bd_is_xiangqi) {
        uint8_t fx = s_xiangqi.cursor_x, fy = s_xiangqi.cursor_y;
        uint8_t ox = s_xiangqi.sel_x, oy = s_xiangqi.sel_y;
        if (guest_net) {
            if (ox == XQ_NONE) {
                /* First tap selects our own piece, just like single player. */
                uint8_t p = s_xiangqi.board[fy][fx];
                if (XQ_COLOR(p) != my_color || p == XQ_EMPTY) return;
                s_xiangqi.sel_x = fx; s_xiangqi.sel_y = fy;
                s_dirty = true;
                return;
            }
            if (ox == fx && oy == fy) { /* tap same cell -> deselect */
                s_xiangqi.sel_x = XQ_NONE; s_xiangqi.sel_y = XQ_NONE;
                s_dirty = true;
                return;
            }
            uint8_t p = s_xiangqi.board[fy][fx];
            if (XQ_COLOR(p) == my_color && p != XQ_EMPTY) { /* switch selection */
                s_xiangqi.sel_x = fx; s_xiangqi.sel_y = fy;
                s_dirty = true;
                return;
            }
            /* Legal target: send the move, do NOT apply locally. */
            if (!xq_move_legal(&s_xiangqi, ox, oy, fx, fy, my_color)) return;
            s_xiangqi.sel_x = XQ_NONE; s_xiangqi.sel_y = XQ_NONE;
            s_dirty = true;
            bd_send_move(ox, oy, fx, fy, my_color);
            s_bd_pending = true;
            s_bd_pending_at = tal_system_get_millisecond();
            return;
        }
        /* Host / single player: xq_activate() performs the move itself. */
        if (!xq_activate(&s_xiangqi)) return;
        s_dirty = true;
        bool moved = (ox != XQ_NONE && s_xiangqi.sel_x == XQ_NONE &&
                      (ox != fx || oy != fy));
        if (moved) {
            uint8_t state = (uint8_t)s_xiangqi.state;
            uint8_t over = (uint8_t)XQ_CHECKMATE;
            uint8_t draw = (uint8_t)XQ_DRAW_END;
            if (state == over || state == draw) {
                /* Even a game-ending move must be broadcast, otherwise the
                 * guest never sees the result and stays stuck in PLAY. */
                if (!s_bd_vs_ai && kg_mp_is_host()) {
                    bd_send_move(ox, oy, fx, fy, my_color);
                }
                s_bd_ui = BD_UI_RESULT;
            } else if (s_bd_vs_ai) {
                s_bd_turn_end_at = 1U;
            } else {
                bd_send_move(ox, oy, fx, fy, my_color); /* host -> STATE */
            }
        }
    } else {
        uint8_t x = s_gomoku.cursor_x, y = s_gomoku.cursor_y;
        if (!gmo_can_place(&s_gomoku, x, y)) return;
        if (guest_net) {
            bd_send_move(x, y, x, y, my_color); /* send only, host applies */
            s_bd_pending = true;
            s_bd_pending_at = tal_system_get_millisecond();
            return;
        }
        bd_apply_local_move(x, y, x, y, my_color);
        if (!s_bd_vs_ai) bd_send_move(x, y, x, y, my_color); /* host -> STATE */
    }
}

/* RESULT page: a knob tap starts a fresh game.  Single player restarts right
 * away; a LAN game asks the peer to rematch (stays in the same room). */
static void bd_result_activate(void)
{
    if (s_bd_ui != BD_UI_RESULT) return;
    if (s_bd_vs_ai) {
        bd_start_game(true);
        return;
    }
    if (kg_mp_role() == KG_MP_IDLE) {
        bd_start_game(false);
        return;
    }
    uint32_t now = tal_system_get_millisecond();
    if ((now - s_bd_rematch_at) < BD_REMATCH_DEBOUNCE_MS) return;
    bd_send_rematch(false);
    bd_start_game(false);   /* restart locally; peer does the same on our request */
}

/* ------------------------------------------------------- settings storage */
static uint8_t kv_read_u8(const char *key, uint8_t def)
{
    uint8_t *p = NULL;
    size_t len = 0;
    if (tal_kv_get(key, &p, &len) == OPRT_OK && p != NULL && len >= 1U) {
        return p[0];
    }
    return def;
}

static void kv_write_u8(const char *key, uint8_t v)
{
    tal_kv_set(key, &v, 1U);
}

static void settings_load(void)
{
    int vol = kg_voice_get_volume();
    s_setting_vol = (vol > 0) ? vol : 70;
    s_led_on       = kv_read_u8("kg_led_on", 1U) ? 1 : 0;
    s_led_bright   = kv_read_u8("kg_led_bright", 50U);
    if (s_led_bright > 100) {
        s_led_bright = 100;
    }
    s_screen_bright = kv_read_u8("kg_screen_bright", 100U);
    if (s_screen_bright < 10) {
        s_screen_bright = 10;
    } else if (s_screen_bright > 100) {
        s_screen_bright = 100;
    }
    lcd_set_brightness(s_screen_bright);
    s_ui_font_px = (kv_read_u8("kg_font", 12U) >= 16U) ? 16 : 12;
    kg_gfx_set_font_px((uint8_t)s_ui_font_px); /* apply to global UI text */
    s_asr_only   = kv_read_u8("kg_asr", 0U) ? true : false;
    kg_voice_set_asr_only(s_asr_only);
    s_lang_en    = kv_read_u8("kg_lang", 0U) ? true : false;
}

static void settings_preview_reset(void)
{
    s_setting_sel        = SET_ITEM_VOLUME;
    s_setting_editing    = false;
    s_setting_dirty      = false;
    s_setting_vol        = kg_voice_get_volume() > 0 ? kg_voice_get_volume() : 70;
    s_setting_led_on     = s_led_on;
    s_setting_led_bright = s_led_bright;
    s_setting_screen_bright = s_screen_bright;
    s_setting_font_px    = s_ui_font_px;
    s_setting_asr_only   = s_asr_only;
    s_setting_lang_en    = s_lang_en;
    s_setting_sfx        = kg_sfx_enabled();
}

static void settings_cancel_edit(void)
{
    s_setting_editing    = false;
    s_setting_dirty      = false;
    s_setting_vol        = kg_voice_get_volume() > 0 ? kg_voice_get_volume() : 70;
    s_setting_led_on     = s_led_on;
    s_setting_led_bright = s_led_bright;
    s_setting_font_px    = s_ui_font_px;
    s_setting_asr_only   = s_asr_only;
    /* Language preview changed s_lang_en directly; restore the committed
     * value from KV so cancelling really reverts the whole UI to Chinese. */
    s_lang_en            = kv_read_u8("kg_lang", 0U) ? true : false;
    s_setting_lang_en    = s_lang_en;
    s_setting_sfx        = kg_sfx_enabled(); /* SFX switch applies immediately */
    lcd_set_brightness(s_screen_bright); /* undo a live brightness preview */
    kg_gfx_set_font_px((uint8_t)s_ui_font_px); /* undo a live font preview */
    s_dirty              = true;
}

static void settings_commit(void)
{
    if (s_setting_vol != kg_voice_get_volume()) {
        kg_voice_set_volume(s_setting_vol);
    }
    s_led_on       = s_setting_led_on;
    s_led_bright   = s_setting_led_bright;
    s_screen_bright = s_setting_screen_bright;
    s_ui_font_px   = s_setting_font_px;
    kg_gfx_set_font_px((uint8_t)s_ui_font_px);
    s_asr_only     = s_setting_asr_only;
    s_lang_en      = s_setting_lang_en;
    lcd_set_brightness(s_screen_bright);
    kv_write_u8("kg_led_on", (uint8_t)(s_led_on ? 1 : 0));
    kv_write_u8("kg_led_bright", (uint8_t)s_led_bright);
    kv_write_u8("kg_screen_bright", (uint8_t)s_screen_bright);
    kv_write_u8("kg_font", (uint8_t)s_ui_font_px);
    kv_write_u8("kg_asr", (uint8_t)(s_asr_only ? 1 : 0));
    kv_write_u8("kg_lang", (uint8_t)(s_lang_en ? 1 : 0));
    kg_sfx_set_enabled(s_setting_sfx);
    kg_voice_set_asr_only(s_asr_only);
    s_setting_editing = false;
    s_setting_dirty   = false;
    s_dirty           = true;
}

/* Physical Up/Down move the highlighted row; Left/Right change its value.
 * Any value change enters preview mode so K1 can commit it. */
static void settings_move_sel(int dir)
{
    s_setting_sel = (s_setting_sel + dir + SET_ITEM_COUNT) % SET_ITEM_COUNT;
    s_dirty = true;
}

static void settings_adjust(int dir)
{
    switch (s_setting_sel) {
    case SET_ITEM_VOLUME:
        s_setting_vol += dir * (int)VOL_STEP;
        if (s_setting_vol < 0)   s_setting_vol = 0;
        if (s_setting_vol > 100) s_setting_vol = 100;
        break;
    case SET_ITEM_LED_POWER:
        s_setting_led_on = s_setting_led_on ? 0 : 1;
        break;
    case SET_ITEM_LED_BRIGHT:
        s_setting_led_bright += dir * 10;
        if (s_setting_led_bright < 0)   s_setting_led_bright = 0;
        if (s_setting_led_bright > 100) s_setting_led_bright = 100;
        break;
    case SET_ITEM_SCREEN_BRIGHT:
        s_setting_screen_bright += dir * 10;
        if (s_setting_screen_bright < 10)  s_setting_screen_bright = 10;
        if (s_setting_screen_bright > 100) s_setting_screen_bright = 100;
        break;
    case SET_ITEM_FONT:
        s_setting_font_px = (s_setting_font_px == 12) ? 16 : 12;
        break;
    case SET_ITEM_VOICE_MODE:
        s_setting_asr_only = !s_setting_asr_only;
        break;
    case SET_ITEM_LANGUAGE:
        s_setting_lang_en = !s_setting_lang_en;
        break;
    case SET_ITEM_SFX:
        s_setting_sfx = !s_setting_sfx;
        kg_sfx_set_enabled(s_setting_sfx); /* live apply */
        if (s_setting_sfx) kg_sfx_play(KG_SFX_CLICK);
        break;
    default:
        return;
    }

    /* Live preview: LED, font and language are already global; backlight
     * needs a push. */
    s_led_on       = s_setting_led_on;
    s_led_bright   = s_setting_led_bright;
    s_ui_font_px   = s_setting_font_px;
    s_lang_en      = s_setting_lang_en; /* language switches immediately */
    kg_gfx_set_font_px((uint8_t)s_ui_font_px); /* live preview for all UI text */
    lcd_set_brightness(s_setting_screen_bright);
    s_setting_editing = true;
    s_setting_dirty   = true;
    s_dirty           = true;
}

/* ------------------------------------------------------------ turn ownership */
/* Local seat index: single player and host are always seat 0; a guest takes
 * the seat the host assigned in the ACCEPT message. */
static uint8_t bil_local_seat(void)
{
    if (kg_mp_role() == KG_MP_IDLE) return 0U;      /* single player */
    if (kg_mp_is_host()) return 0U;                 /* host is seat 0 */
    /* A guest's seat comes from the host's ACCEPT.  That is a single UDP
     * broadcast though, and one lost packet used to leave local_index at its
     * default 0 -- so on the guest's turn (current_player=1) the turn gate
     * saw 0 != 1 and swallowed every long-press.  For the normal 1-host +
     * 1-guest game the guest is ALWAYS seat 1, so fall back to that whenever
     * the assigned index is missing/out of range.  Multi-guest rooms still
     * use the assigned index when it is valid. */
    uint8_t idx = kg_mp_local_index();
    uint8_t count = s_billiards.player_count;
    if (count <= 2U) return 1U;                     /* 1v1: guest is seat 1 */
    if (idx < count && idx != 0U) return idx;       /* valid assigned seat */
    return 1U;
}

/* True only when THIS device is allowed to aim/charge/shoot right now.
 * The authoritative turn counter lives on the host and arrives in every
 * STATE snapshot; both devices therefore agree on whose turn it is.  In
 * single-player mode there is one seat, so it is always our turn. */
static bool bil_is_my_turn(void)
{
    if (!s_bil_started || s_bil_ui != BIL_UI_PLAY) return false;
    if (s_billiards.state != BIL_READY && s_billiards.state != BIL_CHARGING) {
        return false;
    }
    if (s_billiards.player_count <= 1U) return true;
    return s_billiards.current_player == bil_local_seat();
}

/* ------------------------------------------------------------ billiards modes */
/* Enter the rule picker.  s_bil_rule_for_host tells confirm() whether we are
 * starting a single-player game or a hosted LAN match. */
static void bil_enter_rule(bool for_host)
{
    s_bil_rule_for_host = for_host;
    s_bil_rule_sel = (uint8_t)s_bil_rule_ctx; /* remember last choice */
    s_bil_ui = BIL_UI_RULE;
    s_dirty = true;
}

/* Confirm the highlighted rule and actually launch the match. */
static void bil_rule_confirm(void)
{
    s_bil_rule_ctx = (s_bil_rule_sel == 1U) ? BIL_RULE_CHINESE8 : BIL_RULE_SNOOKER;
    if (s_bil_rule_for_host) {
        /* Host: tell every guest which rule we picked, then start locally. */
        kg_mp_host_begin_game((uint8_t)s_bil_rule_ctx);
        bil_start_from_host(s_bil_rule_ctx);
    } else {
        /* Single player: no UDP socket, no scan, no broadcast. */
        kg_mp_leave();
        bil_init(&s_billiards, 1U, s_bil_rule_ctx);
        s_bil_ui = BIL_UI_PLAY;
        s_bil_started = true;
        s_bil_turn_end_at = 0U;
        s_bil_dirty_full = true;
        s_dirty = true;
    }
}

/* Single player now goes through the rule picker. */
static void bil_enter_single(void)
{
    bil_enter_rule(false);
}

/* Create a room: start UDP host broadcast; other devices can scan & join. */
static void bil_enter_create(void)
{
    kg_mp_scan_stop();
    kg_mp_set_game(KG_MP_GAME_BILLIARD);
    kg_mp_host_start();
    s_bil_ui = BIL_UI_HOST_WAIT;
    s_bil_started = false;
    s_bil_scan_sel = 0U;
    s_dirty = true;
}

/* Join a room: scan the LAN for hosts, show the room list. */
static void bil_enter_join(void)
{
    kg_mp_host_stop();
    kg_mp_set_game(KG_MP_GAME_BILLIARD);
    kg_mp_scan_start();
    s_bil_ui = BIL_UI_SCAN;
    s_bil_scan_sel = 0U;
    s_dirty = true;
}

/* Host pressed start, or a guest received START: enter the table with the
 * chosen rule set (guests read it from the START payload). */
static void bil_start_from_host(bil_rule_t rule)
{
    s_bil_rule_ctx = (rule == BIL_RULE_CHINESE8) ? BIL_RULE_CHINESE8 : BIL_RULE_SNOOKER;
    bil_init(&s_billiards, kg_mp_player_count(), s_bil_rule_ctx);
    s_bil_guest_fired = false;
    s_bil_ui = BIL_UI_PLAY;
    s_bil_started = true;
    s_bil_turn_end_at = 0U;
    s_bil_dirty_full = true;
    s_dirty = true;
}

/* Fire the cue ball with the currently charged power.
 *
 * Multiplayer rule: only the player whose seat == current_player may shoot.
 *  - single player : shoot locally, nothing to sync.
 *  - host          : shoot locally (we ARE the authority), then broadcast.
 *  - guest         : shoot LOCALLY for instant on-screen feedback (otherwise
 *                    the release feels dead while waiting for a round trip),
 *                    and send aim+power to the host.  The host re-shoots from
 *                    the same numbers and its frequent STATE snapshots become
 *                    the single source of truth, so both screens converge.
 *
 * The turn gate is enforced by callers via bil_is_my_turn(); the host also
 * re-checks the sender's seat on INPUT so a stale/extra tap cannot fire. */
static void bil_fire_current(void)
{
    kg_mp_role_t role = kg_mp_role();
    if (role == KG_MP_IDLE) {
        if (bil_shoot(&s_billiards)) kg_sfx_play(KG_SFX_MOVE);
        return;
    }
    if (kg_mp_is_host()) {
        if (bil_shoot(&s_billiards)) {
            kg_sfx_play(KG_SFX_MOVE);
            uint8_t buf[128];
            uint16_t n = bil_serialize(&s_billiards, buf, sizeof(buf));
            (void)kg_mp_send(KG_MP_EVT_STATE, buf, n);
        }
        return;
    }

    /* Guest: optimistic local shot + request to the authority.  Mark the
     * pending shot so an in-flight host READY heartbeat cannot roll us back
     * to READY (which would re-show the aim guide and snap the balls back). */
    if (bil_shoot(&s_billiards)) {
        kg_sfx_play(KG_SFX_MOVE);
        s_bil_guest_fired = true;
        s_bil_guest_fired_at = tal_system_get_millisecond();
    }
    uint8_t inp[6];
    inp[0] = (uint8_t)(s_billiards.angle_deg & 0xFFU);
    inp[1] = (uint8_t)((s_billiards.angle_deg >> 8) & 0xFFU);
    inp[2] = s_billiards.power;
    inp[3] = 0U;                 /* shoot command */
    inp[4] = bil_local_seat();   /* seat that is taking this shot */
    inp[5] = (uint8_t)(s_billiards.current_player); /* turn token from host */
    (void)kg_mp_send(KG_MP_EVT_INPUT, inp, sizeof(inp));
}

/* Back out one level inside billiards. From a game/room screen go back to the
 * mode menu; from the mode menu the caller exits to the main menu. This gives
 * the "one level at a time" behaviour of K5 like the other apps. */
static void bil_back_to_mode(void)
{
    kg_mp_leave();               /* stop scan / host / playing */
    bil_init(&s_billiards, 1U, BIL_RULE_SNOOKER);  /* reset the local table */
    s_bil_guest_fired = false;
    s_bil_ui = BIL_UI_MODE;
    s_bil_started = false;
    s_bil_dirty_full = true;
    s_bil_scan_sel = 0U;
    s_bil_turn_end_at = 0U;
    s_dirty = true;
}

/* ------------------------------------------------------------ input cbs */
static void bridge_gesture_reset(void)
{
    s_b1_tap_at            = 0;
    s_b1_deadline          = 0;
    s_b1_long_active       = false;
    s_b1_del_repeating     = false;
    s_b1_del_next_ms       = 0U;
    s_b1_ignore_entry_press = false;
}

static void start_app(int idx)
{
    s_menu_sel = idx;
    kg_sfx_play(KG_SFX_CLICK);
    bridge_gesture_reset(); /* no gesture can leak in from the previous screen */
    s_setting_ignore_k1_press = false;
    kg_voice_set_bridge_mode(idx == APP_BRIDGE); /* bridge = ASR text only */
    if (idx == APP_BRIDGE) {
        s_screen = SCREEN_BRIDGE;
    } else if (idx == APP_SETTING) {
        s_screen = SCREEN_SETTING;
        settings_preview_reset();
    } else if (idx == APP_BILLIARD) {
        s_screen = SCREEN_BILLIARD;
        s_bil_ui = BIL_UI_MODE;
        s_bil_scan_sel = 0U;
        s_bil_rule_ctx = BIL_RULE_SNOOKER;
        bil_init(&s_billiards, 1U, BIL_RULE_SNOOKER);
        s_bil_voice_suppressed = true; /* long-press = power, not voice */
        /* No UDP here: only "create" / "join" start the network. */
    } else if (idx == APP_GOMOKU || idx == APP_XIANGQI) {
        s_bd_is_xiangqi = (idx == APP_XIANGQI);
        s_screen = s_bd_is_xiangqi ? SCREEN_XIANGQI : SCREEN_GOMOKU;
        if (s_bd_is_xiangqi) xq_init(&s_xiangqi);
        else gmo_init(&s_gomoku);
        bd_enter_mode();
    } else {
        s_screen = SCREEN_GAME;
        if (idx == APP_TETRIS) {
            trs_init(&s_tetris);
        } else if (idx == APP_SNAKE) {
            snk_init(&s_snake);
        } else if (idx == APP_BREAKOUT) {
            brk_init(&s_breakout);
            s_brk_last_event_seq = s_breakout.event_seq;
            s_brk_fast_valid = false; /* framebuffer was another screen */
            s_brk_hold_dir  = 0;      /* no key was held on entry */
        } else {
            g2048_init(&s_2048);
        }
    }
    s_dirty = true;
}

static void restart_game(void)
{
    if (s_menu_sel == APP_BRIDGE) {
        return;
    }
    if (s_menu_sel == APP_GOMOKU || s_menu_sel == APP_XIANGQI) {
        if (s_bd_is_xiangqi) xq_init(&s_xiangqi);
        else gmo_init(&s_gomoku);
        bd_enter_mode();
        return;
    }
    if (s_menu_sel == APP_TETRIS) {
        trs_reset(&s_tetris);
    } else if (s_menu_sel == APP_SNAKE) {
        snk_reset(&s_snake);
    } else if (s_menu_sel == APP_BREAKOUT) {
        brk_reset(&s_breakout);
        s_brk_last_event_seq = s_breakout.event_seq;
        s_brk_fast_valid = false;
        s_brk_hold_dir  = 0;
    } else {
        g2048_reset(&s_2048);
    }
    s_dirty = true;
}

static void exit_to_menu(void)
{
    /* Leaving settings without saving discards the preview and restores
     * committed LED/font/backlight values. */
    if (s_screen == SCREEN_SETTING) {
        settings_cancel_edit();
    }
    bridge_gesture_reset(); /* discard a pending tap when leaving the bridge */
    kg_voice_set_bridge_mode(false); /* back to full dialogue on other screens */
    s_brk_hold_dir = 0; /* never leave a paddle sweep latched */
    if (s_screen == SCREEN_BILLIARD) {
        kg_mp_leave();       /* stop scanning / hosting / playing */
        s_bil_voice_suppressed = false; /* restore global long-press voice */
    }
    if (s_screen == SCREEN_GOMOKU || s_screen == SCREEN_XIANGQI) {
        kg_mp_leave();
        s_bd_voice_suppressed = false;
        s_bd_hold_dx = s_bd_hold_dy = 0;
        s_bd_pending = false;
    }
    s_screen = SCREEN_MENU;
    s_dirty = true;
}

static void on_key(ki_button_t btn, ki_event_t ev, uint32_t held_ms)
{
    /* Only bridge pos-1 and breakout left/right need the UP edge (tap vs long
     * and hold-to-sweep release). Everywhere else the DOWN/LONG behaviour is
     * preserved. */
    bool b1_up = ((s_screen == SCREEN_BRIDGE || s_screen == SCREEN_SETTING) &&
                  btn == KBtn_A && ev == KI_EV_UP);
    bool brk_dir_up = (s_screen == SCREEN_GAME && s_menu_sel == APP_BREAKOUT &&
                       (btn == KBtn_Left || btn == KBtn_Right) && ev == KI_EV_UP);
    bool bd_dir_up = ((s_screen == SCREEN_GOMOKU || s_screen == SCREEN_XIANGQI) &&
                      s_bd_ui == BD_UI_PLAY &&
                      (btn == KBtn_Left || btn == KBtn_Right ||
                       btn == KBtn_Up || btn == KBtn_Down) && ev == KI_EV_UP);
    if (ev != KI_EV_DOWN && ev != KI_EV_LONG && !b1_up && !brk_dir_up && !bd_dir_up) {
        return;
    }

    /* The Back-confirm popup is sticky: only Back (resume) or a knob click
     * (exit) resolves it.  Other keys are ignored while it is up so a stray
     * press cannot silently dismiss the prompt. */
    if (back_confirm_active() && btn != KBtn_B) return;

    if (s_screen == SCREEN_MENU) {
        if (ev != KI_EV_DOWN) {
            return;
        }
        if (btn == KBtn_A) {
            start_app(s_menu_sel);
            /* The DOWN that opened the bridge also produces LONG/UP later;
             * neither may be treated as a deletion gesture. */
            if (s_screen == SCREEN_BRIDGE) {
                s_b1_ignore_entry_press = true;
            } else if (s_screen == SCREEN_SETTING) {
                s_setting_ignore_k1_press = true; /* same physical click must not confirm */
            }
        } else if (btn == KBtn_Right) {
            s_menu_sel = (s_menu_sel + 1) % APP_COUNT;
            s_dirty = true;
        } else if (btn == KBtn_Left) {
            s_menu_sel = (s_menu_sel + APP_COUNT - 1) % APP_COUNT;
            s_dirty = true;
        }
        return;
    }

    /* ---- board games (gomoku / xiangqi): keys ---- */
    if (s_screen == SCREEN_GOMOKU || s_screen == SCREEN_XIANGQI) {
        /* Allow the UP edge of direction keys on the board so hold-to-repeat
         * can stop; all other actions still only fire on DOWN. */
        bool dir_key = (btn == KBtn_Left || btn == KBtn_Right ||
                        btn == KBtn_Up || btn == KBtn_Down);
        if (ev != KI_EV_DOWN && !(ev == KI_EV_UP && s_bd_ui == BD_UI_PLAY && dir_key)) {
            return;
        }
        if (btn == KBtn_B) {
            if (s_bd_ui == BD_UI_MODE) {
                exit_to_menu(); /* menu page: leave directly */
            } else if (s_bd_ui == BD_UI_PLAY || s_bd_ui == BD_UI_RESULT) {
                back_confirm_toggle((uint16_t)(1000U + (uint16_t)s_bd_ui));
            } else {
                bd_back_to_mode(); /* waiting/scan pages: no confirm needed */
            }
            return;
        }
        if (s_bd_ui == BD_UI_MODE || s_bd_ui == BD_UI_SCAN) {
            uint8_t max = (s_bd_ui == BD_UI_SCAN) ? bd_room_count() : BD_MENU_COUNT;
            if (btn == KBtn_A) {
                if (s_bd_ui == BD_UI_MODE) {
                    if (s_bd_sel == BD_MENU_SINGLE) {
                        bd_start_game(true);        /* vs AI */
                    } else if (s_bd_sel == BD_MENU_CREATE) {
                        kg_mp_scan_stop();
                        kg_mp_host_start();
                        s_bd_ui = BD_UI_HOST_WAIT;
                        s_dirty = true;
                    } else {
                        kg_mp_host_stop();
                        kg_mp_scan_start();
                        s_bd_ui = BD_UI_SCAN;
                        s_bd_sel = 0U;
                        s_dirty = true;
                    }
                } else {
                    /* join highlighted room */
                    kg_mp_room_t rooms[KG_MP_MAX_ROOMS];
                    uint8_t n = kg_mp_rooms(rooms, KG_MP_MAX_ROOMS);
                    uint8_t want = s_bd_is_xiangqi ? KG_MP_GAME_XIANGQI : KG_MP_GAME_GOMOKU;
                    uint8_t shown = 0U;
                    for (uint8_t i = 0U; i < n; i++) {
                        if (rooms[i].game_id != want) continue;
                        if (shown == s_bd_sel) {
                            if (kg_mp_join(&rooms[i])) {
                                s_bd_ui = BD_UI_GUEST_WAIT;
                                s_dirty = true;
                            }
                            break;
                        }
                        shown++;
                    }
                }
            } else if (dir_key) {
                if (max > 0U) {
                    int step = (btn == KBtn_Right || btn == KBtn_Down) ? 1 : -1;
                    s_bd_sel = (uint8_t)((s_bd_sel + step + max) % max);
                }
                s_dirty = true;
            }
        } else if (s_bd_ui == BD_UI_HOST_WAIT && btn == KBtn_A) {
            kg_mp_host_begin_game(0U);
            bd_start_game(false);   /* vs human */
        } else if (s_bd_ui == BD_UI_PLAY) {
            /* Physical arrows: tap = one cell, hold = auto-repeat.
             * A places a piece.  LONG is ignored (repeat is already running). */
            if (dir_key) {
                int dx = (btn == KBtn_Right) ? 1 : (btn == KBtn_Left) ? -1 : 0;
                int dy = (btn == KBtn_Down)  ? 1 : (btn == KBtn_Up)    ? -1 : 0;
                if (ev == KI_EV_UP) {
                    /* Release only the matching axis/direction. */
                    if (dx != 0 && s_bd_hold_dx == dx)  s_bd_hold_dx = 0;
                    if (dy != 0 && s_bd_hold_dy == dy)  s_bd_hold_dy = 0;
                } else if (ev == KI_EV_DOWN) {
                    bd_cursor(dx, dy);   /* immediate one step */
                    if (dx != 0) s_bd_hold_dx = (int8_t)dx;
                    if (dy != 0) s_bd_hold_dy = (int8_t)dy;
                    s_bd_repeat_at = tal_system_get_millisecond() + BD_REPEAT_DELAY_MS;
                }
            } else if (btn == KBtn_A) {
                bd_on_activate();
            }
        } else if (s_bd_ui == BD_UI_RESULT && btn == KBtn_A) {
            bd_result_activate(); /* rematch / restart */
        }
        return;
    }

    /* ---- billiards: mode select / room list / start ---- */
    if (s_screen == SCREEN_BILLIARD) {
        if (ev != KI_EV_DOWN) return;
        /* K5 (pos5/B) steps back one level: game/room -> mode menu -> main
         * menu. Matches the layered Back of the other apps. */
        if (btn == KBtn_B) {
            if (s_bil_ui == BIL_UI_MODE) {
                exit_to_menu();
            } else if (s_bil_ui == BIL_UI_RULE) {
                /* Back out of the rule picker to where we came from. */
                s_bil_ui = s_bil_rule_for_host ? BIL_UI_HOST_WAIT : BIL_UI_MODE;
                s_dirty = true;
            } else if (s_bil_ui == BIL_UI_PLAY) {
                back_confirm_toggle((uint16_t)(2000U + (uint16_t)s_bil_ui));
            } else {
                bil_back_to_mode(); /* room wait / scan pages */
            }
            return;
        }
        if (s_bil_ui == BIL_UI_MODE) {
            if (btn == KBtn_A) {
                if (s_bil_scan_sel == BIL_MENU_SINGLE) {
                    bil_enter_single();  /* -> rule picker */
                } else if (s_bil_scan_sel == BIL_MENU_CREATE) {
                    bil_enter_create();
                } else {
                    bil_enter_join();
                }
            } else if (btn == KBtn_Left || btn == KBtn_Right ||
                       btn == KBtn_Up || btn == KBtn_Down) {
                /* Left/Up = previous, Right/Down = next. */
                int step = (btn == KBtn_Right || btn == KBtn_Down) ? 1 : -1;
                s_bil_scan_sel = (uint8_t)((s_bil_scan_sel + step +
                    BIL_MENU_COUNT) % BIL_MENU_COUNT);
                s_dirty = true;
            }
        } else if (s_bil_ui == BIL_UI_RULE) {
            if (btn == KBtn_A || btn == KBtn_Left || btn == KBtn_Right ||
                btn == KBtn_Up || btn == KBtn_Down) {
                /* A confirms; any arrow toggles the rule. */
                if (btn == KBtn_A) {
                    bil_rule_confirm();
                } else {
                    s_bil_rule_sel ^= 1U;
                }
                s_dirty = true;
            }
        } else if (s_bil_ui == BIL_UI_SCAN) {
            kg_mp_room_t rooms[KG_MP_MAX_ROOMS];
            uint8_t n = kg_mp_rooms(rooms, KG_MP_MAX_ROOMS);
            if (btn == KBtn_A && n > 0U) {
                uint8_t sel = s_bil_scan_sel;
                if (sel >= n) sel = (uint8_t)(n - 1U);
                if (kg_mp_join(&rooms[sel])) {
                    /* Guests never start the game themselves; show the
                     * waiting-for-host screen with the player list. */
                    s_bil_ui = BIL_UI_GUEST_WAIT;
                    s_dirty = true;
                }
            } else if ((btn == KBtn_Up || btn == KBtn_Down ||
                        btn == KBtn_Left || btn == KBtn_Right) && n > 0U) {
                int step = (btn == KBtn_Right || btn == KBtn_Down) ? 1 : -1;
                s_bil_scan_sel = (uint8_t)((s_bil_scan_sel + step + n) % n);
                s_dirty = true;
            }
        } else if (s_bil_ui == BIL_UI_HOST_WAIT) {
            if (btn == KBtn_A) {
                bil_enter_rule(true);  /* host picks rule first */
            }
        }
        return;
    }

    /* ---- voice bridge app: physical buttons drive the PC cursor ---- */
    if (s_screen == SCREEN_BRIDGE) {
        if (btn == KBtn_A) {
            /* pos1 gestures: tap=delete one, double=undo(撤回),
             * long=hold backspace (连续删一个, no select-all flash).
             * DOWN starts nothing; LONG sends one backspace and arms a repeat
             * that user_main() keeps firing until release; UP with a short
             * hold is queued and resolved in user_main() so a second tap
             * arriving within 350 ms can still become undo. */
            if (s_b1_ignore_entry_press) {
                if (ev == KI_EV_UP) {
                    s_b1_ignore_entry_press = false;
                }
                return; /* entry press belongs to the menu, not the bridge */
            }
            if (ev == KI_EV_LONG) {
                uint32_t now = tal_system_get_millisecond();
                s_b1_tap_at      = 0; /* cancel any queued single tap */
                s_b1_deadline    = 0;
                s_b1_long_active = true;
                /* First delete immediately, then repeat in the main loop. */
                kg_uplink_send_key("backspace");
                s_b1_del_repeating = true;
                s_b1_del_next_ms   = now + KG_B1_DEL_REPEAT_MS;
                return;
            }
            if (ev == KI_EV_UP) {
                if (s_b1_long_active) { /* release after LONG: not a tap */
                    s_b1_long_active   = false;
                    s_b1_del_repeating = false; /* stop repeat on release */
                    return;
                }
                if (held_ms >= KG_LONG_MS) {
                    return; /* safety: LONG was missed, never treat as a tap */
                }
                uint32_t now = tal_system_get_millisecond();
                if (s_b1_tap_at != 0 &&
                    (now - s_b1_tap_at) <= KG_DBLCLICK_MS) {
                    s_b1_tap_at   = 0; /* second tap -> double click */
                    s_b1_deadline = 0;
                    kg_uplink_send_key("undo"); /* double click = 撤回 */
                } else {
                    s_b1_tap_at   = now; /* resolve after double-click window */
                    s_b1_deadline = now + KG_DBLCLICK_MS;
                }
            }
            return;
        }
        if (ev != KI_EV_DOWN) {
            return; /* UP/LONG on other buttons: no action; knob owns talk */
        }
        switch (btn) {
        case KBtn_Right: kg_uplink_send_key("right"); break; /* pos2 */
        case KBtn_Up:    kg_uplink_send_key("up");    break; /* pos3 */
        case KBtn_Down:  kg_uplink_send_key("down");  break; /* pos4 */
        case KBtn_Left:  kg_uplink_send_key("left");  break; /* pos6 */
        case KBtn_B:     exit_to_menu();              break; /* pos5: back */
        default: break;
        }
        return;
    }

    /* ---- settings app ---- */
    if (s_screen == SCREEN_SETTING) {
        /* K1 = confirm/save. Ignore the same press that opened SETTINGS. */
        if (btn == KBtn_A) {
            if (s_setting_ignore_k1_press) {
                if (ev == KI_EV_UP) {
                    s_setting_ignore_k1_press = false;
                }
                return;
            }
            if (ev == KI_EV_UP) {
                settings_commit();
                s_dirty = true;
            }
            return;
        }
        if (ev != KI_EV_DOWN) {
            return;
        }
        switch (btn) {
        case KBtn_Up:    settings_move_sel(-1); break; /* K3 */
        case KBtn_Down:  settings_move_sel(+1); break; /* K4 */
        case KBtn_Left:  settings_adjust(-1);   break; /* K6 */
        case KBtn_Right: settings_adjust(+1);   break; /* K2 */
        case KBtn_B:
            if (s_setting_editing) {
                settings_cancel_edit(); /* discard this preview */
            } else {
                exit_to_menu();
            }
            break;
        default: break;
        }
        return;
    }

    /* ---- in-game (tetris / snake / breakout / 2048) ---- */
    if (btn == KBtn_B) {
        if (ev == KI_EV_DOWN) {
            back_confirm_toggle((uint16_t)(3000U + (uint16_t)s_menu_sel));
        }
        return;
    }

    bool restart = (s_menu_sel == APP_TETRIS) ? (s_tetris.state == TRS_OVER)
                  : (s_menu_sel == APP_SNAKE)  ? (s_snake.state == SNK_OVER)
                  : (s_menu_sel == APP_BREAKOUT) ? (s_breakout.state == BRK_OVER)
                  : s_2048.over;
    if (restart && btn == KBtn_A) {
        restart_game();
        return;
    }

    if (s_menu_sel == APP_TETRIS) {
        /* Tetris */
        switch (btn) {
        case KBtn_Left:  trs_move(&s_tetris, -1); break;
        case KBtn_Right: trs_move(&s_tetris, +1); break;
        case KBtn_Up:    trs_rotate(&s_tetris); break;
        case KBtn_Down:
            if (ev == KI_EV_LONG) {
                trs_hard_drop(&s_tetris);
            } else {
                trs_soft_drop(&s_tetris);
            }
            break;
        case KBtn_A:
            if (ev == KI_EV_LONG) {
                trs_hard_drop(&s_tetris);
            } else {
                trs_rotate(&s_tetris);
            }
            break;
        default: break;
        }
    } else if (s_menu_sel == APP_SNAKE) {
        /* Snake */
        switch (btn) {
        case KBtn_Up:    snk_set_dir(&s_snake, SNK_DIR_UP); break;
        case KBtn_Down:  snk_set_dir(&s_snake, SNK_DIR_DOWN); break;
        case KBtn_Left:  snk_set_dir(&s_snake, SNK_DIR_LEFT); break;
        case KBtn_Right: snk_set_dir(&s_snake, SNK_DIR_RIGHT); break;
        case KBtn_A:     snk_toggle_pause(&s_snake); break;
        default: break;
        }
    } else if (s_menu_sel == APP_BREAKOUT) {
        /* Paddle: physical left/right. A tap moves one step; holding a
         * direction sweeps the paddle continuously from the main loop. */
        if (btn == KBtn_Left || btn == KBtn_Right) {
            int dir = (btn == KBtn_Right) ? 1 : -1;
            if (ev == KI_EV_UP) {
                /* Only release our own direction; ignore a stale UP from a
                 * different key so the sweep does not stop prematurely. */
                if (s_brk_hold_dir == dir) {
                    s_brk_hold_dir = 0;
                }
            } else if (ev == KI_EV_DOWN) {
                /* One immediate step, then arm the auto-repeat delay. */
                brk_move_paddle(&s_breakout, dir);
                s_brk_hold_dir  = (int8_t)dir;
                s_brk_repeat_at = tal_system_get_millisecond() + BRK_REPEAT_DELAY_MS;
            }
            /* LONG: the repeat loop is already sweeping at this point; do
             * nothing here (no extra step, no timer reset) to avoid a pause. */
        } else if (btn == KBtn_A) {
            brk_action(&s_breakout);
        }
    } else {
        /* 2048 */
        if (btn == KBtn_Up) {
            g2048_move(&s_2048, G2048_UP);
        } else if (btn == KBtn_Down) {
            g2048_move(&s_2048, G2048_DOWN);
        } else if (btn == KBtn_Left) {
            g2048_move(&s_2048, G2048_LEFT);
        } else if (btn == KBtn_Right) {
            g2048_move(&s_2048, G2048_RIGHT);
        }
    }
    s_dirty = true;
}

static void on_encoder(int32_t detents)
{
    /* Popup is sticky: rotating the knob does nothing until it is resolved
     * (Back=resume / knob click=exit). */
    if (back_confirm_active()) return;
    int dir = detents > 0 ? 1 : -1;
    if (s_screen == SCREEN_MENU) {
        s_menu_sel = (s_menu_sel + dir + APP_COUNT) % APP_COUNT;
    } else if (s_screen == SCREEN_GOMOKU || s_screen == SCREEN_XIANGQI) {
        /* Board PLAY ignores knob rotation entirely: turning the knob while
         * trying to click it kept nudging the cursor and caused misplaced
         * moves.  On the board only the 4 arrow keys move the cursor; the
         * knob is press-to-place only.  Menus/room lists still use rotation. */
        if (s_bd_ui == BD_UI_MODE || s_bd_ui == BD_UI_SCAN) {
            uint8_t max = (s_bd_ui == BD_UI_SCAN) ? bd_room_count() : BD_MENU_COUNT;
            if (max > 0U) {
                s_bd_sel = (uint8_t)((s_bd_sel + dir + max) % max);
                s_dirty = true;
            }
        }
    } else if (s_screen == SCREEN_BILLIARD) {
        if (s_bil_ui == BIL_UI_PLAY) {
            /* Turn lock: only the player whose turn it is may aim. */
            if (bil_is_my_turn()) {
                for (int32_t i = 0; i < (detents > 0 ? detents : -detents); i++) {
                    (void)bil_rotate(&s_billiards, dir);
                }
                /* Throttled: the aim-line dirty rect is one of the bigger flushes,
                 * and fast knob spins would otherwise queue dozens of them. */
                s_bil_rot_pending = true;
            } else {
                s_bil_lock_note_at = tal_system_get_millisecond();
                s_dirty = true;
            }
        } else if (s_bil_ui == BIL_UI_RULE) {
            /* Toggle between the two rule sets. */
            s_bil_rule_sel = (uint8_t)(s_bil_rule_sel ^ 1U);
            s_dirty = true;
        } else {
            uint8_t max = BIL_MENU_COUNT;
            if (s_bil_ui == BIL_UI_SCAN) {
                kg_mp_room_t rooms[KG_MP_MAX_ROOMS];
                max = kg_mp_rooms(rooms, KG_MP_MAX_ROOMS);
            }
            if (max > 0U) {
                s_bil_scan_sel = (uint8_t)((s_bil_scan_sel + dir + max) % max);
            }
            s_dirty = true;
        }
    } else if (s_screen == SCREEN_BRIDGE) {
        /* Knob rotation moves the PC text cursor left/right. */
        for (int32_t i = 0; i < (detents > 0 ? detents : -detents); i++) {
            kg_uplink_send_key(dir > 0 ? "right" : "left");
        }
    } else if (s_screen == SCREEN_SETTING) {
        for (int32_t i = 0; i < (detents > 0 ? detents : -detents); i++) {
            if (!s_setting_editing) {
                settings_move_sel(dir);
            } else {
                settings_adjust(dir);
            }
        }
    } else if (s_menu_sel == APP_TETRIS) {
        for (int32_t i = 0; i < (detents > 0 ? detents : -detents); i++) {
            trs_move(&s_tetris, dir);
        }
    } else if (s_menu_sel == APP_SNAKE) {
        snk_set_dir(&s_snake, dir > 0 ? SNK_DIR_RIGHT : SNK_DIR_LEFT);
    } else if (s_menu_sel == APP_BREAKOUT) {
        for (int32_t i = 0; i < (detents > 0 ? detents : -detents); i++) {
            brk_move_paddle(&s_breakout, dir);
        }
    } else {
        g2048_move(&s_2048, dir > 0 ? G2048_RIGHT : G2048_LEFT);
    }
    s_dirty = true;
}

static void on_enc_push(ki_event_t ev, uint32_t held_ms)
{
    static bool s_long_active = false; /* long press currently recording */
    static bool s_press_pending = false; /* DOWN seen, waiting for UP to classify */

    /* While the Back-confirm popup is up the knob is RESET to "confirm exit"
     * only: no billiards charging / firing, no voice, no game action.  A
     * release (short tap OR long-press release) confirms; DOWN/LONG do nothing. */
    if (back_confirm_active()) {
        if (ev == KI_EV_DOWN) {
            s_press_pending = true;
            s_long_active = false;
        } else if (ev == KI_EV_UP) {
            s_press_pending = false;
            s_long_active = false;
            back_confirm_accept();
        }
        /* KI_EV_LONG: swallow it. */
        return;
    }

    if (ev == KI_EV_LONG) {
        s_press_pending = false;
        if (s_bd_voice_suppressed &&
            (s_screen == SCREEN_GOMOKU || s_screen == SCREEN_XIANGQI)) {
            /* Board games do not use long-press; swallow it instead of
             * starting a cloud voice chat over the board. */
            s_long_active = true;
            return;
        }
        if (s_bil_voice_suppressed && s_screen == SCREEN_BILLIARD) {
            /* Billiards owns long-press: charge shot power instead of voice.
             * Charging actually starts on DOWN (see below) so there is no
             * 700ms LONG-threshold dead time; this event is just a no-op
             * marker for a press that is already charging. */
            s_long_active = true;
            return;
        }
        /* Long-press knob = hold-to-talk on ANY screen (home menu included).
         * This is the primary way to start a cloud conversation. */
        s_long_active = true;
        kg_voice_on_press();
        s_dirty = true;
        return;
    }
    if (ev == KI_EV_UP) {
        if (s_long_active) {
            s_long_active = false;
            if (s_bd_voice_suppressed &&
                (s_screen == SCREEN_GOMOKU || s_screen == SCREEN_XIANGQI)) {
                /* Long-press on a board is a no-op (already consumed). */
                return;
            }
            if (s_bil_voice_suppressed && s_screen == SCREEN_BILLIARD) {
                /* Golf-style shooting: releasing fires with the charged
                 * power. A stray tap shorter than 150ms is cancelled so a
                 * light touch can never fire an accidental minimum shot. */
                bool was_charging = (s_billiards.state == BIL_CHARGING);
                bil_charge_stop(&s_billiards);
                if (was_charging && s_bil_ui == BIL_UI_PLAY && s_bil_started &&
                    held_ms >= 150U) {
                    bil_fire_current();
                }
            } else {
                kg_voice_on_release(); /* release -> upload -> ASR -> LLM -> TTS */
            }
            s_dirty = true;
        } else if (s_press_pending) {
            /* Short press: decided on RELEASE so a long press never doubles
             * as "open app / rotate / exit". */
            s_press_pending = false;
            /* A Back-confirm prompt is up: knob tap CONFIRMS the exit to the
             * game's inner menu (Back tap would have cancelled it). */
            if (back_confirm_active()) {
                back_confirm_accept();
                return;
            }
            if (s_screen == SCREEN_MENU) {
                start_app(s_menu_sel);
            } else if (s_screen == SCREEN_BRIDGE) {
                kg_uplink_send_key("enter"); /* tap knob = submit on PC */
            } else if (s_screen == SCREEN_SETTING) {
                if (s_setting_editing) {
                    settings_commit(); /* second tap: save all rows to KV */
                } else {
                    s_setting_editing = true; /* first tap: start editing this row */
                    s_setting_dirty   = false;
                }
            } else if (s_screen == SCREEN_GOMOKU || s_screen == SCREEN_XIANGQI) {
                /* Short press = confirm menu / place a piece. */
                if (s_bd_ui == BD_UI_MODE) {
                    if (s_bd_sel == BD_MENU_SINGLE) {
                        bd_start_game(true);
                    } else if (s_bd_sel == BD_MENU_CREATE) {
                        kg_mp_scan_stop();
                        kg_mp_host_start();
                        s_bd_ui = BD_UI_HOST_WAIT;
                        s_dirty = true;
                    } else {
                        kg_mp_host_stop();
                        kg_mp_scan_start();
                        s_bd_ui = BD_UI_SCAN;
                        s_bd_sel = 0U;
                        s_dirty = true;
                    }
                } else if (s_bd_ui == BD_UI_SCAN) {
                    kg_mp_room_t rooms[KG_MP_MAX_ROOMS];
                    uint8_t n = kg_mp_rooms(rooms, KG_MP_MAX_ROOMS);
                    uint8_t want = s_bd_is_xiangqi ? KG_MP_GAME_XIANGQI : KG_MP_GAME_GOMOKU;
                    uint8_t shown = 0U;
                    for (uint8_t i = 0U; i < n; i++) {
                        if (rooms[i].game_id != want) continue;
                        if (shown == s_bd_sel) {
                            if (kg_mp_join(&rooms[i])) {
                                s_bd_ui = BD_UI_GUEST_WAIT;
                                s_dirty = true;
                            }
                            break;
                        }
                        shown++;
                    }
                } else if (s_bd_ui == BD_UI_HOST_WAIT) {
                    kg_mp_host_begin_game(0U);
                    bd_start_game(false);
                } else if (s_bd_ui == BD_UI_PLAY) {
                    bd_on_activate();
                } else if (s_bd_ui == BD_UI_RESULT) {
                    bd_result_activate(); /* rematch / restart */
                }
            } else if (s_screen == SCREEN_BILLIARD) {
                /* Shooting is release-to-fire (long press charges). A short
                 * knob tap intentionally does nothing on the table, so a
                 * light tap can never fire an accidental minimum shot. */
                if (s_bil_ui == BIL_UI_MODE) {
                    /* Short press picks the highlighted menu row. */
                    if (s_bil_scan_sel == BIL_MENU_SINGLE) {
                        bil_enter_single();  /* -> rule picker -> local game */
                    } else if (s_bil_ui == BIL_UI_MODE &&
                               s_bil_scan_sel == BIL_MENU_CREATE) {
                        bil_enter_create();
                    } else {
                        bil_enter_join();
                    }
                } else if (s_bil_ui == BIL_UI_RULE) {
                    /* Confirm the chosen rule and start. */
                    bil_rule_confirm();
                } else if (s_bil_ui == BIL_UI_SCAN) {
                    kg_mp_room_t rooms[KG_MP_MAX_ROOMS];
                    uint8_t cnt = kg_mp_rooms(rooms, KG_MP_MAX_ROOMS);
                    if (cnt > 0U) {
                        uint8_t sel = s_bil_scan_sel < cnt ? s_bil_scan_sel : (uint8_t)(cnt - 1U);
                        if (kg_mp_join(&rooms[sel])) {
                            /* Waiting room; the host decides when to start. */
                            s_bil_ui = BIL_UI_GUEST_WAIT;
                        }
                    }
                } else if (s_bil_ui == BIL_UI_HOST_WAIT) {
                    /* Host only: pick the rule, then broadcast START. */
                    bil_enter_rule(true);
                }
                /* BIL_UI_GUEST_WAIT: short press does nothing on purpose —
                 * only the host can start the game. */
            } else if (s_menu_sel == APP_TETRIS) {
                trs_rotate(&s_tetris);
            } else if (s_menu_sel == APP_SNAKE) {
                snk_toggle_pause(&s_snake);
            } else if (s_menu_sel == APP_BREAKOUT) {
                brk_action(&s_breakout);
            }
            s_dirty = true;
        }
        return;
    }
    if (ev == KI_EV_DOWN) {
        /* Billiards table: start charging on the press itself, NOT on the
         * LONG event -- KG_LONG_MS is 700ms, which read as a very high
         * "charging latency". Release fires; a <150ms tap cancels (UP). */
        if (s_bil_voice_suppressed && s_screen == SCREEN_BILLIARD &&
            s_bil_ui == BIL_UI_PLAY && s_bil_started &&
            s_billiards.state == BIL_READY) {
            if (bil_is_my_turn()) {
                bil_charge_start(&s_billiards);
                s_long_active  = true;
                s_press_pending = false;
                s_dirty = true;
                return;
            }
            /* Not our turn: swallow the press so it can never charge or fire.
             * Fall through to s_press_pending only for non-table screens. */
            s_bil_lock_note_at = tal_system_get_millisecond();
            s_dirty = true;
            return;
        }
        /* Defer ALL other actions to UP: a press may still become a long-press. */
        s_press_pending = true;
    }
}

/* ------------------------------------------------------------ main loop */
static void user_main(void)
{
    tal_log_init(TAL_LOG_LEVEL_DEBUG, 2048, (TAL_LOG_OUTPUT_CB)tkl_log_output);
    PR_NOTICE("======== Ki-board game console v2 ========");

    OPERATE_RET rt = display_init();
    if (rt != OPRT_OK) {
        PR_ERR("Display init failed: %d", rt);
    } else {
        s_lcd_ok = true;
    }

    rt = ws2812_init();
    if (rt != OPRT_OK) {
        PR_ERR("WS2812 init failed: %d", rt);
    } else {
        s_ws_ok = true;
    }

    {
        TUYA_GPIO_BASE_CFG_T cfg = {
            .mode = TUYA_GPIO_PULLUP, .direct = TUYA_GPIO_OUTPUT,
            .level = TUYA_GPIO_LEVEL_HIGH,
        };
        tkl_gpio_init(AK_LED_PWR_EN_PIN, &cfg);
        tkl_gpio_write(AK_LED_PWR_EN_PIN, TUYA_GPIO_LEVEL_HIGH);
    }

    rt = sb_init();
    if (rt != OPRT_OK) {
        PR_ERR("Status bar init failed: %d", rt);
    }
    rt = kg_input_init();
    if (rt != OPRT_OK) {
        PR_ERR("Input init failed: %d", rt);
        return;
    }

    /* Cloud: provisioning (WiFi + BLE/AP) + dual-channel uplink + voice ASR. */
    rt = kg_uplink_init();
    if (rt != OPRT_OK) {
        PR_WARN("Uplink UART init failed: %d (BLE-only)", rt);
    }
    rt = kg_provision_init();
    if (rt != OPRT_OK) {
        PR_WARN("Provision init failed: %d (offline mode)", rt);
    } else {
        rt = kg_ble_uplink_init();
        if (rt != OPRT_OK) {
            PR_WARN("BLE uplink init failed: %d", rt);
        }
    }
    kg_voice_init();
    settings_load(); /* restore saved volume / LED / font / voice mode */
    kg_sfx_init();   /* restore saved game-SFX on/off switch */

    trs_init(&s_tetris);
    snk_init(&s_snake);
    brk_init(&s_breakout);
    g2048_init(&s_2048);
    bil_init(&s_billiards, 1U, BIL_RULE_SNOOKER);
    s_last_frame_ms = tal_system_get_millisecond();

    while (1) {
        uint32_t now = tal_system_get_millisecond();
        uint32_t dt  = (uint32_t)(now - s_last_frame_ms);
        s_last_frame_ms = now;

        kg_input_poll(now, on_key, on_encoder, on_enc_push);
        /* A Back-confirm popup freezes every game: tetris/snake/breakout,
         * billiards physics and the board AI all stop until it is resolved. */
        bool game_paused = back_confirm_active();

        /* Resolve bridge pos-1 single tap once the double-click window has
         * passed without a second tap. */
        if (s_screen == SCREEN_BRIDGE && s_b1_tap_at != 0 &&
            now >= s_b1_deadline) {
            s_b1_tap_at   = 0;
            s_b1_deadline = 0;
            kg_uplink_send_key("backspace"); /* short press = 删除一个 */
        }
        /* Long-press backspace repeat: keep deleting one char at a time
         * until the button is released (no full-select flash). */
        if (s_screen == SCREEN_BRIDGE && s_b1_del_repeating &&
            now >= s_b1_del_next_ms) {
            kg_uplink_send_key("backspace");
            s_b1_del_next_ms = now + KG_B1_DEL_REPEAT_MS;
        }

        sb_tick(now);
        /* Cloud IoT yield runs on its own task (kg_iot_yield) because MQTT
         * blocking reads (2s) would stall this render loop.
         * AI tasks are pumped ONLY while the bridge app is active; the
         * function itself is also gated, so games never touch the AI stack. */
        kg_voice_poll();

        /* status chip + conversation text: voice works on EVERY screen now */
        {
            voice_state_t vs = kg_voice_state();
            bool voice_busy = (vs == VOICE_RECORDING || vs == VOICE_UPLOADING ||
                               vs == VOICE_THINKING || vs == VOICE_SPEAKING);
            if (vs != s_last_voice_state) {
                voice_state_t prev = s_last_voice_state;
                s_last_voice_state = vs;
                s_dirty = true; /* refresh screen on dialogue state change */
                /* Keep the bubble up for the whole dialogue, and only start
                 * the 5-second countdown after TTS/ASR activity has ended. */
                if (voice_busy || prev == VOICE_RECORDING ||
                    prev == VOICE_UPLOADING || prev == VOICE_THINKING ||
                    prev == VOICE_SPEAKING) {
                    s_chat_updated_ms  = now;
                    s_chat_scroll_tick = now;
                }
            }
            /* Refresh when either the user text or the AI reply changes. */
            char cmp[sizeof(s_last_shown_text)];
            snprintf(cmp, sizeof(cmp), "%s|%s",
                     kg_voice_last_text() ? kg_voice_last_text() : "",
                     kg_voice_reply_text() ? kg_voice_reply_text() : "");
            if (strcmp(cmp, s_last_shown_text) != 0) {
                strncpy(s_last_shown_text, cmp, sizeof(s_last_shown_text) - 1);
                s_last_shown_text[sizeof(s_last_shown_text) - 1] = '\0';
                s_chat_updated_ms  = now;
                s_chat_scroll_tick = now;
                s_dirty = true;
            }
            bool visible_now = voice_busy ||
                               ((s_chat_updated_ms != 0U) &&
                                (uint32_t)(now - s_chat_updated_ms) < KG_CHAT_HIDE_MS);
            if (visible_now != s_chat_visible) {
                s_chat_visible = visible_now;
                s_dirty = true; /* redraw once when the bubble appears/disappears */
            }
            uint16_t vc = KG_GRAY;
            const char *chip = voice_chip_text(vs, &vc);
            if (chip != NULL) {
                sb_set_status(tr(chip), vc);
            } else {
                sb_set_status(tr(kg_provision_online() ? "在线" : "离线"),
                              kg_provision_online() ? KG_GREEN : KG_GRAY);
            }
        }

        /* Auto-scroll long conversations only while the menu is visible. */
        if (s_screen == SCREEN_MENU && s_chat_visible &&
            (uint32_t)(now - s_chat_scroll_tick) >= KG_CHAT_SCROLL_MS) {
            s_chat_scroll_tick = now;
            s_dirty = true;
        }

        /* Board games: auto-repeat a held direction key while on the board. */
        if (!game_paused &&
            (s_screen == SCREEN_GOMOKU || s_screen == SCREEN_XIANGQI) &&
            s_bd_ui == BD_UI_PLAY &&
            (s_bd_hold_dx != 0 || s_bd_hold_dy != 0) && now >= s_bd_repeat_at) {
            bd_cursor(s_bd_hold_dx, s_bd_hold_dy);
            s_bd_repeat_at = now + BD_REPEAT_INTERVAL_MS;
        }

        if (s_screen == SCREEN_GAME && !game_paused) {
            /* Score-change -> sound for the arcade games (no module changes). */
            static uint32_t s_prev_score = 0U;
            static uint32_t s_prev_lines = 0U;
            static int      s_sfx_game = -1;
            if (s_sfx_game != s_menu_sel) { /* reset baseline on game switch */
                s_sfx_game = s_menu_sel;
                s_prev_score = s_prev_lines = 0U;
            }
            if (s_menu_sel == APP_TETRIS && s_tetris.state == TRS_RUNNING) {
                if (trs_tick(&s_tetris, dt)) {
                    s_dirty = true;
                }
                if (s_tetris.lines != s_prev_lines) {
                    s_prev_lines = s_tetris.lines;
                    kg_sfx_play(KG_SFX_SCORE);
                }
            } else if (s_menu_sel == APP_SNAKE) {
                if (snk_tick(&s_snake, dt)) {
                    s_dirty = true;
                }
                if (s_snake.score != s_prev_score) {
                    s_prev_score = s_snake.score;
                    kg_sfx_play(KG_SFX_SCORE);
                }
            } else if (s_menu_sel == APP_2048) {
                if (s_2048.score != s_prev_score) {
                    s_prev_score = s_2048.score;
                    kg_sfx_play(KG_SFX_SCORE);
                }
            } else if (s_menu_sel == APP_BREAKOUT) {
                /* Hold left/right: sweep the paddle at a fixed cadence. */
                if (s_brk_hold_dir != 0 && now >= s_brk_repeat_at) {
                    brk_move_paddle(&s_breakout, s_brk_hold_dir);
                    s_brk_repeat_at = now + BRK_REPEAT_INTERVAL_MS;
                }
                bool brk_changed = brk_tick(&s_breakout, dt);
                /* The ball must be repainted on every poll, not only on
                 * collisions. On loops where the 8ms accumulator has not
                 * produced a step yet, redrawing the same position is harmless
                 * and keeps motion smooth instead of cell-by-cell. */
                if (brk_changed || s_breakout.state == BRK_RUNNING) {
                    s_dirty = true;
                }
            }
        }

        /* Board games: AI reply (single player), room heartbeat, events. */
        if (s_screen == SCREEN_GOMOKU || s_screen == SCREEN_XIANGQI) {
            /* vs AI: a flag set by bd_apply_local_move triggers the reply. */
            if (!game_paused && s_bd_vs_ai && s_bd_turn_end_at != 0U &&
                s_bd_ui == BD_UI_PLAY) {
                bd_ai_move();
            }
            if (s_bd_ui == BD_UI_PLAY || s_bd_ui == BD_UI_HOST_WAIT ||
                s_bd_ui == BD_UI_GUEST_WAIT) {
                kg_mp_tick(now);
            }
            /* Host: periodically repeat its last authoritative STATE while it
             * is the guest's turn, so a dropped UDP packet cannot leave the
             * guest stuck waiting forever (guest no longer moves optimistically). */
            if (kg_mp_is_host() && !s_bd_vs_ai && s_bd_ui == BD_UI_PLAY &&
                s_bd_last_tx_len > 0U &&
                (uint32_t)(now - s_bd_last_tx_at) >= BD_STATE_REBEAT_MS) {
                s_bd_last_tx_at = now;
                (void)kg_mp_send(KG_MP_EVT_STATE, s_bd_last_tx, s_bd_last_tx_len);
            }
            /* Pending-timeout safety: if the host's confirmation got lost,
             * unlock after 2s so a single dropped packet cannot brick the
             * game.  A late duplicate STATE is rejected by move_no anyway. */
            if (s_bd_pending && !kg_mp_is_host() &&
                (uint32_t)(now - s_bd_pending_at) >= BD_PENDING_TIMEOUT_MS) {
                s_bd_pending = false;
            }
            if (s_bd_peer_left_note &&
                (uint32_t)(now - s_bd_peer_left_at) >= BD_PEER_NOTE_MS) {
                s_bd_peer_left_note = false;
                s_dirty = true;
            }
            kg_mp_msg_t bmsg;
            while (kg_mp_poll(&bmsg)) {
                uint8_t my_game = s_bd_is_xiangqi ? KG_MP_GAME_XIANGQI : KG_MP_GAME_GOMOKU;
                if (bmsg.type == KG_MP_EVT_ROOM_FOUND && s_bd_ui == BD_UI_SCAN) {
                    s_dirty = true;
                } else if (bmsg.type == KG_MP_EVT_JOIN_REQ &&
                           (s_bd_ui == BD_UI_HOST_WAIT || s_bd_ui == BD_UI_GUEST_WAIT)) {
                    s_dirty = true;
                } else if (bmsg.type == KG_MP_EVT_JOINED && s_bd_ui == BD_UI_GUEST_WAIT) {
                    s_dirty = true;
                } else if (bmsg.type == KG_MP_EVT_START &&
                           (s_bd_ui == BD_UI_GUEST_WAIT || s_bd_ui == BD_UI_PLAY)) {
                    /* START payload = [game_id, rule]; only accept our game. */
                    if (bmsg.payload_len >= 1U && bmsg.payload[0] == my_game) {
                        bd_start_game(false);
                    }
                } else if (bmsg.type == KG_MP_EVT_INPUT &&
                           !s_bd_vs_ai && bd_on_rematch(&bmsg)) {
                    /* Rematch request/ACK handled (works from RESULT page). */
                } else if (bmsg.type == KG_MP_EVT_INPUT && s_bd_ui == BD_UI_PLAY &&
                           !s_bd_vs_ai && kg_mp_is_host()) {
                    bd_host_on_input(&bmsg);
                } else if (bmsg.type == KG_MP_EVT_STATE && s_bd_ui == BD_UI_PLAY &&
                           !s_bd_vs_ai && !kg_mp_is_host()) {
                    /* Guest applies the host's authoritative move. */
                    bool applied = s_bd_is_xiangqi
                        ? xq_deserialize_move(&s_xiangqi, bmsg.payload, bmsg.payload_len)
                        : gmo_deserialize_move(&s_gomoku, bmsg.payload, bmsg.payload_len);
                    if (applied) {
                        /* The host applied our INPUT and echoed it back: the
                         * guest move is confirmed, unlock the next turn. */
                        s_bd_pending = false;
                        uint8_t state = s_bd_is_xiangqi
                            ? (uint8_t)s_xiangqi.state : (uint8_t)s_gomoku.state;
                        uint8_t over = s_bd_is_xiangqi
                            ? (uint8_t)XQ_CHECKMATE : (uint8_t)GMO_WIN;
                        uint8_t draw = s_bd_is_xiangqi
                            ? (uint8_t)XQ_DRAW_END : (uint8_t)GMO_DRAW_END;
                        if (state == over || state == draw) {
                            s_bd_ui = BD_UI_RESULT;
                            kg_sfx_play(KG_SFX_WIN);
                        } else {
                            kg_sfx_play(KG_SFX_MOVE);
                        }
                        s_dirty = true;
                    }
                } else if (bmsg.type == KG_MP_EVT_LEAVE &&
                           (s_bd_ui == BD_UI_PLAY || s_bd_ui == BD_UI_HOST_WAIT ||
                            s_bd_ui == BD_UI_GUEST_WAIT || s_bd_ui == BD_UI_RESULT)) {
                    /* Any peer LEAVE (during play, waiting, or on the result
                     * screen) must bring us back to the mode menu.  The old
                     * `s_bd_started` gate skipped the result page, which is
                     * why the host sometimes stayed on the board. */
                    bd_back_to_mode();
                    s_bd_peer_left_note = true;
                    s_bd_peer_left_at = now;
                    s_dirty = true;
                }
            }
        }

        /* Billiards: physics, turn handoff, LAN discovery/announce + events. */
        if (s_screen == SCREEN_BILLIARD) {
            /* STRICT HOST AUTHORITY: only the host (and single player) runs
             * physics.  A guest NEVER advances the table locally -- it draws
             * whatever the last 20ms STATE snapshot says.  The previous design
             * ran physics on both devices and periodically "corrected" the
             * guest; two independent step accumulators drifted, so the screens
             * disagreed.  One authority + frequent snapshots = identical
             * screens.  Guest-side shots are optimistic only for instant
             * feedback and are immediately overwritten by the host snapshot. */
            bool host_or_single =
                (s_bil_ui == BIL_UI_PLAY) && !game_paused &&
                (kg_mp_role() == KG_MP_IDLE || kg_mp_is_host());
            if (s_bil_ui == BIL_UI_PLAY) {
                bool bil_changed = false;
                if (host_or_single) {
                    bil_changed = bil_tick(&s_billiards, dt);
                } else {
                    /* Guest does NOT advance physics, but it MUST run its own
                     * charge timer: power is local UI state that the host
                     * snapshot never carries.  Without this the guest's power
                     * stayed 0 while charging, so releasing fired a near-zero
                     * shot that looked like "long press does nothing". */
                    if (!game_paused && s_billiards.state == BIL_CHARGING) {
                        if (bil_charge_tick(&s_billiards, dt)) {
                            s_billiards.need_redraw = true;
                        }
                    }
                }
                /* Redraw every frame while balls roll, while charging (the
                 * power bar must advance on each poll), and on any physics
                 * change such as ROLLING -> TURN_END. */
                if (s_billiards.state == BIL_ROLLING ||
                    s_billiards.state == BIL_CHARGING || bil_changed ||
                    (s_bil_rot_pending &&
                     (uint32_t)(now - s_bil_draw_at) >= BIL_DRAW_MS)) {
                    if (s_bil_rot_pending) {
                        s_bil_draw_at = now;
                        s_bil_rot_pending = false;
                    }
                    s_dirty = true;
                }
                if (s_billiards.state == BIL_TURN_END && host_or_single) {
                    if (s_bil_turn_end_at == 0U) {
                        s_bil_turn_end_at = now;
                    } else if ((uint32_t)(now - s_bil_turn_end_at) >= BIL_TURN_MS) {
                        s_bil_turn_end_at = 0U;
                        /* Chinese 8-ball: potting your own group keeps the
                         * turn (continue_turn).  Snooker keeps the original
                         * "scratch skips a turn" behaviour. */
                        uint8_t step;
                        if (s_billiards.rule == BIL_RULE_CHINESE8) {
                            step = s_billiards.continue_turn ? 0U : 1U;
                        } else {
                            step = s_billiards.scratch ? 2U : 1U;
                        }
                        if (s_billiards.player_count > 0U) {
                            s_billiards.current_player = (uint8_t)(
                                (s_billiards.current_player + step) % s_billiards.player_count);
                        }
                        s_billiards.state = BIL_READY;
                        s_dirty = true;
                        /* Hand the new turn to everyone. */
                        if (kg_mp_is_host() && s_bil_started) {
                            uint8_t buf[128];
                            uint16_t n = bil_serialize(&s_billiards, buf, sizeof(buf));
                            (void)kg_mp_send(KG_MP_EVT_STATE, buf, n);
                        }
                    }
                }
                /* Host: while balls roll, keep pushing authoritative snapshots
                 * so the guest's screen stays a faithful copy of ours.  Also
                 * send a slow heartbeat while READY so a lost one-shot turn
                 * snapshot cannot leave the guest believing it is still the
                 * other player's turn (its long-press would then be ignored). */
                bool snap_due = (uint32_t)(now - s_bil_state_tx_at) >= BIL_STATE_TX_MS;
                bool ready_beat = (s_billiards.state == BIL_READY) &&
                                  (uint32_t)(now - s_bil_state_tx_at) >= 200U;
                if (kg_mp_is_host() && s_bil_started &&
                    ((s_billiards.state == BIL_ROLLING && snap_due) || ready_beat)) {
                    s_bil_state_tx_at = now;
                    uint8_t buf[128];
                    uint16_t n = bil_serialize(&s_billiards, buf, sizeof(buf));
                    (void)kg_mp_send(KG_MP_EVT_STATE, buf, n);
                }
            }
            /* Periodically broadcast room advert / scan hello. */
            kg_mp_tick(now);
            kg_mp_msg_t msg;
            while (kg_mp_poll(&msg)) {
                if (msg.type == KG_MP_EVT_STATE && s_bil_ui == BIL_UI_PLAY &&
                    kg_mp_role() == KG_MP_PLAYING && !kg_mp_is_host()) {
                    /* Guest: the host snapshot is the truth for BALLS, TURN
                     * and GAME state -- but NOT for our local aiming session.
                     * Preserve the local aim (state + power + angle + charge)
                     * ONLY when the host is ALSO in a stable READY (it is our
                     * turn and nothing is rolling).  The previous version
                     * protected whenever WE were READY/CHARGING on our turn,
                     * which swallowed host ROLLING/OVER snapshots -> the two
                     * screens diverged (Chinese 8-ball was worst because the
                     * shooter often keeps the turn). */
                    bil_state_t host_state = (msg.payload_len >= 1U)
                        ? (bil_state_t)msg.payload[0] : s_billiards.state;

                    /* While our optimistic shot is in flight, ignore a host
                     * READY heartbeat: the host has not processed our INPUT
                     * yet, so accepting that READY would roll the balls back
                     * and re-show the aim guide.  Accept any non-READY state
                     * (host ack: ROLLING/TURN_END/OVER) or a timeout. */
                    if (s_bil_guest_fired) {
                        if (host_state != BIL_READY ||
                            (uint32_t)(now - s_bil_guest_fired_at) >= BIL_GUEST_FIRE_TIMEOUT_MS) {
                            s_bil_guest_fired = false;
                        } else {
                            continue; /* stale READY heartbeat: keep our roll */
                        }
                    }

                    bil_state_t saved_state = s_billiards.state;
                    uint8_t saved_power = s_billiards.power;
                    uint8_t saved_charge_acc = s_billiards.charge_accum;
                    uint16_t saved_angle = s_billiards.angle_deg;
                    /* Only protect local aim when host is genuinely idle. */
                    bool local_aim = (host_state == BIL_READY) &&
                                     (s_billiards.state == BIL_READY ||
                                      s_billiards.state == BIL_CHARGING) &&
                                     bil_local_seat() == s_billiards.current_player;
                    if (bil_deserialize(&s_billiards, msg.payload, msg.payload_len)) {
                        if (local_aim) {
                            s_billiards.state = saved_state;
                            s_billiards.power = saved_power;
                            s_billiards.charge_accum = saved_charge_acc;
                            s_billiards.angle_deg = saved_angle;
                        }
                        s_bil_turn_end_at = 0U;
                        s_dirty = true;
                    }
                } else if (msg.type == KG_MP_EVT_INPUT && s_bil_ui == BIL_UI_PLAY &&
                           kg_mp_is_host()) {
                    /* Guest asked to shoot.  Accept ONLY from the seat whose
                     * turn it is and only while READY; a stale/duplicate packet
                     * from the other player is ignored.  On acceptance the host
                     * re-shoots with the received angle+power and immediately
                     * broadcasts the authoritative table. */
                    uint8_t seat = kg_mp_index_of_id(msg.id);
                    bool turn_ok = (msg.payload_len >= 6U) &&
                                   (seat != 0xFFU) &&
                                   (seat == s_billiards.current_player) &&
                                   (msg.payload[5U] == s_billiards.current_player);
                    if (turn_ok && s_billiards.state == BIL_READY) {
                        s_billiards.angle_deg = (uint16_t)(msg.payload[0] |
                                                 ((uint16_t)msg.payload[1] << 8));
                        s_billiards.power = msg.payload[2];
                        if (bil_shoot(&s_billiards)) {
                            uint8_t buf[128];
                            uint16_t n = bil_serialize(&s_billiards, buf, sizeof(buf));
                            (void)kg_mp_send(KG_MP_EVT_STATE, buf, n);
                            s_dirty = true;
                        }
                    } else {
                        /* Rejected input: re-broadcast our state so the guest's
                         * optimistic shot is rolled back to the authoritative
                         * table immediately. */
                        uint8_t buf[128];
                        uint16_t n = bil_serialize(&s_billiards, buf, sizeof(buf));
                        (void)kg_mp_send(KG_MP_EVT_STATE, buf, n);
                    }
                } else if (msg.type == KG_MP_EVT_ROOM_FOUND && s_bil_ui == BIL_UI_SCAN) {
                    s_dirty = true; /* room list changed */
                } else if (msg.type == KG_MP_EVT_JOIN_REQ &&
                           (s_bil_ui == BIL_UI_HOST_WAIT ||
                            s_bil_ui == BIL_UI_GUEST_WAIT)) {
                    s_dirty = true; /* player count changed, redraw the list */
                } else if (msg.type == KG_MP_EVT_JOINED &&
                           s_bil_ui == BIL_UI_GUEST_WAIT) {
                    s_dirty = true; /* ACCEPT arrived: show the player list */
                } else if (msg.type == KG_MP_EVT_START &&
                           (s_bil_ui == BIL_UI_GUEST_WAIT ||
                            s_bil_ui == BIL_UI_PLAY)) {
                    /* Guest: the host started the game -> enter the table
                     * with the SAME rule the host picked.  START payload is
                     * now [game_id, rule]; only accept billiard rooms. */
                    if (msg.payload_len >= 1U &&
                        msg.payload[0] != KG_MP_GAME_BILLIARD) {
                        /* A chess room started: not for us. */
                    } else {
                        bil_rule_t rule = (msg.payload_len >= 2U &&
                                           msg.payload[1] == (uint8_t)BIL_RULE_CHINESE8)
                                              ? BIL_RULE_CHINESE8 : BIL_RULE_SNOOKER;
                        bil_start_from_host(rule);
                    }
                } else if (msg.type == KG_MP_EVT_LEAVE && s_bil_started &&
                           (s_bil_ui == BIL_UI_PLAY ||
                            s_bil_ui == BIL_UI_HOST_WAIT ||
                            s_bil_ui == BIL_UI_GUEST_WAIT)) {
                    /* The other player left the room/game.  Give clear feedback
                     * and drop back to the mode menu instead of sitting on a
                     * table that will never move again.  Ignore our own LEAVE
                     * (the module already filters self-broadcasts). */
                    bil_back_to_mode();
                    s_bil_peer_left_note = true;
                    s_bil_peer_left_at = now;
                    s_dirty = true;
                }
            }
        }

        /* Expire the "peer left" notice and repaint the mode menu once. */
        if (s_bil_peer_left_note &&
            (uint32_t)(now - s_bil_peer_left_at) >= BIL_PEER_NOTE_MS) {
            s_bil_peer_left_note = false;
            s_dirty = true;
        }

        static uint32_t s_last_sec = 0;
        uint32_t sec = (uint32_t)(now / 1000U);
        if (sec != s_last_sec) {
            s_last_sec = sec;
            s_dirty = true;
        }

        leds_update(now);

        /* While the Back-confirm popup is up the game screen is FROZEN: no
         * game redraw (billiards otherwise flushes just the table region on
         * top of the prompt band).  The popup itself is painted every frame
         * below; resolving it forces a full repaint of the game screen. */
        if (s_dirty && !game_paused) {
            s_dirty = false;
            if (s_screen == SCREEN_MENU) {
                draw_menu();
            } else if (s_screen == SCREEN_BRIDGE) {
                draw_bridge();
            } else if (s_screen == SCREEN_SETTING) {
                draw_setting();
            } else if (s_screen == SCREEN_BILLIARD) {
                draw_billiards();
            } else if (s_screen == SCREEN_GOMOKU || s_screen == SCREEN_XIANGQI) {
                draw_board();
            } else if (s_menu_sel == APP_TETRIS) {
                draw_tetris();
            } else if (s_menu_sel == APP_SNAKE) {
                draw_snake();
            } else if (s_menu_sel == APP_BREAKOUT) {
                draw_breakout_fast();
            } else {
                draw_2048();
            }
        }
        /* Back-confirm prompt is drawn on top of the current game screen and
         * refreshes itself while the 3s window is active. */
        if (s_back_confirm_at != 0U) draw_back_confirm();
        tal_system_sleep(POLL_INTERVAL_MS);
    }
}

static void app_thread(void *arg)
{
    (void)arg;
    user_main();
    tal_thread_delete(s_app_thread);
    s_app_thread = NULL;
}

void tuya_app_main(void)
{
    THREAD_CFG_T thread_cfg = {
        .stackDepth = APP_TASK_STACK_SIZE,
        .priority   = THREAD_PRIO_1,
        .thrdname   = "ki_game",
    };
    tal_thread_create_and_start(&s_app_thread, NULL, NULL, app_thread, NULL, &thread_cfg);
}
