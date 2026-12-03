#ifndef VOICE_BOARD_H
#define VOICE_BOARD_H

#include "screen_ui.h"
#include "voice_wifi_profiles.h"

void board_power_tick(bool busy, uint32_t now_ms, uint32_t timeout_ms);
bool board_wifi_start(const voice_wifi_profile_t profiles[VOICE_WIFI_PROFILE_COUNT]);
bool board_wifi_start_ap(void);
bool board_network_ready(void);
void board_log_memory(void);
void board_display_set_device_id(const char *device_id);
void board_display_update(state_t state, uint32_t now_ms, screen_processing_phase_t phase,
                          bool turn_ready);

#endif
