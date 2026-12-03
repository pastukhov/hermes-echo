#include "board_cores3_lite.h"
#include "board_profile.h"
#include "hardware.h"
#include "power_policy.h"
#include "screen_brightness.h"
#include "screen_ui.h"
#include "voice_settings.h"

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define LCD_CS GPIO_NUM_3
#define LCD_DC GPIO_NUM_35
#define LCD_SCLK GPIO_NUM_36
#define LCD_MOSI GPIO_NUM_37
#define LCD_RESET (1u << 1)  /* AW9523 P1.1 */
#define TOUCH_RESET (1u << 0) /* AW9523 P0.0 */
#define AMP_RESET (1u << 2)   /* AW9523 P0.2 */
#define IO_P0 0x02
#define IO_P1 0x03
#define IO_CFG0 0x04
#define IO_CFG1 0x05
#define AXP_LDO_ENABLE 0x90
#define AXP_BACKLIGHT (1u << 7)
#define AXP_VBUS_GOOD (1u << 5)
#define AXP_BATTERY_PRESENT (1u << 3)

static const char *TAG = BOARD_NAME;
static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_axp;
static i2c_master_dev_handle_t s_expander;
static i2c_master_dev_handle_t s_touch;
static spi_device_handle_t s_lcd;
static bool s_board_ready;
static bool s_panel_ready;
static bool s_backlight_on;
static screen_brightness_t s_brightness;
static screen_touch_area_t s_contact;

static esp_err_t read_reg(i2c_master_dev_handle_t dev, uint8_t reg,
                          uint8_t *value, size_t size) {
  return i2c_master_transmit_receive(dev, &reg, 1, value, size, 15);
}

static esp_err_t write_reg(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t value) {
  const uint8_t bytes[] = {reg, value};
  return i2c_master_transmit(dev, bytes, sizeof(bytes), 15);
}

static esp_err_t update_reg(i2c_master_dev_handle_t dev, uint8_t reg,
                            uint8_t mask, uint8_t value) {
  uint8_t old;
  esp_err_t err = read_reg(dev, reg, &old, 1);
  if (err != ESP_OK) return err;
  uint8_t updated = (old & ~mask) | (value & mask);
  return updated == old ? ESP_OK : write_reg(dev, reg, updated);
}

static esp_err_t add_device(uint8_t address, uint32_t clock_hz, i2c_master_dev_handle_t *dev) {
  if (*dev) return ESP_OK;
  const i2c_device_config_t cfg = {
    .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = address, .scl_speed_hz = clock_hz,
  };
  return i2c_master_bus_add_device(s_bus, &cfg, dev);
}

static esp_err_t core_init(void) {
  if (s_board_ready) return ESP_OK;
  if (!s_bus) {
    const i2c_master_bus_config_t bus = {
      .i2c_port = I2C_NUM_1, .sda_io_num = GPIO_NUM_12, .scl_io_num = GPIO_NUM_11,
      .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7,
      .flags.enable_internal_pullup = true,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus, &s_bus), TAG, "internal I2C");
  }
  ESP_RETURN_ON_ERROR(add_device(0x34, 400000, &s_axp), TAG, "AXP2101");
  ESP_RETURN_ON_ERROR(add_device(0x58, 400000, &s_expander), TAG, "AW9523");
  ESP_RETURN_ON_ERROR(add_device(0x38, 100000, &s_touch), TAG, "FT6336");

  /* Keep the same charger voltage and TS-pin mode as the CoreS3 vendor BSP.
   * TS reads VBUS on this board rather than a cell thermistor. */
  ESP_RETURN_ON_ERROR(write_reg(s_axp, 0x64, 3), TAG, "4.2 V charger target");
  ESP_RETURN_ON_ERROR(update_reg(s_axp, 0x50, 0x10, 0x10), TAG, "charger TS input");
  ESP_RETURN_ON_ERROR(update_reg(s_expander, 0x11, 0x10, 0x10), TAG, "expander push-pull");
  ESP_RETURN_ON_ERROR(update_reg(s_expander, IO_P0, TOUCH_RESET | AMP_RESET, 0),
                      TAG, "assert touch/amp reset");
  ESP_RETURN_ON_ERROR(update_reg(s_expander, IO_P1, LCD_RESET, 0), TAG, "assert LCD reset");
  ESP_RETURN_ON_ERROR(update_reg(s_expander, IO_CFG0, TOUCH_RESET | AMP_RESET, 0),
                      TAG, "touch/amp reset outputs");
  ESP_RETURN_ON_ERROR(update_reg(s_expander, IO_CFG1, LCD_RESET, 0), TAG, "LCD reset output");
  ESP_RETURN_ON_ERROR(write_reg(s_axp, 0x92, 13), TAG, "AW88298 1.8 V");
  ESP_RETURN_ON_ERROR(write_reg(s_axp, 0x93, 28), TAG, "ES7210 3.3 V");
  ESP_RETURN_ON_ERROR(update_reg(s_axp, AXP_LDO_ENABLE, 0x03, 0x03), TAG, "enable codec rails");
  vTaskDelay(pdMS_TO_TICKS(20));
  ESP_RETURN_ON_ERROR(update_reg(s_expander, IO_P0, TOUCH_RESET | AMP_RESET,
                                  TOUCH_RESET | AMP_RESET), TAG, "release touch/amp reset");
  ESP_RETURN_ON_ERROR(update_reg(s_expander, IO_P1, LCD_RESET, LCD_RESET), TAG, "release LCD reset");
  vTaskDelay(pdMS_TO_TICKS(300));
  s_board_ready = true;
  return ESP_OK;
}

i2c_master_bus_handle_t board_cores3_lite_audio_bus(void) {
  return core_init() == ESP_OK ? s_bus : NULL;
}

static esp_err_t lcd_transfer(bool data, const void *bytes, size_t size) {
  gpio_set_level(LCD_DC, data);
  spi_transaction_t t = {.length = size * 8, .tx_buffer = bytes};
  return spi_device_polling_transmit(s_lcd, &t);
}

static void lcd_select(bool selected) {
  /* GPIO35 doubles as SD-card MISO, so it only drives D/C while LCD CS is low. */
  if (selected) {
    gpio_set_level(LCD_CS, 0);
    gpio_set_direction(LCD_DC, GPIO_MODE_OUTPUT);
  } else {
    gpio_set_direction(LCD_DC, GPIO_MODE_INPUT);
    gpio_set_level(LCD_CS, 1);
  }
}

static esp_err_t lcd_command(uint8_t op, const uint8_t *args, size_t size) {
  lcd_select(true);
  esp_err_t err = lcd_transfer(false, &op, 1);
  if (err == ESP_OK && size) err = lcd_transfer(true, args, size);
  lcd_select(false);
  return err;
}

typedef struct {
  uint8_t op;
  uint8_t size;
  uint8_t args[15];
} lcd_command_t;

/* Panel vendor register values from the ILI9342C and ILI9342E M5GFX profiles. */
static const lcd_command_t init_ili9342c[] = {
  {0xc8, 3, {0xff, 0x93, 0x42}}, {0xc0, 2, {0x12, 0x12}},
  {0xc1, 1, {0x03}}, {0xc5, 1, {0xf2}}, {0xb0, 1, {0xe0}},
  {0xf6, 3, {0x01, 0x00, 0x00}}, {0xb6, 4, {0x08, 0x82, 0x1d, 0x04}},
  {0xe0, 15, {0x00, 0x0c, 0x11, 0x04, 0x11, 0x08, 0x37, 0x89, 0x4c, 0x06, 0x0c, 0x0a, 0x2e, 0x34, 0x0f}},
  {0xe1, 15, {0x00, 0x0b, 0x11, 0x05, 0x13, 0x09, 0x33, 0x67, 0x48, 0x07, 0x0e, 0x0b, 0x2e, 0x33, 0x0f}},
};

static const lcd_command_t init_ili9342e[] = {
  {0xdd, 1, {0x01}}, {0xd5, 1, {0x00}}, {0xb1, 1, {0x22}},
  {0xc8, 1, {0x38}}, {0xcb, 1, {0x1c}}, {0xc9, 1, {0x1a}},
  {0xca, 1, {0x1a}}, {0xb7, 4, {0x5a, 0x41, 0x11, 0x19}},
  {0xe4, 15, {0x04, 0x08, 0x11, 0x06, 0x12, 0x07, 0x3a, 0x76, 0x47, 0x07, 0x0f, 0x0a, 0x11, 0x19, 0x05}},
  {0xe5, 15, {0x02, 0x03, 0x07, 0x06, 0x12, 0x07, 0x36, 0x5f, 0x48, 0x06, 0x10, 0x0c, 0x16, 0x14, 0x09}},
};

static esp_err_t set_backlight(bool on) {
  if (on) {
    unsigned level = screen_brightness_percent(&s_brightness);
    ESP_RETURN_ON_ERROR(write_reg(s_axp, 0x99, 20 + 8 * level / 100),
                        TAG, "set backlight voltage");
  }
  esp_err_t err = update_reg(s_axp, AXP_LDO_ENABLE, AXP_BACKLIGHT, on ? AXP_BACKLIGHT : 0);
  if (err == ESP_OK) s_backlight_on = on;
  return err;
}

/* Use the BSP's 100 kHz probe and allow time for touch firmware startup. */
static uint8_t touch_firmware_version(void) {
  const uint8_t mode[] = {0, 0};
  const uint8_t firmware_reg = 0xa6;
  uint8_t version = 0;
  for (int attempt = 0; attempt < 5; ++attempt) {
    if (i2c_master_transmit(s_touch, mode, sizeof(mode), 100) == ESP_OK &&
        i2c_master_transmit_receive(s_touch, &firmware_reg, 1, &version, 1, 100) == ESP_OK &&
        (version == 0x10 || version == 0x12))
      return version;
    vTaskDelay(pdMS_TO_TICKS(20));
  }
  ESP_LOGW(TAG, "Unrecognized touch firmware 0x%02x, using ILI9342C", version);
  return 0;
}

static esp_err_t panel_init(void) {
  ESP_RETURN_ON_ERROR(core_init(), TAG, "board power");
  if (!s_lcd) {
    gpio_set_direction(LCD_CS, GPIO_MODE_OUTPUT);
    lcd_select(false);
    const spi_bus_config_t bus = {
      .mosi_io_num = LCD_MOSI, .miso_io_num = -1, .sclk_io_num = LCD_SCLK,
      .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = SCREEN_W * 2,
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO), TAG, "LCD SPI bus");
    const spi_device_interface_config_t dev = {
      .clock_speed_hz = 40000000, .mode = 0, .spics_io_num = -1, .queue_size = 1,
    };
    esp_err_t err = spi_bus_add_device(SPI3_HOST, &dev, &s_lcd);
    if (err != ESP_OK) {
      spi_bus_free(SPI3_HOST);
      return err;
    }
  }

  uint8_t touch_firmware = touch_firmware_version();
  bool panel_e = touch_firmware == 0x12;
  const lcd_command_t *commands = panel_e ? init_ili9342e : init_ili9342c;
  size_t count = panel_e ? sizeof(init_ili9342e) / sizeof(*commands) :
                           sizeof(init_ili9342c) / sizeof(*commands);
  ESP_RETURN_ON_ERROR(lcd_command(0x01, NULL, 0), TAG, "LCD software reset");
  vTaskDelay(pdMS_TO_TICKS(120));
  for (size_t i = 0; i < count; ++i)
    ESP_RETURN_ON_ERROR(lcd_command(commands[i].op, commands[i].args, commands[i].size),
                        TAG, "LCD init register");
  ESP_RETURN_ON_ERROR(lcd_command(0x3a, (uint8_t[]){0x55}, 1), TAG, "LCD RGB565");
  ESP_RETURN_ON_ERROR(lcd_command(0x36, (uint8_t[]){0x08}, 1), TAG, "LCD landscape BGR");
  ESP_RETURN_ON_ERROR(lcd_command(0x21, NULL, 0), TAG, "LCD inversion");
  ESP_RETURN_ON_ERROR(lcd_command(0x11, NULL, 0), TAG, "LCD sleep exit");
  vTaskDelay(pdMS_TO_TICKS(120));
  ESP_RETURN_ON_ERROR(lcd_command(0x29, NULL, 0), TAG, "LCD on");
  screen_brightness_restore(&s_brightness, voice_settings_load_brightness());
  ESP_LOGI(TAG, "LCD ILI9342%c, touch firmware 0x%02x", panel_e ? 'E' : 'C', touch_firmware);
  return set_backlight(true);
}

bool board_panel_init(void) {
  if (!s_panel_ready) s_panel_ready = panel_init() == ESP_OK;
  return s_panel_ready;
}

void board_panel_draw(const uint16_t *pixels) {

  const uint8_t cols[] = {0, 0, (SCREEN_W - 1) >> 8, (SCREEN_W - 1) & 0xff};
  const uint8_t rows[] = {0, 0, 0, SCREEN_H - 1};
  if (lcd_command(0x2a, cols, sizeof(cols)) != ESP_OK ||
      lcd_command(0x2b, rows, sizeof(rows)) != ESP_OK) return;

  lcd_select(true);
  uint8_t write = 0x2c;
  esp_err_t err = lcd_transfer(false, &write, 1);
  uint8_t row[SCREEN_W * 2] __attribute__((aligned(4)));
  for (int y = 0; y < SCREEN_H && err == ESP_OK; ++y) {
    for (int x = 0; x < SCREEN_W; ++x) {
      uint16_t pixel = *pixels++;
      row[x * 2] = pixel >> 8;
      row[x * 2 + 1] = pixel;
    }
    err = lcd_transfer(true, row, sizeof(row));
  }
  lcd_select(false);
}

bool hw_button_raw(void) {
  if (!s_board_ready) return false;
  uint8_t sample[5];
  if (read_reg(s_touch, 0x02, sample, sizeof(sample)) == ESP_OK) {
    unsigned num_points = sample[0] & 0x0f;
    unsigned x = ((sample[1] & 0x0f) << 8) | sample[2];
    unsigned y = ((sample[3] & 0x0f) << 8) | sample[4];
    /* Multi-touch counts as contact but cannot start an action. A failed
     * I2C read keeps the last contact, avoiding a fabricated release. */
    s_contact = screen_ui_touch_area(s_contact, num_points != 0,
                                    num_points == 1 ? x : SCREEN_W, y);
  }
  return s_contact == SCREEN_TOUCH_ACTION;
}

bool board_setup_pressed(void) {
  return s_contact == SCREEN_TOUCH_SETUP;
}

void board_power_idle_tick(bool busy, bool setup_pressed, uint32_t now_ms, uint32_t timeout_ms) {
  (void)setup_pressed;
  static power_policy_t policy;
  static uint32_t last_poll;
  static bool battery_only;
  if (!s_panel_ready) return;
  if (now_ms - last_poll >= 1000) {
    last_poll = now_ms;
    uint8_t status;
    battery_only = read_reg(s_axp, 0x00, &status, 1) == ESP_OK &&
                   (status & (AXP_VBUS_GOOD | AXP_BATTERY_PRESENT)) == AXP_BATTERY_PRESENT;
  }
  bool standby = power_policy_should_sleep(&policy, now_ms, battery_only,
                                           busy || s_contact != SCREEN_TOUCH_NONE, timeout_ms);
  if (standby == s_backlight_on) (void)set_backlight(!standby);
}
