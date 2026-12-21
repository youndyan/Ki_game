/**
 * @file kg_sfx.h
 * @brief Local game sound effects (short MP3 samples played through the
 *        existing AI audio player).  All games call kg_sfx_play() on key
 *        events; the module honours the settings-page SFX on/off switch and
 *        suppresses sounds while cloud voice chat is active.
 */
#ifndef KI_GAME_KG_SFX_H
#define KI_GAME_KG_SFX_H

#include <stdbool.h>

typedef enum {
    KG_SFX_MOVE = 0,   /* place a stone / select */
    KG_SFX_CAPTURE,    /* capture a piece */
    KG_SFX_CHECK,      /* check / important event */
    KG_SFX_WIN,        /* victory */
    KG_SFX_LOSE,       /* defeat */
    KG_SFX_SCORE,      /* score / line clear */
    KG_SFX_CLICK,      /* menu confirm */
    KG_SFX_COUNT,
} kg_sfx_id_t;

/** Load the SFX on/off switch from KV (call once at startup). */
void kg_sfx_init(void);
/** True when sound effects are enabled. */
bool kg_sfx_enabled(void);
/** Set the switch and persist it to KV. */
void kg_sfx_set_enabled(bool on);
/** Play an effect if enabled, voice is idle and not throttled. */
void kg_sfx_play(kg_sfx_id_t id);

#endif /* KI_GAME_KG_SFX_H */
