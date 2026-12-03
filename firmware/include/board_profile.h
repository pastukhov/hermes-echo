#ifndef VOICE_BOARD_PROFILE_H
#define VOICE_BOARD_PROFILE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef VOICE_BOARD_CORES3_LITE
#define BOARD_NAME "cores3-lite"
#define BOARD_MODEL "CoreS3 Lite"
#define BOARD_SETUP_PREFIX "Hermes-CoreS3-Setup"
#define BOARD_TOUCH_INPUT 1
#define SCREEN_W 320
#else
#define BOARD_NAME "sticks3"
#define BOARD_MODEL "StickS3"
#define BOARD_SETUP_PREFIX "Hermes-StickS3-Setup"
#define BOARD_TOUCH_INPUT 0
#define SCREEN_W 135
#endif
#define SCREEN_H 240

bool board_panel_init(void);
void board_panel_draw(const uint16_t *pixels);
bool board_setup_pressed(void);
void board_power_idle_tick(bool busy, bool setup_pressed, uint32_t now_ms, uint32_t timeout_ms);
void board_prepare_deep_sleep(void);
void board_stop_wifi_for_sleep(void);

#endif
