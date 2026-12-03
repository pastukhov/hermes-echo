#include "board_sticks3.h"
#include "board_profile.h"
#include "hardware.h"
#include "power_policy.h"
#include "screen_brightness.h"
#include "voice_settings.h"

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/rtc_io.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "sticks3";
static screen_brightness_t s_brightness;
static i2c_master_bus_handle_t s_power_bus;
static i2c_master_dev_handle_t s_pm1;
/* Hold peripheral outputs low while their power rail is off. */
static const gpio_num_t s_sleep_outputs[] = {
  BOARD_LCD_BL_GPIO, BOARD_LCD_RST_GPIO, BOARD_LCD_DC_GPIO,
  BOARD_LCD_CS_GPIO, BOARD_LCD_SCLK_GPIO, BOARD_LCD_MOSI_GPIO,
  BOARD_I2S_MCLK_GPIO, BOARD_I2S_BCLK_GPIO, BOARD_I2S_LRCK_GPIO,
  BOARD_I2S_DOUT_GPIO
};
static bool s_button_ready;
static spi_device_handle_t s_lcd;
static bool s_lcd_ready;

static esp_err_t pm_read(uint8_t reg, uint8_t *value) {
  if (!s_pm1) return ESP_ERR_INVALID_STATE;
  return i2c_master_transmit_receive(s_pm1, &reg, 1, value, 1, 200);
}
static esp_err_t pm_write(uint8_t reg, uint8_t value) {
  uint8_t bytes[] = {reg, value};
  if (!s_pm1) return ESP_ERR_INVALID_STATE;
  return i2c_master_transmit(s_pm1, bytes, sizeof(bytes), 200);
}
static esp_err_t pm_update(uint8_t reg, uint8_t mask, uint8_t value) {
  uint8_t old;
  esp_err_t err = pm_read(reg, &old);
  return err == ESP_OK ? pm_write(reg, (old & ~mask) | (value & mask)) : err;
}

i2c_master_bus_handle_t board_sticks3_i2c_bus(void) {
  if (!s_power_bus) {
    i2c_master_bus_config_t bc = {.i2c_port = I2C_NUM_0,
      .sda_io_num = BOARD_I2C_SDA_GPIO, .scl_io_num = BOARD_I2C_SCL_GPIO,
      .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7,
      .flags.enable_internal_pullup = true};
    if (i2c_new_master_bus(&bc, &s_power_bus) != ESP_OK) return NULL;
  }
  return s_power_bus;
}

static void init_m5pm1(void) {
  i2c_master_bus_handle_t bus = board_sticks3_i2c_bus();
  if (!bus) return;
  if (!s_pm1) {
    i2c_device_config_t dc = {.dev_addr_length = I2C_ADDR_BIT_LEN_7,
      .device_address = 0x6e, .scl_speed_hz = 100000};
    if (i2c_master_bus_add_device(bus, &dc, &s_pm1) != ESP_OK) return;
  }
  esp_err_t err = pm_write(0x09, 0); /* Disable PMIC I2C idle sleep. */
  if (err == ESP_OK) err = pm_update(0x06, 0x10, 0); /* LED low = off. */
  if (err == ESP_OK) err = pm_update(0x16, 0xf0, 0); /* GPIO2/3 normal GPIO. */
  if (err == ESP_OK) err = pm_update(0x13, 0x0c, 0); /* Push-pull. */
  if (err == ESP_OK) err = pm_update(0x10, 0x0c, 0x0c);
  if (err == ESP_OK) err = pm_update(0x11, 0x0c, 0x0c);
  if (err == ESP_OK) ESP_LOGI(TAG, "M5PM1 rails enabled; green LED off");
  else ESP_LOGE(TAG, "M5PM1 setup failed: %s", esp_err_to_name(err));
}

static void lcd_cmd(uint8_t cmd) {
  gpio_set_level(BOARD_LCD_DC_GPIO, 0);
  spi_transaction_t t = {.length = 8, .tx_buffer = &cmd};
  spi_device_polling_transmit(s_lcd, &t);
}
static void lcd_data(const uint8_t *data, size_t len) {
  gpio_set_level(BOARD_LCD_DC_GPIO, 1);
  spi_transaction_t t = {.length = len * 8, .tx_buffer = data};
  spi_device_polling_transmit(s_lcd, &t);
}
bool board_panel_init(void) {
  if (s_lcd_ready) return true;
  gpio_deep_sleep_hold_dis();
  for (size_t i = 0; i < sizeof(s_sleep_outputs) / sizeof(s_sleep_outputs[0]); ++i)
    gpio_hold_dis(s_sleep_outputs[i]);
  rtc_gpio_deinit(BOARD_KEY1_GPIO);
  rtc_gpio_deinit(BOARD_KEY2_GPIO);
  rtc_gpio_deinit(13);
  gpio_config_t keys = {.pin_bit_mask = (1ULL << BOARD_KEY1_GPIO) |
    (1ULL << BOARD_KEY2_GPIO), .mode = GPIO_MODE_INPUT,
    .pull_up_en = GPIO_PULLUP_ENABLE, .intr_type = GPIO_INTR_DISABLE};
  ESP_ERROR_CHECK(gpio_config(&keys));
  s_button_ready = true;
  ESP_LOGI(TAG, "Wake cause: %d", (int)esp_sleep_get_wakeup_cause());
  init_m5pm1();
  gpio_set_direction(BOARD_LCD_DC_GPIO, GPIO_MODE_OUTPUT);
  gpio_set_direction(BOARD_LCD_RST_GPIO, GPIO_MODE_OUTPUT);
  gpio_set_direction(BOARD_LCD_BL_GPIO, GPIO_MODE_OUTPUT);
  gpio_set_level(BOARD_LCD_RST_GPIO, 0); vTaskDelay(pdMS_TO_TICKS(20));
  gpio_set_level(BOARD_LCD_RST_GPIO, 1); vTaskDelay(pdMS_TO_TICKS(120));
  spi_bus_config_t bus = {.mosi_io_num = BOARD_LCD_MOSI_GPIO, .miso_io_num = -1,
                          .sclk_io_num = BOARD_LCD_SCLK_GPIO, .quadwp_io_num = -1,
                          .quadhd_io_num = -1, .max_transfer_sz = 270};
  spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO);
  spi_device_interface_config_t dev = {.clock_speed_hz = 40000000, .mode = 0,
                                       .spics_io_num = BOARD_LCD_CS_GPIO,
                                       .queue_size = 1};
  spi_bus_add_device(SPI3_HOST, &dev, &s_lcd);
  lcd_cmd(0x01); vTaskDelay(pdMS_TO_TICKS(120));
  lcd_cmd(0x11); vTaskDelay(pdMS_TO_TICKS(120));
  uint8_t colmod = 0x55; lcd_cmd(0x3A); lcd_data(&colmod, 1);
  uint8_t madctl = 0x00; lcd_cmd(0x36); lcd_data(&madctl, 1);
  lcd_cmd(0x21); /* M5StickS3 panel requires inversion. */
  lcd_cmd(0x29);
  ledc_timer_config_t timer = {
    .speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_10_BIT,
    .timer_num = LEDC_TIMER_0, .freq_hz = 5000, .clk_cfg = LEDC_AUTO_CLK,
  };
  ESP_ERROR_CHECK(ledc_timer_config(&timer));
  screen_brightness_restore(&s_brightness, voice_settings_load_brightness());
  unsigned percent = screen_brightness_percent(&s_brightness);
  ledc_channel_config_t backlight = {
    .gpio_num = BOARD_LCD_BL_GPIO, .speed_mode = LEDC_LOW_SPEED_MODE,
    .channel = LEDC_CHANNEL_0, .timer_sel = LEDC_TIMER_0,
    .duty = 1023 * percent / 100, .hpoint = 0,
  };
  ESP_ERROR_CHECK(ledc_channel_config(&backlight));
  ESP_LOGI(TAG, "Backlight PWM ready: %u%% (restored)", percent);
  s_lcd_ready = true;
  return true;
}
/* Called only by the main loop; never sleep during a voice worker. */
void board_power_idle_tick(bool busy, bool key2, uint32_t now_ms, uint32_t timeout_ms) {
  static power_policy_t policy;
  static uint32_t last_poll;
  static int last_source = -1;
  if (s_lcd_ready && screen_brightness_tick(&s_brightness, key2, now_ms)) {
    unsigned percent = screen_brightness_percent(&s_brightness);
    ESP_ERROR_CHECK(ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 1023 * percent / 100));
    ESP_ERROR_CHECK(ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0));
    esp_err_t saved = voice_settings_save_brightness((uint8_t)s_brightness.level);
    if (saved != ESP_OK) ESP_LOGE(TAG, "Cannot save backlight: %s", esp_err_to_name(saved));
    ESP_LOGI(TAG, "Backlight: %u%%; saved=%d", percent, saved == ESP_OK);
  }
  bool key_pressed = hw_button_raw() || key2;
  if (busy || key_pressed) power_policy_reset(&policy, now_ms);
  if ((uint32_t)(now_ms - last_poll) < 1000) return;
  last_poll = now_ms;
  uint8_t source = 0xff;
  bool valid = pm_read(0x04, &source) == ESP_OK;
  source &= 7;
  if (valid && source != last_source) {
    ESP_LOGI(TAG, "Power sources: 0x%02x (bit0=USB, bit1=external, bit2=battery)", source);
    last_source = source;
  }
  if (!power_policy_should_sleep(&policy, now_ms,
      valid && power_source_is_battery_only(source), busy || key_pressed, timeout_ms)) return;

  /* PMIC GPIO1 -> ESP GPIO13, active-low IRQ on external power insertion. */
  esp_err_t err = pm_write(0x43, 0x1f);
  if (err == ESP_OK) err = pm_write(0x45, 0x07);
  if (err == ESP_OK) err = pm_write(0x44, 0x3a); /* VIN / VINOUT insert only. */
  if (err == ESP_OK) err = pm_write(0x40, 0);
  if (err == ESP_OK) err = pm_write(0x41, 0);
  if (err == ESP_OK) err = pm_write(0x42, 0);
  if (err == ESP_OK) err = pm_update(0x13, 0x02, 0);
  if (err == ESP_OK) err = pm_update(0x10, 0x02, 0x02);
  if (err == ESP_OK) err = pm_update(0x16, 0x0c, 0x04);
  /* Recheck after arming IRQ: a cable may have arrived during setup. */
  if (err == ESP_OK) err = pm_read(0x04, &source);
  if (err != ESP_OK || !power_source_is_battery_only(source)) {
    ESP_LOGW(TAG, "Sleep deferred: power changed or PMIC read failed");
    power_policy_reset(&policy, now_ms);
    return;
  }
  const gpio_num_t wake_pins[] = {BOARD_KEY1_GPIO, BOARD_KEY2_GPIO, 13};
  for (size_t i = 0; i < sizeof(wake_pins) / sizeof(wake_pins[0]); ++i) {
    rtc_gpio_pullup_en(wake_pins[i]);
    rtc_gpio_pulldown_dis(wake_pins[i]);
  }
  err = esp_sleep_enable_ext1_wakeup_io((1ULL << BOARD_KEY1_GPIO) |
    (1ULL << BOARD_KEY2_GPIO) | (1ULL << 13), ESP_EXT1_WAKEUP_ANY_LOW);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Cannot arm sleep wakeup: %s", esp_err_to_name(err));
    power_policy_reset(&policy, now_ms);
    return;
  }
  ESP_LOGI(TAG, "Battery idle: entering deep sleep; wake by key or external power");
  (void)ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
  board_prepare_deep_sleep();
  /* Check power rail writes before shutting down networking/display. */
  err = pm_update(0x11, 0x0c, 0);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Sleep rail shutdown failed: %s", esp_err_to_name(err));
    (void)pm_update(0x11, 0x0c, 0x0c);
    power_policy_reset(&policy, now_ms);
    return;
  }
  for (size_t i = 0; i < sizeof(s_sleep_outputs) / sizeof(s_sleep_outputs[0]); ++i) {
    gpio_set_direction(s_sleep_outputs[i], GPIO_MODE_OUTPUT);
    gpio_set_level(s_sleep_outputs[i], 0);
    gpio_hold_en(s_sleep_outputs[i]);
  }
  gpio_deep_sleep_hold_en();
  board_stop_wifi_for_sleep();
  esp_deep_sleep_start();
}

void board_panel_draw(const uint16_t *pixels) {
  uint8_t row[SCREEN_W * 2];
  uint8_t area[4] = {0, 52, 0, 186};
  lcd_cmd(0x2A); lcd_data(area, sizeof(area));
  area[0] = 0; area[1] = 40; area[2] = 1; area[3] = 23;
  lcd_cmd(0x2B); lcd_data(area, sizeof(area)); lcd_cmd(0x2C);
  for (int y = 0; y < SCREEN_H; ++y) {
    for (int x = 0; x < SCREEN_W; ++x) {
      uint16_t c = pixels[y * SCREEN_W + x];
      row[x * 2] = (uint8_t)(c >> 8); row[x * 2 + 1] = (uint8_t)c;
    }
    lcd_data(row, sizeof(row));
  }
}

bool hw_button_raw(void) {
  if (!s_button_ready) {
    gpio_config_t cfg = {
      .pin_bit_mask = 1ULL << BOARD_BUTTON_PIN,
      .mode = GPIO_MODE_INPUT,
      .pull_up_en = GPIO_PULLUP_ENABLE,
      .pull_down_en = GPIO_PULLDOWN_DISABLE,
      .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&cfg);
    s_button_ready = true;
  }
  return gpio_get_level(BOARD_BUTTON_PIN) == 0;
}

bool board_setup_pressed(void) {
  return gpio_get_level(BOARD_KEY2_GPIO) == 0;
}
