/**
 * @file voice.c
 * @brief Hold-to-talk cloud ASR via Tuya AI components (HOLD mode).
 *
 * Voice runs GLOBALLY: once the cloud is online the AI stack init runs on a
 * low-priority background thread (never the key callback / render thread),
 * so a long-press of the EC11 knob on ANY screen starts a conversation right
 * away -- no need to first enter the old "Voice Bridge" app.
 *
 * Long-press knob -> LISTEN (mic on); release -> UPLOAD -> ASR -> LLM ->
 * TTS reply played on the speaker. The HOLD mode state machine lives inside
 * the SDK; we only map its state-update events to our UI status and mirror
 * the texts to the frame buffer / uplink.
 */
#include "voice.h"

#include <string.h>
#include <stdint.h>

#include "ai_chat_main.h"
#include "ai_manage_mode.h"
#include "ai_user_event.h"
#include "ai_audio_input.h"
#include "ai_audio_player.h"
#include "tuya_ai_agent.h"
#include "tal_api.h"
#include "tal_event_info.h"

#include "provision.h"
#include "uplink.h"

OPERATE_RET ai_agent_init(void);          /* exported by ai_agent component */
OPERATE_RET board_register_hardware(void); /* exported by T5AI board package:
                                            * registers "audio_codec" needed
                                            * by ai_audio_input_init(). */

static volatile voice_state_t s_state = VOICE_IDLE;
static volatile bool s_chat_ready = false;
static volatile bool s_ai_client_ready = false;
static volatile bool s_bridge_mode = false; /* true = ASR text only, no LLM/TTS */
static volatile bool s_asr_only = false;    /* setting: no LLM/TTS anywhere */
static volatile bool s_initializing = false;
static volatile bool s_init_attempted = false; /* chat_init invoked once */
static volatile bool s_init_failed = false;    /* persistent result flag */
static THREAD_HANDLE s_init_thread = NULL;
static char s_last_text[513];   /* what the USER said (ASR) */
static char s_reply_text[513];  /* what the AI said (TTS text stream) */

/* SDK HOLD mode emits MODE_STATE_UPDATE with the state value in ->data.
 * Map it to our UI status so the screen follows LISTEN/UPLOAD/THINK/SPEAK. */
static voice_state_t map_mode_state(intptr_t st)
{
    voice_state_t mapped;

    switch ((AI_MODE_STATE_E)st) {
    case AI_MODE_STATE_LISTEN:  mapped = VOICE_RECORDING; break;
    case AI_MODE_STATE_UPLOAD:  mapped = VOICE_UPLOADING; break;
    case AI_MODE_STATE_THINK:   mapped = VOICE_THINKING;  break;
    case AI_MODE_STATE_SPEAK:   mapped = VOICE_SPEAKING;  break;
    case AI_MODE_STATE_IDLE:
    case AI_MODE_STATE_INIT:    mapped = s_chat_ready ? VOICE_READY : VOICE_IDLE; break;
    default:                    return s_state;
    }

    /* Bridge / "仅识别" mode: we CHAT_BREAK at ASR_OK, so no LLM/TTS runs.
     * The SDK HOLD state machine still advances to THINK (sometimes SPEAK)
     * but nothing drives it back to IDLE -> UI stuck on "思考" forever and
     * the chat bubble stays pinned. Collapse these post-ASR states to READY
     * in ASR-only modes. */
    if ((s_bridge_mode || s_asr_only) &&
        (mapped == VOICE_THINKING || mapped == VOICE_SPEAKING)) {
        mapped = s_chat_ready ? VOICE_READY : VOICE_IDLE;
    }
    return mapped;
}

static void on_ai_event(AI_NOTIFY_EVENT_T *event)
{
    if (event == NULL) {
        return;
    }
    if (event->type == AI_USER_EVT_MODE_STATE_UPDATE && event->data != NULL) {
        voice_state_t ns = map_mode_state((intptr_t)event->data);
        if (ns != s_state) {
            PR_NOTICE("kg voice: mode state -> %d", (int)ns);
            s_state = ns;
        }
        return;
    }
    if (event->type == AI_USER_EVT_ASR_OK && event->data != NULL) {
        AI_NOTIFY_TEXT_T *text = (AI_NOTIFY_TEXT_T *)event->data;
        if (text->data != NULL && text->datalen > 0) {
            PR_NOTICE("kg voice: ASR %.*s", (int)text->datalen, text->data);
            /* AI_NOTIFY_TEXT_T data may not be NUL-terminated; cache + uplink. */
            uint16_t n = text->datalen;
            if (n > sizeof(s_last_text) - 1) {
                n = sizeof(s_last_text) - 1;
            }
            memcpy(s_last_text, text->data, n);
            s_last_text[n] = '\0';
            /* Only the bridge app types words into the PC. On the menu / games
             * the user is just chatting with the board: show text locally but
             * NEVER paste into the PC input field. */
            if (s_bridge_mode) {
                kg_uplink_send_text(s_last_text); /* -> PC input field */
            }
        }
        kg_uplink_send_status("asr:ok");
        if (s_bridge_mode || s_asr_only) {
            /* Bridge app, or the "仅识别" setting: stop the cloud conversation
             * so no LLM reply / TTS plays. Only the bridge app types the words
             * into the PC; asr_only just shows them on screen. */
            s_reply_text[0] = '\0';
            tuya_ai_agent_event(AI_EVENT_CHAT_BREAK, 0);
            ai_audio_player_stop(AI_AUDIO_PLAYER_FG);
            /* Force our UI state out of the transient LISTEN/UPLOAD state.
             * Any later THINK/SPEAK MODE_STATE_UPDATE is also filtered by
             * map_mode_state() while in an ASR-only mode, so it cannot stick
             * on "思考" and pin the chat bubble. */
            s_state = s_chat_ready ? VOICE_READY : VOICE_IDLE;
            PR_NOTICE("kg voice: ASR only, chat broken");
        }
        return;
    } else if (event->type == AI_USER_EVT_ASR_EMPTY) {
        PR_NOTICE("kg voice: ASR empty");
        kg_uplink_send_status("empty");
        s_state = VOICE_READY;
    } else if (event->type == AI_USER_EVT_ASR_ERROR) {
        PR_NOTICE("kg voice: ASR error");
        kg_uplink_send_status("error");
        s_state = VOICE_READY;
    } else if (event->type == AI_USER_EVT_TEXT_STREAM_START) {
        if (s_bridge_mode || s_asr_only) {
            return; /* ignore AI reply in bridge / ASR-only mode */
        }
        s_reply_text[0] = '\0'; /* new AI reply begins */
    } else if (event->type == AI_USER_EVT_TEXT_STREAM_DATA && event->data != NULL) {
        if (s_bridge_mode || s_asr_only) {
            return;
        }
        AI_NOTIFY_TEXT_T *text = (AI_NOTIFY_TEXT_T *)event->data;
        if (text->data != NULL && text->datalen > 0) {
            size_t used = strlen(s_reply_text);
            size_t room = sizeof(s_reply_text) - 1 - used;
            uint16_t n = text->datalen;
            if (n > room) {
                n = (uint16_t)room;
            }
            memcpy(s_reply_text + used, text->data, n);
            s_reply_text[used + n] = '\0';
        }
    } else if (event->type == AI_USER_EVT_TEXT_STREAM_STOP) {
        if (s_bridge_mode || s_asr_only) {
            return;
        }
        PR_NOTICE("kg voice: AI reply: %s", s_reply_text);
        /* AI replies are shown on-screen only; never pasted to the PC. */
    }
}

static int on_ai_client_run(void *data)
{
    (void)data;
    s_ai_client_ready = true;
    if (s_state != VOICE_RECORDING && s_state != VOICE_UPLOADING &&
        s_state != VOICE_THINKING && s_state != VOICE_SPEAKING) {
        s_state = VOICE_READY;
    }
    PR_NOTICE("kg voice: AI cloud client ready");
    return 0;
}

/**
 * Background, low-priority one-shot init. ai_chat_init() is the single entry
 * point: it registers all chat modes, sets up audio, and subscribes
 * EVENT_MQTT_CONNECTED -> __ai_mqtt_connected_evt (which normally calls
 * ai_agent_init + ai_mode_init).
 *
 * IMPORTANT: tal_event_subscribe does NOT replay past events. We init only
 * AFTER MQTT is already online, so that internal event never fires. Therefore
 * we must bridge the gap ourselves -- but ONLY if ai_mode_init has not already
 * run (ai_mode_get_curr_mode() tells us). Calling ai_agent_init twice corrupts
 * ai_agent_ctx (it memsets on every call), so this guard is essential.
 */
static void ai_init_thread(void *arg)
{
    (void)arg;
    bool ok = true;
    char dbg[64];

    kg_uplink_send_status("init:start");
    AI_CHAT_MODE_CFG_T cfg = {
        .default_mode = AI_CHAT_MODE_HOLD,
        .default_vol  = 70, /* 0 mutes TTS: the cloud reply would be silent */
        .evt_cb       = on_ai_event,
    };
    OPERATE_RET rt = ai_chat_init(&cfg);
    snprintf(dbg, sizeof(dbg), "init:chat:%d", rt);
    kg_uplink_send_status(dbg);
    if (rt != OPRT_OK && rt != OPRT_COM_ERROR) {
        PR_ERR("kg voice: ai_chat_init failed: %d", rt);
        ok = false;
    } else {
        s_chat_ready = true;
        tal_event_subscribe(EVENT_AI_CLIENT_RUN, "kg_voice", on_ai_client_run, SUBSCRIBE_TYPE_NORMAL);
        /* ai_chat_init() loads volume from KV, which may still hold 0 from an
         * earlier firmware with default_vol=0 -- that mutes TTS completely.
         * Only repair the stale 0; never override a level the user saved in
         * the Settings app. */
        int vol = ai_chat_get_volume();
        if (vol <= 0) {
            OPERATE_RET vrt = ai_audio_player_set_vol(70);
            snprintf(dbg, sizeof(dbg), "init:vol0fix:%d", vrt);
            kg_uplink_send_status(dbg);
            PR_NOTICE("kg voice: repaired stale volume 0 -> 70 (rt=%d)", vrt);
        } else {
            snprintf(dbg, sizeof(dbg), "init:vol:%d", vol);
            kg_uplink_send_status(dbg);
            PR_NOTICE("kg voice: using saved volume %d", vol);
        }
    }

    if (ok) {
        AI_CHAT_MODE_E mode;
        OPERATE_RET mrt = ai_mode_get_curr_mode(&mode);
        snprintf(dbg, sizeof(dbg), "init:modechk:%d", mrt);
        kg_uplink_send_status(dbg);
        if (mrt != OPRT_OK) {
            /* Internal MQTT-connected event did not fire (late subscribe):
             * do what __ai_mqtt_connected_evt would have done, exactly once. */
            OPERATE_RET art = ai_agent_init();
            snprintf(dbg, sizeof(dbg), "init:agent:%d", art);
            kg_uplink_send_status(dbg);
            if (art != OPRT_OK) {
                PR_ERR("kg voice: ai_agent_init failed: %d", art);
                ok = false;
            } else {
                OPERATE_RET mirt = ai_mode_init(AI_CHAT_MODE_HOLD);
                snprintf(dbg, sizeof(dbg), "init:modeinit:%d", mirt);
                kg_uplink_send_status(dbg);
                if (mirt != OPRT_OK) {
                    PR_ERR("kg voice: ai_mode_init failed: %d", mirt);
                    ok = false;
                } else {
                    PR_NOTICE("kg voice: bridged late MQTT event (agent+mode init)");
                }
            }
        }
        snprintf(dbg, sizeof(dbg), "init:agentrdy:%d", tuya_ai_agent_is_ready());
        kg_uplink_send_status(dbg);
        if (tuya_ai_agent_is_ready()) {
            s_ai_client_ready = true;
        }
    }

    if (ok) {
        s_state = VOICE_READY;
        s_init_failed = false;
        kg_uplink_send_status("init:DONE");
        PR_NOTICE("kg voice: bridge initialized (HOLD mode)");
    } else {
        s_state = VOICE_ERROR;
        s_init_failed = true;
        kg_uplink_send_status("init:FAIL");
        PR_ERR("kg voice: bridge init FAILED");
    }
    s_initializing = false;
    tal_thread_delete(s_init_thread);
    s_init_thread = NULL;
}

static OPERATE_RET ensure_ready(void)
{
    if (s_chat_ready) {
        return OPRT_OK;
    }
    /* One-shot: never restart a failed/ongoing init. Retrying would call
     * ai_chat_init/ai_agent_init again and corrupt already-registered state,
     * which is exactly what caused the INIT FAILED <-> INITIALIZING loop. */
    if (s_init_attempted) {
        return s_init_failed ? OPRT_COM_ERROR : OPRT_RESOURCE_NOT_READY;
    }
    if (s_initializing) {
        return OPRT_RESOURCE_NOT_READY;
    }
    if (!kg_provision_online()) {
        return OPRT_RESOURCE_NOT_READY;
    }
    s_init_attempted = true;
    s_initializing = true;
    s_state = VOICE_INITIALIZING;
    /* THREAD_PRIO_3 (2) < game loop THREAD_PRIO_1 (4): init can never
     * preempt the UI, no matter how long the cloud/audio setup takes. */
    THREAD_CFG_T tcfg = {
        .stackDepth = 8U * 1024U,
        .priority   = THREAD_PRIO_3,
        .thrdname   = "kg_ai_init",
    };
    OPERATE_RET rt = tal_thread_create_and_start(&s_init_thread, NULL, NULL,
                                                  ai_init_thread, NULL, &tcfg);
    if (rt != OPRT_OK) {
        s_initializing = false;
        s_state = VOICE_ERROR;
    }
    return rt;
}

OPERATE_RET kg_voice_init(void)
{
    s_state = VOICE_IDLE;
    s_last_text[0] = '\0';
    s_reply_text[0] = '\0';

    /* Register board hardware first -- especially the "audio_codec" TDL
     * device. Without it ai_chat_init() -> ai_audio_input_init() fails with
     * tdl_audio_find() not found and the voice can never initialize.
     * Also registers the board button/LED on P29/P9 (unused here, harmless). */
    OPERATE_RET rt = board_register_hardware();
    if (rt != OPRT_OK) {
        PR_WARN("kg voice: board_register_hardware: %d", rt);
    }
    return OPRT_OK;
}

void kg_voice_on_cloud_online(void)
{
    /* Voice is global now: start the one-shot background init as soon as the
     * cloud comes up. The init thread runs at THREAD_PRIO_3 so it cannot
     * starve the render loop. One attempt only (ensure_ready enforces it). */
    if (!s_chat_ready && !s_init_attempted) {
        (void)ensure_ready();
    }
}

void kg_voice_set_active(bool active)
{
    (void)active; /* kept for source compatibility; no longer app-gated */
}

bool kg_voice_is_active(void)
{
    return s_chat_ready || s_initializing;
}

void kg_voice_poll(void)
{
    if (!s_chat_ready) {
        /* Only the FIRST attempt is allowed. If it already failed, stay in
         * VOICE_ERROR -- no per-frame retry, no INIT/ERROR flicker. */
        if (!s_init_attempted && kg_provision_online() && !s_initializing) {
            (void)ensure_ready();
        }
        return;
    }
    ai_mode_task_running(NULL);
}

void kg_voice_on_press(void)
{
    if (!s_chat_ready) {
        kg_uplink_send_status("not_ready");
        return;
    }
    if (!tuya_ai_agent_is_ready()) {
        kg_uplink_send_status("cloud_not_ready");
        return;
    }
    s_state = VOICE_RECORDING;
    ai_mode_handle_key(TDL_BUTTON_LONG_PRESS_START, NULL);
    ai_mode_task_running(NULL);
    kg_uplink_send_event(true);
    PR_NOTICE("kg voice: recording started");
}

void kg_voice_on_release(void)
{
    if (s_state != VOICE_RECORDING) {
        return;
    }
    s_state = VOICE_UPLOADING;
    ai_mode_handle_key(TDL_BUTTON_PRESS_UP, NULL);
    ai_mode_task_running(NULL);
    kg_uplink_send_event(false);
    PR_NOTICE("kg voice: recording stopped, uploading");
}

voice_state_t kg_voice_state(void)
{
    return s_state;
}

bool kg_voice_ready(void)
{
    return s_chat_ready && s_ai_client_ready;
}

const char *kg_voice_last_text(void)
{
    return s_last_text;
}

const char *kg_voice_reply_text(void)
{
    return s_reply_text;
}

void kg_voice_set_bridge_mode(bool bridge)
{
    s_bridge_mode = bridge;
    if (bridge) {
        s_reply_text[0] = '\0';
    } else {
        /* Leaving ASR-only mode: a late THINK/SPEAK update could otherwise
         * arrive after s_bridge_mode is cleared and stick the UI on "思考".
         * These states are impossible to reach legitimately in ASR-only mode,
         * so clear any leftover. */
        if (s_state == VOICE_THINKING || s_state == VOICE_SPEAKING) {
            s_state = s_chat_ready ? VOICE_READY : VOICE_IDLE;
        }
    }
    PR_NOTICE("kg voice: bridge mode = %d", bridge ? 1 : 0);
}

bool kg_voice_is_bridge_mode(void)
{
    return s_bridge_mode;
}

void kg_voice_set_asr_only(bool asr_only)
{
    s_asr_only = asr_only;
    if (asr_only && s_chat_ready) {
        s_reply_text[0] = '\0';
        tuya_ai_agent_event(AI_EVENT_CHAT_BREAK, 0);
        ai_audio_player_stop(AI_AUDIO_PLAYER_FG);
        s_state = s_chat_ready ? VOICE_READY : VOICE_IDLE;
    } else if (!asr_only &&
               (s_state == VOICE_THINKING || s_state == VOICE_SPEAKING)) {
        s_state = s_chat_ready ? VOICE_READY : VOICE_IDLE;
    }
    PR_NOTICE("kg voice: ASR-only = %d", asr_only ? 1 : 0);
}

bool kg_voice_is_asr_only(void)
{
    return s_asr_only;
}

int kg_voice_get_volume(void)
{
    return ai_chat_get_volume();
}

void kg_voice_set_volume(int vol)
{
    if (vol < 0) {
        vol = 0;
    } else if (vol > 100) {
        vol = 100;
    }
    /* ai_chat_set_volume applies to the player AND persists to KV, so the
     * level survives reboot (and overrides the stale volume=0 bug). */
    OPERATE_RET rt = ai_chat_set_volume(vol);
    PR_NOTICE("kg voice: set volume %d (rt=%d)", vol, rt);
}
