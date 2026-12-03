#include "board_audio.h"
#include "board_cores3_lite.h"

#include "aw88298_dac.h"
#include "es7210_adc.h"

i2c_master_bus_handle_t board_audio_bus(void) {
    return board_cores3_lite_audio_bus();
}

bool board_audio_make_codecs(i2c_master_bus_handle_t bus, board_audio_codecs_t *codecs) {
    audio_codec_i2c_cfg_t i2c = {
        .port = I2C_NUM_1, .addr = ES7210_CODEC_DEFAULT_ADDR, .bus_handle = bus,
    };
    codecs->mic_ctrl = audio_codec_new_i2c_ctrl(&i2c);
    i2c.addr = AW88298_CODEC_DEFAULT_ADDR;
    codecs->speaker_ctrl = audio_codec_new_i2c_ctrl(&i2c);
    if (!codecs->mic_ctrl || !codecs->speaker_ctrl) return false;

    /* Only the first microphone feeds the mono capture protocol. */
    es7210_codec_cfg_t mic = {
        .ctrl_if = codecs->mic_ctrl, .mic_selected = ES7210_SEL_MIC1,
        .mclk_src = ES7210_MCLK_FROM_PAD,
    };
    aw88298_codec_cfg_t speaker = {
        .ctrl_if = codecs->speaker_ctrl, .reset_pin = -1,
        .hw_gain.pa_gain = 15,
    };
    codecs->mic = es7210_codec_new(&mic);
    codecs->speaker = aw88298_codec_new(&speaker);
    return codecs->mic && codecs->speaker;
}
