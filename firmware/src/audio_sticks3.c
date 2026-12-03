#include "board_audio.h"
#include "board_sticks3.h"
#include "es8311_codec.h"

i2c_master_bus_handle_t board_audio_bus(void) {
    return board_sticks3_i2c_bus();
}

bool board_audio_make_codecs(i2c_master_bus_handle_t bus, board_audio_codecs_t *codecs) {
    audio_codec_i2c_cfg_t i2c = {
        .port = I2C_NUM_0, .addr = ES8311_CODEC_DEFAULT_ADDR, .bus_handle = bus,
    };
    codecs->mic_ctrl = audio_codec_new_i2c_ctrl(&i2c);
    codecs->speaker_ctrl = codecs->mic_ctrl;
    if (!codecs->mic_ctrl) return false;

    es8311_codec_cfg_t cfg = {
        .ctrl_if = codecs->mic_ctrl, .codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH,
        .pa_pin = -1, .master_mode = false, .use_mclk = true,
    };
    codecs->mic = es8311_codec_new(&cfg);
    codecs->speaker = codecs->mic;
    return codecs->mic != NULL;
}
