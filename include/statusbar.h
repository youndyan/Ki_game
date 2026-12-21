/**
 * @file statusbar.h
 * @brief Top status bar: centred local clock, battery percent + charging icon.
 */
#ifndef KI_GAME_STATUSBAR_H
#define KI_GAME_STATUSBAR_H

#include <stdbool.h>
#include <stdint.h>

#include "tuya_cloud_types.h"

#define SB_HEIGHT 28U

OPERATE_RET sb_init(void);
/** Draw the bar into the current frame buffer. Cheap; call every redraw. */
void sb_draw(void);
/** Periodic housekeeping: sample battery / second-tick. Call each loop. */
void sb_tick(uint32_t now_ms);
/** Set the left-side status chip (e.g. recording/cloud state). */
void sb_set_status(const char *text, uint16_t color);

#endif /* KI_GAME_STATUSBAR_H */
