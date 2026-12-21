/**
 * @file voice.h
 * @brief Hold-to-talk cloud dialogue via Tuya AI components (HOLD mode).
 *
 * Voice is always on once the cloud is online: AI init runs on a low-priority
 * background thread, so a long-press on the HOME page can talk immediately.
 * Long-press knob -> talk; release -> ASR -> LLM -> TTS reply over the speaker.
 */
#ifndef KI_GAME_VOICE_H
#define KI_GAME_VOICE_H

#include <stdbool.h>
#include <stdint.h>

#include "tuya_cloud_types.h"

typedef enum {
    VOICE_IDLE = 0,
    VOICE_INITIALIZING,
    VOICE_READY,
    VOICE_RECORDING,
    VOICE_UPLOADING,
    VOICE_THINKING,
    VOICE_SPEAKING,
    VOICE_ERROR,
} voice_state_t;

OPERATE_RET kg_voice_init(void);
/** Kept for source compatibility; the AI stack is no longer app-gated. */
void kg_voice_set_active(bool active);
bool kg_voice_is_active(void);
/** Bridge mode: ASR text only, no LLM/TTS (for typing into the PC). */
void kg_voice_set_bridge_mode(bool bridge);
bool kg_voice_is_bridge_mode(void);
/** Settings "语音模式": true = 仅识别 (no LLM/TTS), false = 对话. */
void kg_voice_set_asr_only(bool asr_only);
bool kg_voice_is_asr_only(void);
/** Chat volume 0-100 (get/set; set persists to KV via ai_chat_set_volume). */
int  kg_voice_get_volume(void);
void kg_voice_set_volume(int vol);
/** Call from main loop; pumps AI tasks once chat is ready. */
void kg_voice_poll(void);
/** Cloud (MQTT) came up: start the one-shot background init. */
void kg_voice_on_cloud_online(void);
/** Long-press knob edge: start / stop hold-to-talk (works on any screen). */
void kg_voice_on_press(void);
void kg_voice_on_release(void);
voice_state_t kg_voice_state(void);
/** true while ASR cloud client is ready. */
bool kg_voice_ready(void);
/** Last ASR result (what the user said), NUL-terminated. */
const char *kg_voice_last_text(void);
/** Last AI text reply (what the cloud said), NUL-terminated. */
const char *kg_voice_reply_text(void);

#endif /* KI_GAME_VOICE_H */
