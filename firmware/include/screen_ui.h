#ifndef SCREEN_UI_H
#define SCREEN_UI_H

#include <stdint.h>
#include <stdbool.h>
#include "state_machine.h"

typedef enum {
  SCREEN_ICON_IDLE,
  SCREEN_ICON_LISTENING,
  SCREEN_ICON_THINKING,
  SCREEN_ICON_SPEAKING,
  SCREEN_ICON_ERROR
} screen_icon_t;

typedef enum {
  SCREEN_PROCESSING_TRANSCRIBING,
  SCREEN_PROCESSING_THINKING,
  SCREEN_PROCESSING_SYNTHESIZING,
} screen_processing_phase_t;

typedef struct {
  const char *title;
  const char *hint;
  uint16_t accent;
  screen_icon_t icon;
} screen_ui_view_t;

/* CoreS3 Lite landscape UI. Drawing and touch dispatch share these bounds. */
#define SCREEN_ACTION_X 52
#define SCREEN_ACTION_Y 174
#define SCREEN_ACTION_WIDTH 216
#define SCREEN_ACTION_HEIGHT 39
#define SCREEN_SETUP_X 194
#define SCREEN_SETUP_Y 2
#define SCREEN_SETUP_WIDTH 122
#define SCREEN_SETUP_HEIGHT 29

typedef enum {
  SCREEN_TOUCH_NONE,
  SCREEN_TOUCH_OTHER,
  SCREEN_TOUCH_ACTION,
  SCREEN_TOUCH_SETUP,
} screen_touch_area_t;

/* Capture the area at contact start. Dragging into another area has no effect. */
screen_touch_area_t screen_ui_touch_area(screen_touch_area_t previous, bool down,
                                         unsigned x, unsigned y);
const char *screen_ui_touch_action(state_t state, bool ready);

bool screen_ui_draw_setup(uint16_t *pixels, int width, int height, const char *ssid);

screen_ui_view_t screen_ui_view(state_t state);
screen_ui_view_t screen_ui_view_with_network(state_t state, screen_processing_phase_t phase,
                                             bool wifi_connected, bool vpn_ready);
screen_ui_view_t screen_ui_view_with_phase(state_t state,
                                           screen_processing_phase_t phase);

#endif
