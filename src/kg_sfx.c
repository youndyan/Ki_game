/**
 * @file kg_sfx.c
 * @brief Local game sound effects via the AI audio player.
 *
 * The T5AI speaker is an audio-codec PCM output shared with cloud TTS.  We
 * reuse ai_audio_play_data() to play short in-flash MP3 samples.  Sounds are
 * suppressed while a voice conversation is active (recording/uploading/
 * thinking/speaking) so a move never cuts off the assistant mid-sentence.
 */
#include "kg_sfx.h"
#include "voice.h"
#include "kg_sfx_data.h"
#include "kg_sfx_capture.h"

#include "ai_audio_player.h"
#include "tal_api.h"

#include <string.h>

static bool s_sfx_on = true;

/* Throttle: identical effects within this window are ignored (e.g. the AI
 * replying right after the player's move). */
#define KG_SFX_THROTTLE_MS 90U
static kg_sfx_id_t s_last_id = KG_SFX_COUNT;
static uint32_t    s_last_at = 0U;

void kg_sfx_init(void)
{
    uint8_t v = 1U;
    uint8_t *p = NULL;
    size_t len = 0U;
    if (tal_kv_get("kg_sfx_on", &p, &len) == OPRT_OK && p != NULL && len >= 1U) {
        v = p[0];
    }
    s_sfx_on = (v != 0U);
}

bool kg_sfx_enabled(void)
{
    return s_sfx_on;
}

void kg_sfx_set_enabled(bool on)
{
    s_sfx_on = on;
    uint8_t v = on ? 1U : 0U;
    (void)tal_kv_set("kg_sfx_on", &v, 1U);
}

void kg_sfx_play(kg_sfx_id_t id)
{
    if (!s_sfx_on || id >= KG_SFX_COUNT) return;

    uint32_t now = tal_system_get_millisecond();
    if (id == s_last_id && (uint32_t)(now - s_last_at) < KG_SFX_THROTTLE_MS) {
        return;
    }

    /* Only play while no cloud conversation is in progress. */
    voice_state_t st = kg_voice_state();
    if (st != VOICE_IDLE && st != VOICE_READY &&
        st != VOICE_INITIALIZING && st != VOICE_ERROR) {
        return;
    }

    const char *data = NULL;
    uint32_t   len = 0U;
    AI_AUDIO_CODEC_E fmt = AI_AUDIO_CODEC_MP3;
    switch (id) {
    case KG_SFX_MOVE:    data = media_src_short_select_tone;    len = sizeof(media_src_short_select_tone);    break;
    /* Capture: a short percussive wooden click (two impacts) instead of the
     * old bi-tone alert, which sounded like a system notification. */
    case KG_SFX_CAPTURE: data = media_src_capture_wav;           len = sizeof(media_src_capture_wav);
                         fmt = AI_AUDIO_CODEC_WAV; break;
    case KG_SFX_CHECK:   data = media_src_comfirm;              len = sizeof(media_src_comfirm);              break;
    case KG_SFX_WIN:     data = media_src_three_stage_up_tone;  len = sizeof(media_src_three_stage_up_tone);  break;
    case KG_SFX_LOSE:    data = media_src_downward_bi_tone;     len = sizeof(media_src_downward_bi_tone);     break;
    case KG_SFX_SCORE:   data = media_src_comfirm;              len = sizeof(media_src_comfirm);              break;
    case KG_SFX_CLICK:   data = media_src_short_select_tone;    len = sizeof(media_src_short_select_tone);    break;
    default: return;
    }
    if (data == NULL || len == 0U) return;

    s_last_id = id;
    s_last_at = now;
    (void)ai_audio_play_data(fmt, (uint8_t *)data, len);
}
