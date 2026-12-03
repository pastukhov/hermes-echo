#ifndef VOICE_BOARD_CORES3_LITE_H
#define VOICE_BOARD_CORES3_LITE_H

#include "driver/i2c_master.h"

#define BOARD_I2S_MCLK_GPIO 0
#define BOARD_I2S_BCLK_GPIO 34
#define BOARD_I2S_LRCK_GPIO 33
#define BOARD_I2S_DOUT_GPIO 13
#define BOARD_I2S_DIN_GPIO 14
#define BOARD_I2S_PORT 0

/* The panel, power controller and both codecs share the internal bus. */
i2c_master_bus_handle_t board_cores3_lite_audio_bus(void);

#endif
