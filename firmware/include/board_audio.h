#ifndef VOICE_BOARD_AUDIO_H
#define VOICE_BOARD_AUDIO_H

#include "driver/i2c_master.h"
#include "esp_codec_dev_defaults.h"

typedef struct {
  const audio_codec_ctrl_if_t *mic_ctrl;
  const audio_codec_ctrl_if_t *speaker_ctrl;
  const audio_codec_if_t *mic;
  const audio_codec_if_t *speaker;
} board_audio_codecs_t;

i2c_master_bus_handle_t board_audio_bus(void);
bool board_audio_make_codecs(i2c_master_bus_handle_t bus, board_audio_codecs_t *codecs);

#endif
