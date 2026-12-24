/*
 * Microphone capture through the ES8311 codec's ADC, read over I2S. On this board the on-board mic is wired
 * to the ES8311 (I2C 0x30), not the ES7210, and the I2S pins are MCLK 41, BCLK 45, WS 40, DOUT 42, DIN 16
 * (Waveshare's i2s.setPins order). esp_codec_dev drives the ES8311 over the shared I2C bus and hands us PCM
 * from the I2S RX channel. Speaker playback uses the same codec's DAC (added separately).
 */
#include "board.h"
#include "board_priv.h"

#include <inttypes.h>
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_log.h"
#include "es8311_codec.h"

static const char *TAG = "audio";

static i2s_chan_handle_t s_rx;
static const audio_codec_data_if_t *s_data_if;
static const audio_codec_ctrl_if_t *s_ctrl_if;
static const audio_codec_if_t *s_codec_if;
static esp_codec_dev_handle_t s_dev;
static bool s_open;
static uint8_t s_mic_sel = ES7210_SEL_MIC1 | ES7210_SEL_MIC2;

void board_audio_mic_select(uint8_t mic_mask)
{
    if (mic_mask) {
        s_mic_sel = mic_mask;
    }
}

static esp_err_t i2s_start(uint32_t sample_rate)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, NULL, &s_rx), TAG, "i2s channel");

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = BOARD_PIN_I2S_MCLK,
            .bclk = BOARD_PIN_I2S_BCLK,
            .ws = BOARD_PIN_I2S_WS,
            .dout = I2S_GPIO_UNUSED,
            .din = BOARD_PIN_I2S_DIN,
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_rx, &std_cfg), TAG, "i2s std");
    return ESP_OK;
}

esp_err_t board_audio_mic_start(uint32_t sample_rate, uint8_t channels)
{
    if (s_open) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(i2s_start(sample_rate), TAG, "i2s");

    const audio_codec_i2s_cfg_t i2s_cfg = {.port = 0, .rx_handle = s_rx, .tx_handle = NULL};
    s_data_if = audio_codec_new_i2s_data(&i2s_cfg);

    const audio_codec_i2c_cfg_t i2c_cfg = {
        .port = 0,
        .addr = ES7210_CODEC_DEFAULT_ADDR,
        .bus_handle = board_i2c_bus(),
    };
    s_ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);

    es7210_codec_cfg_t es_cfg = {
        .ctrl_if = s_ctrl_if,
        .master_mode = false,
        .mic_selected = s_mic_sel,
    };
    s_codec_if = es7210_codec_new(&es_cfg);
    if (!s_data_if || !s_ctrl_if || !s_codec_if) {
        ESP_LOGE(TAG, "codec interfaces not created");
        board_audio_mic_stop();
        return ESP_FAIL;
    }

    const esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN,
        .codec_if = s_codec_if,
        .data_if = s_data_if,
    };
    s_dev = esp_codec_dev_new(&dev_cfg);
    if (!s_dev) {
        ESP_LOGE(TAG, "codec device not created");
        board_audio_mic_stop();
        return ESP_FAIL;
    }

    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = 16,
        .channel = channels,
        .sample_rate = sample_rate,
    };
    esp_err_t err = esp_codec_dev_open(s_dev, &fs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "codec open failed (%s)", esp_err_to_name(err));
        board_audio_mic_stop();
        return err;
    }
    /* Set gain after open: the ES7210 open sequence resets the PGA, so a gain set earlier is lost.
     * The on-board MEMS mic is quiet, so drive the analog PGA near its 37.5 dB maximum. */
    esp_codec_dev_set_in_gain(s_dev, 37.5);
    s_open = true;
    ESP_LOGI(TAG, "microphone open: %" PRIu32 " Hz, %d channel(s)", sample_rate, channels);
    return ESP_OK;
}

esp_err_t board_audio_mic_read(void *buffer, size_t bytes)
{
    if (!s_open) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_codec_dev_read(s_dev, buffer, bytes);
}

void board_audio_mic_stop(void)
{
    if (s_dev) {
        if (s_open) {
            esp_codec_dev_close(s_dev);
        }
        esp_codec_dev_delete(s_dev);
        s_dev = NULL;
    }
    if (s_codec_if) {
        audio_codec_delete_codec_if(s_codec_if);
        s_codec_if = NULL;
    }
    if (s_ctrl_if) {
        audio_codec_delete_ctrl_if(s_ctrl_if);
        s_ctrl_if = NULL;
    }
    if (s_data_if) {
        audio_codec_delete_data_if(s_data_if);
        s_data_if = NULL;
    }
    if (s_rx) {
        i2s_del_channel(s_rx);
        s_rx = NULL;
    }
    s_open = false;
}

/* ---- Speaker playback through the ES8311 DAC --------------------------- */

static i2s_chan_handle_t s_tx;
static const audio_codec_data_if_t *s_spk_data_if;
static const audio_codec_ctrl_if_t *s_spk_ctrl_if;
static const audio_codec_gpio_if_t *s_spk_gpio_if;
static const audio_codec_if_t *s_spk_codec_if;
static esp_codec_dev_handle_t s_spk;
static bool s_spk_open;
static int s_spk_vol = 95; /* the watch speaker is quiet, so default loud */

esp_err_t board_audio_spk_start(uint32_t sample_rate, uint8_t channels)
{
    if (s_spk_open) {
        return ESP_OK;
    }
    /* Mic and speaker share the I2S clock pins, so they cannot be open at once. */
    if (s_open) {
        board_audio_mic_stop();
    }

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_tx, NULL), TAG, "i2s tx channel");

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = BOARD_PIN_I2S_MCLK,
            .bclk = BOARD_PIN_I2S_BCLK,
            .ws = BOARD_PIN_I2S_WS,
            .dout = BOARD_PIN_I2S_DOUT,
            .din = I2S_GPIO_UNUSED,
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx, &std_cfg), TAG, "i2s tx std");

    const audio_codec_i2s_cfg_t i2s_cfg = {.port = 0, .rx_handle = NULL, .tx_handle = s_tx};
    s_spk_data_if = audio_codec_new_i2s_data(&i2s_cfg);

    const audio_codec_i2c_cfg_t i2c_cfg = {
        .port = 0,
        .addr = ES8311_CODEC_DEFAULT_ADDR,
        .bus_handle = board_i2c_bus(),
    };
    s_spk_ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    s_spk_gpio_if = audio_codec_new_gpio();

    es8311_codec_cfg_t es_cfg = {
        .ctrl_if = s_spk_ctrl_if,
        .gpio_if = s_spk_gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = BOARD_PIN_SPK_EN, /* the codec drives the amplifier enable for us */
        .pa_reverted = false,
        .master_mode = false,
        .use_mclk = true,
    };
    s_spk_codec_if = es8311_codec_new(&es_cfg);
    if (!s_spk_data_if || !s_spk_ctrl_if || !s_spk_codec_if) {
        ESP_LOGE(TAG, "speaker codec interfaces not created");
        board_audio_spk_stop();
        return ESP_FAIL;
    }

    const esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = s_spk_codec_if,
        .data_if = s_spk_data_if,
    };
    s_spk = esp_codec_dev_new(&dev_cfg);
    if (!s_spk) {
        board_audio_spk_stop();
        return ESP_FAIL;
    }

    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = 16,
        .channel = channels,
        .sample_rate = sample_rate,
    };
    esp_err_t err = esp_codec_dev_open(s_spk, &fs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "speaker open failed (%s)", esp_err_to_name(err));
        board_audio_spk_stop();
        return err;
    }
    esp_codec_dev_set_out_vol(s_spk, s_spk_vol);
    s_spk_open = true;
    ESP_LOGI(TAG, "speaker open: %" PRIu32 " Hz, %d channel(s)", sample_rate, channels);
    return ESP_OK;
}

esp_err_t board_audio_spk_write(const void *buffer, size_t bytes)
{
    if (!s_spk_open) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_codec_dev_write(s_spk, (void *)buffer, (int)bytes);
}

void board_audio_spk_set_volume(int percent)
{
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    s_spk_vol = percent;
    if (s_spk_open) {
        esp_codec_dev_set_out_vol(s_spk, percent);
    }
}

void board_audio_spk_stop(void)
{
    if (s_spk) {
        if (s_spk_open) {
            esp_codec_dev_close(s_spk);
        }
        esp_codec_dev_delete(s_spk);
        s_spk = NULL;
    }
    if (s_spk_codec_if) {
        audio_codec_delete_codec_if(s_spk_codec_if);
        s_spk_codec_if = NULL;
    }
    if (s_spk_gpio_if) {
        audio_codec_delete_gpio_if(s_spk_gpio_if);
        s_spk_gpio_if = NULL;
    }
    if (s_spk_ctrl_if) {
        audio_codec_delete_ctrl_if(s_spk_ctrl_if);
        s_spk_ctrl_if = NULL;
    }
    if (s_spk_data_if) {
        audio_codec_delete_data_if(s_spk_data_if);
        s_spk_data_if = NULL;
    }
    if (s_tx) {
        i2s_del_channel(s_tx);
        s_tx = NULL;
    }
    s_spk_open = false;
}
