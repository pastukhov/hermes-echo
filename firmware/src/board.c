#include "board.h"
#include "board_profile.h"
#include "hardware.h"
#include "audio_capture.h"
#include "audio_playback.h"
#include "screen_font.h"
#include "voice_config_httpd.h"
#include "voice_wifi_setup.h"
#include "voice_wireguard.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_event.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = BOARD_NAME;
static bool s_audio_ready;
static bool s_wifi_initialized;
static bool s_wifi_handlers_registered;
static _Atomic bool s_wifi_connected;
static voice_wifi_profile_t s_wifi_profiles[VOICE_WIFI_PROFILE_COUNT];
static voice_wifi_selector_t s_wifi_selector;
static _Atomic bool s_manual_setup;
static uint32_t s_wifi_started_ms;
static voice_wifi_setup_t s_wifi_setup;
static char s_setup_ssid[33];
static TaskHandle_t s_wifi_manager_task;
static esp_netif_t *s_wifi_sta_netif;
static esp_netif_t *s_wifi_ap_netif;
static uint16_t *s_screen;
static state_t s_screen_state = (state_t)-1;
static int s_screen_phase = -1;
static screen_processing_phase_t s_screen_processing_phase = SCREEN_PROCESSING_THINKING;
static bool s_screen_wifi;
static bool s_screen_setup;
static const char *s_screen_wg;
static bool s_screen_timing_reported;
static char s_screen_device_id[16];
static bool wifi_init_once(bool need_sta, bool need_ap);

static void wifi_event_handler(void *arg, esp_event_base_t base,
                               int32_t event_id, void *event_data) {
  (void)arg;
  if (base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
    ESP_LOGI(TAG, "Wi-Fi STA started");
  } else if (base == WIFI_EVENT && event_id == WIFI_EVENT_STA_CONNECTED) {
    /* Connection is usable only after DHCP reports an IP. */
  } else if (base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
    s_wifi_connected = false;
    ESP_LOGW(TAG, "Wi-Fi disconnected");
  } else if (base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
    const ip_event_got_ip_t *event = (const ip_event_got_ip_t *)event_data;
    s_wifi_connected = true;
    ESP_LOGI(TAG, "Wi-Fi got IP: " IPSTR, IP2STR(&event->ip_info.ip));
  }
}

static void wifi_manager(void *arg) {
  (void)arg;

  for (;;) {
    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
    voice_wifi_setup_set_connected(&s_wifi_setup, s_wifi_connected, now_ms);
    if (!s_manual_setup && voice_wifi_setup_should_stop_ap(&s_wifi_setup)) {
      esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
      if (err == ESP_OK) {
        voice_wifi_setup_set_ap_active(&s_wifi_setup, false);
        ESP_LOGI(TAG, "Home Wi-Fi connected; setup AP stopped");
      } else {
        ESP_LOGE(TAG, "Failed to stop setup AP: %s", esp_err_to_name(err));
      }
    } else if ((s_manual_setup && !s_wifi_setup.ap_active) ||
               voice_wifi_setup_should_start_ap(&s_wifi_setup, now_ms)) {
      esp_err_t err = esp_wifi_set_mode(WIFI_MODE_APSTA);
      if (err == ESP_OK) {
        voice_wifi_setup_set_ap_active(&s_wifi_setup, true);
        ESP_LOGI(TAG, "Setup AP started after Wi-Fi timeout: SSID=%s", s_setup_ssid);
        voice_config_httpd_setup_ap_started();
      } else {
        ESP_LOGE(TAG, "Failed to start setup AP: %s", esp_err_to_name(err));
      }
    }
    /* A scan owns the radio briefly; do not interrupt it with connect(). */
    if (!voice_config_httpd_wifi_scanning()) {
      int profile = voice_wifi_selector_tick(&s_wifi_selector, s_wifi_profiles,
                                             s_wifi_connected, now_ms);
      if (profile >= 0) {
        (void)esp_wifi_disconnect();
        wifi_config_t sta = {0};
        memcpy(sta.sta.ssid, s_wifi_profiles[profile].ssid, strlen(s_wifi_profiles[profile].ssid));
        memcpy(sta.sta.password, s_wifi_profiles[profile].password, strlen(s_wifi_profiles[profile].password));
        sta.sta.threshold.authmode = s_wifi_profiles[profile].password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
        esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &sta);
        if (err == ESP_OK) err = esp_wifi_connect();
        ESP_LOGI(TAG, "Wi-Fi profile %d: connection attempt (%s)", profile + 1, esp_err_to_name(err));
      }
    } else {
      s_wifi_selector.started_ms = now_ms;
    }
    vTaskDelay(pdMS_TO_TICKS(500));
  }
}

static bool wifi_start_with_setup(const voice_wifi_profile_t *profiles) {
  bool configured = profiles && voice_wifi_first_profile(profiles) >= 0;
  memset(s_wifi_profiles, 0, sizeof(s_wifi_profiles));
  if (profiles) memcpy(s_wifi_profiles, profiles, sizeof(s_wifi_profiles));
  voice_wifi_selector_init(&s_wifi_selector);
  if (!wifi_init_once(true, true)) return false;
  /* The application owns credentials in NVS; switching profiles must not
   * rewrite the Wi-Fi driver's flash storage on every attempt. */
  if (esp_wifi_set_storage(WIFI_STORAGE_RAM) != ESP_OK) return false;
  if (esp_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK) return false;
  uint8_t mac[6];
  if (esp_wifi_get_mac(WIFI_IF_STA, mac) != ESP_OK ||
      !voice_wifi_setup_ssid(s_setup_ssid, sizeof(s_setup_ssid), mac)) return false;
  wifi_config_t ap = {0};
  strncpy((char *)ap.ap.ssid, s_setup_ssid, sizeof(ap.ap.ssid) - 1);
  ap.ap.ssid_len = (uint8_t)strlen(s_setup_ssid);
  ap.ap.authmode = WIFI_AUTH_OPEN;
  ap.ap.max_connection = 4;
  /* Configure both interfaces before start; switch to STA-only before
   * broadcasting when saved credentials exist. */
  if (esp_wifi_set_config(WIFI_IF_AP, &ap) != ESP_OK) return false;
  if (configured && esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK) return false;
  s_wifi_started_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
  voice_wifi_setup_init(&s_wifi_setup, configured, s_wifi_started_ms);
  voice_wifi_setup_set_ap_active(&s_wifi_setup, !configured);
  s_wifi_connected = false;
  esp_err_t err = esp_wifi_start();
  if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return false;
  if (!s_wifi_manager_task &&
        xTaskCreate(wifi_manager, "wifi_manager", 4096, NULL, 4,
                    &s_wifi_manager_task) != pdPASS) return false;
  if (configured) {
    ESP_LOGI(TAG, "Wi-Fi STA started; setup AP will start after 60s if needed");
  } else {
    ESP_LOGI(TAG, "Setup AP started: SSID=%s, IP=192.168.4.1", s_setup_ssid);
  }
  return true;
}

static bool wifi_init_once(bool need_sta, bool need_ap) {
  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    if (nvs_flash_erase() != ESP_OK) return false;
    err = nvs_flash_init();
  }
  if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
    ESP_LOGE(TAG, "NVS init failed: %s", esp_err_to_name(err));
    return false;
  }
  err = esp_netif_init();
  if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return false;
  err = esp_event_loop_create_default();
  if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return false;
  if (need_sta && !s_wifi_sta_netif) {
    s_wifi_sta_netif = esp_netif_create_default_wifi_sta();
    if (!s_wifi_sta_netif) return false;
  }
  if (need_ap && !s_wifi_ap_netif) {
    s_wifi_ap_netif = esp_netif_create_default_wifi_ap();
    if (!s_wifi_ap_netif) return false;
  }
  if (!s_wifi_initialized) {
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    if (esp_wifi_init(&init) != ESP_OK) return false;
    s_wifi_initialized = true;
  }
  if (!s_wifi_handlers_registered) {
    if (esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                   &wifi_event_handler, NULL) != ESP_OK ||
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                   &wifi_event_handler, NULL) != ESP_OK) {
      return false;
    }
    s_wifi_handlers_registered = true;
  }
  return true;
}

/* Register definitions follow M5Unified/src/utility/power/M5PM1_Class.hpp.
 * PWR_SRC is a bitmap, despite the enum in the standalone M5PM1 driver. */
#define C_BG 0x0083
#define C_PANEL 0x08C5
#define C_MUTED 0x74B3
#define C_WHITE 0xEF9F
#define C_LINE 0x1988
#define C_CONNECTED 0x07E0


static void screen_pixel(int x, int y, uint16_t color) {
  if (!s_screen || x < 0 || x >= SCREEN_W || y < 0 || y >= SCREEN_H) return;
  s_screen[y * SCREEN_W + x] = color;
}

static void screen_rect(int x, int y, int w, int h, uint16_t color) {
  for (int py = y; py < y + h; ++py)
    for (int px = x; px < x + w; ++px) screen_pixel(px, py, color);
}

static void screen_circle(int cx, int cy, int radius, uint16_t color) {
  for (int y = -radius; y <= radius; ++y)
    for (int x = -radius; x <= radius; ++x)
      if (x * x + y * y <= radius * radius) screen_pixel(cx + x, cy + y, color);
}

static void screen_hint(const char *hint) {
  const char *newline = strchr(hint, '\n');
  if (!newline) {
    screen_font_draw_centered(s_screen, SCREEN_W, SCREEN_H, SCREEN_W / 2, 184,
                              SCREEN_FONT_HINT, hint, C_MUTED);
    return;
  }
  char first[48];
  size_t length = (size_t)(newline - hint);
  if (length >= sizeof(first)) return;
  memcpy(first, hint, length);
  first[length] = '\0';
  screen_font_draw_centered(s_screen, SCREEN_W, SCREEN_H, SCREEN_W / 2, 181,
                            SCREEN_FONT_HINT, first, C_MUTED);
  screen_font_draw_centered(s_screen, SCREEN_W, SCREEN_H, SCREEN_W / 2, 196,
                            SCREEN_FONT_HINT, newline + 1, C_MUTED);
}

static void screen_wifi_icon(bool connected) {
  uint16_t color = connected ? C_CONNECTED : C_MUTED;
  // Two circular arcs and a dot: connection status, not signal strength.
  for (int y = -12; y <= -3; ++y) {
    for (int x = -12; x <= 12; ++x) {
      int r2 = x * x + y * y;
      if (y <= -abs(x) && ((r2 >= 100 && r2 <= 144) ||
                           (r2 >= 25 && r2 <= 49)))
        screen_pixel(87 + x, 24 + y, color);
    }
  }
  screen_circle(87, 23, 1, color);
}

static void screen_wireguard_icon(const char *status, int phase) {
  uint16_t color = C_MUTED;
  if (strcmp(status, "connected") == 0) color = C_CONNECTED;
  else if (strcmp(status, "error") == 0 || strcmp(status, "subnet_conflict") == 0)
    color = 0xF800;
  else if (strcmp(status, "disabled") != 0 && strcmp(status, "paused_setup") != 0)
    color = (phase / 3) % 2 ? 0xFD20 : C_MUTED;
  screen_font_draw_centered(s_screen, SCREEN_W, SCREEN_H, 114, 13,
                            SCREEN_FONT_SMALL, "WG", color);
}

static void screen_draw_icon(screen_ui_view_t view, int phase) {
  const int cx = SCREEN_W / 2, cy = 104;
  screen_circle(cx, cy, 37, view.accent);
  screen_circle(cx, cy, 32, C_PANEL);
  switch (view.icon) {
    case SCREEN_ICON_LISTENING:
      screen_rect(cx - 3, cy - 17, 6, 24, C_WHITE);
      screen_circle(cx, cy - 17, 3, C_WHITE);
      screen_rect(cx - 9, cy + 3, 3, 8, C_WHITE);
      screen_rect(cx + 6, cy + 3, 3, 8, C_WHITE);
      screen_rect(cx - 9, cy + 9, 18, 3, C_WHITE);
      screen_rect(cx - 1, cy + 12, 3, 6, C_WHITE);
      screen_rect(cx - 7, cy + 17, 15, 3, C_WHITE);
      break;
    case SCREEN_ICON_THINKING:
      for (int i = 0; i < 8; ++i) {
        int dot = (i + phase) & 7;
        static const int dx[8] = {0,18,26,18,0,-18,-26,-18};
        static const int dy[8] = {-26,-18,0,18,26,18,0,-18};
        screen_circle(cx + dx[i], cy + dy[i], dot == 0 ? 5 : 3, dot < 3 ? view.accent : C_MUTED);
      }
      break;
    case SCREEN_ICON_SPEAKING:
      for (int i = 0; i < 7; ++i) {
        int h = 8 + ((i * 7 + phase * 5) % 19);
        screen_rect(cx - 22 + i * 7, cy - h / 2, 4, h, C_WHITE);
      }
      break;
    case SCREEN_ICON_ERROR:
      screen_rect(cx - 3, cy - 19, 6, 25, C_WHITE);
      screen_circle(cx, cy + 14, 4, C_WHITE);
      break;
    case SCREEN_ICON_IDLE:
    default:
      screen_circle(cx, cy, 17, view.accent);
      screen_circle(cx, cy, 12, C_PANEL);
      screen_circle(cx, cy, 6, view.accent);
      screen_circle(cx - 23, cy, 3, C_WHITE);
      screen_circle(cx + 23, cy, 3, C_WHITE);
      break;
  }
}

void board_display_set_device_id(const char *device_id) {
  snprintf(s_screen_device_id, sizeof(s_screen_device_id), "ID %s",
           device_id ? device_id : "");
  s_screen_state = (state_t)-1;
}

static bool board_setup_visible(void) {
  wifi_mode_t mode = WIFI_MODE_NULL;
  return esp_wifi_get_mode(&mode) == ESP_OK &&
         (mode == WIFI_MODE_AP || mode == WIFI_MODE_APSTA);
}

void board_power_tick(bool busy, uint32_t now_ms, uint32_t timeout_ms) {
  static voice_wifi_portal_t portal;
  bool setup_pressed = board_setup_pressed();
  if (BOARD_TOUCH_INPUT) {
    static bool setup_contact_blocked;
    setup_contact_blocked = setup_pressed && (busy || setup_contact_blocked);
    setup_pressed &= !setup_contact_blocked;
  }
  s_manual_setup = voice_wifi_portal_tick(&portal, setup_pressed, busy, now_ms);
  busy |= s_manual_setup || voice_wifi_search_grace(s_wifi_connected, s_wifi_started_ms, now_ms);
  board_power_idle_tick(busy, setup_pressed, now_ms, timeout_ms);
}

void board_prepare_deep_sleep(void) {
  if (s_audio_ready) {
    audio_capture_deinit();
    s_audio_ready = false;
  }
}

void board_stop_wifi_for_sleep(void) {
  if (s_wifi_manager_task) vTaskSuspend(s_wifi_manager_task);
  if (s_wifi_initialized) (void)esp_wifi_stop();
}

void board_display_update(state_t state, uint32_t now_ms,
                                 screen_processing_phase_t processing_phase, bool turn_ready) {
  int phase = (int)(now_ms / 180U);
  const char *wg_status = voice_wireguard_status();
  bool setup = board_setup_visible();
  bool animate = !BOARD_TOUCH_INPUT || (!setup &&
      (state == STATE_PROCESSING || state == STATE_PLAYING ||
       (!voice_wireguard_ready() && s_wifi_connected)));
  if (state == s_screen_state && (!animate || phase == s_screen_phase) &&
      processing_phase == s_screen_processing_phase &&
      s_wifi_connected == s_screen_wifi && wg_status == s_screen_wg &&
      setup == s_screen_setup) return;
  if (!s_screen) s_screen = heap_caps_malloc(SCREEN_W * SCREEN_H * sizeof(*s_screen), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!s_screen) s_screen = heap_caps_malloc(SCREEN_W * SCREEN_H * sizeof(*s_screen), MALLOC_CAP_8BIT);
  if (!s_screen) return;
  if (!board_panel_init()) return;
  screen_ui_view_t view = screen_ui_view_with_network(state, processing_phase,
                                                        s_wifi_connected, voice_wireguard_ready());
  if (BOARD_TOUCH_INPUT && state == STATE_IDLE && !turn_ready && s_wifi_connected)
    view = (screen_ui_view_t){"НАСТРОЙКА", "УКАЖИТЕ ШЛЮЗ И ТОКЕН",
                            0xF5A8, SCREEN_ICON_IDLE};
  for (int i = 0; i < SCREEN_W * SCREEN_H; ++i) s_screen[i] = C_BG;
  screen_font_draw_centered(s_screen, SCREEN_W, SCREEN_H, 42, 13,
                            SCREEN_FONT_SMALL, "ГЕРМЕС", C_WHITE);
  screen_wifi_icon(s_wifi_connected);
  screen_wireguard_icon(wg_status, phase);
  screen_rect(10, 32, SCREEN_W - 20, 1, C_LINE);
  if (BOARD_TOUCH_INPUT && (state == STATE_IDLE || state == STATE_ERROR)) {
    screen_rect(SCREEN_SETUP_X, SCREEN_SETUP_Y, SCREEN_SETUP_WIDTH,
                SCREEN_SETUP_HEIGHT, C_PANEL);
    screen_font_draw_centered(s_screen, SCREEN_W, SCREEN_H, 255, 13,
                              SCREEN_FONT_SMALL, "НАСТРОЙКИ", C_WHITE);
  }
  if (setup && (state == STATE_IDLE || state == STATE_BOOT)) {
    screen_ui_draw_setup(s_screen, SCREEN_W, SCREEN_H, s_setup_ssid);
    if (BOARD_TOUCH_INPUT) {
      screen_font_draw_centered(s_screen, SCREEN_W, SCREEN_H, SCREEN_W / 2,
                                222, SCREEN_FONT_SMALL, s_setup_ssid, C_WHITE);
      screen_font_draw_centered(s_screen, SCREEN_W, SCREEN_H, 263,
                                195, SCREEN_FONT_SMALL, s_screen_device_id, C_MUTED);
    }
  } else {
    screen_draw_icon(view, phase);
    screen_font_draw_centered(s_screen, SCREEN_W, SCREEN_H, SCREEN_W / 2, 155,
                              SCREEN_FONT_TITLE, view.title, C_WHITE);
    if (BOARD_TOUCH_INPUT) {
      const char *action = screen_ui_touch_action(state, turn_ready && board_network_ready());
      if (action) {
        screen_rect(SCREEN_ACTION_X, SCREEN_ACTION_Y, SCREEN_ACTION_WIDTH,
                    SCREEN_ACTION_HEIGHT, view.accent);
        screen_font_draw_centered(s_screen, SCREEN_W, SCREEN_H, SCREEN_W / 2,
                                  184, SCREEN_FONT_HINT, action, C_BG);
      } else if (state != STATE_PLAYING) {
        screen_hint(view.hint);
      }
    } else {
      screen_hint(view.hint);
    }
  }
  screen_rect(SCREEN_W / 2 - 22, 216, 45, 1, C_LINE);
  if (!(BOARD_TOUCH_INPUT && setup && (state == STATE_IDLE || state == STATE_BOOT)))
    screen_font_draw_centered(s_screen, SCREEN_W, SCREEN_H, SCREEN_W / 2, 222,
                            SCREEN_FONT_SMALL,
                            s_screen_device_id[0] ? s_screen_device_id : "ГЕРМЕС", C_MUTED);
  int64_t render_start_us = esp_timer_get_time();
  board_panel_draw(s_screen);
  if (!s_screen_timing_reported) {
    ESP_LOGI(TAG, "status screen full-frame time: %lld ms",
             (long long)((esp_timer_get_time() - render_start_us) / 1000));
    s_screen_timing_reported = true;
  }
  s_screen_state = state;
  s_screen_phase = phase;
  s_screen_processing_phase = processing_phase;
  s_screen_wifi = s_wifi_connected;
  s_screen_wg = wg_status;
  s_screen_setup = setup;
}

void board_log_memory(void) {
  uint32_t flash = 0;
  if (esp_flash_get_size(NULL, &flash) == ESP_OK) {
    ESP_LOGI(TAG, "Flash detected: %u bytes", (unsigned)flash);
  }
  ESP_LOGI(TAG, "PSRAM total: %u bytes", (unsigned)heap_caps_get_total_size(MALLOC_CAP_SPIRAM));
}

bool board_wifi_start(const voice_wifi_profile_t profiles[VOICE_WIFI_PROFILE_COUNT]) {
  if (!profiles || voice_wifi_first_profile(profiles) < 0) return false;
  return wifi_start_with_setup(profiles);
}

bool board_wifi_start_ap(void) {
  return wifi_start_with_setup(NULL);
}

uint32_t hw_clock_ms(void) {
  return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

bool hw_report_error(const char *what) {
  ESP_LOGE(TAG, "hardware error: %s", what ? what : "(null)");
  return false;
}

static void ensure_audio(void) {
  if (s_audio_ready) return;
  const audio_capture_config_t cap = {
    .sample_rate = 16000, .bits_per_sample = 16, .channel_count = 1,
    .buffer_frame_size = 512, .queue_size = 8
  };
  const audio_playback_config_t play = {
    .sample_rate = 24000, .bits_per_sample = 16, .channel_count = 1,
    .buffer_frame_size = 512, .queue_size = 8
  };
  if (audio_capture_init(&cap) != ESP_OK ||
      audio_playback_init(&play) != ESP_OK) {
    ESP_LOGE(TAG, "audio init failed");
    return;
  }
  s_audio_ready = true;
}

void hw_audio_capture_start(void) {
  ensure_audio();
  (void)audio_capture_start();
}
void hw_audio_capture_stop(void) { (void)audio_capture_stop(); }
size_t hw_audio_capture_read(uint8_t *buf, size_t max_len) {
  return audio_capture_read(buf, max_len, 0);
}
void hw_audio_playback_start(const void *data, size_t size) {
  (void)data; (void)size;
  ensure_audio();
  (void)audio_playback_start();
}
void hw_audio_playback_stop(void) { (void)audio_playback_stop(); }
size_t hw_audio_playback_write(const uint8_t *buf, size_t size) {
  return audio_playback_write(buf, size, 1000) == ESP_OK ? size : 0;
}
bool hw_audio_playback_drained(void) {
  return audio_playback_get_buffer_level() == 0;
}


bool board_network_ready(void) {
  if (!s_wifi_connected || !voice_wireguard_ready()) return false;
  return !BOARD_TOUCH_INPUT || !board_setup_visible();
}
