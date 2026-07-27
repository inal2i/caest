#include <math.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "driver/i2s_std.h"

#include "speaker.h"
#include "led.h"

// Период синей пульсации во время воспроизведения — тот же смысл, что и
// быстрая зелёная пульсация в mic.c, но другим цветом, чтобы отличать
// запись от воспроизведения
#define SPEAKER_LED_PULSE_PERIOD_MS 400

// Длительность одного сигнала самопроверки и его громкость (доля от
// максимума int16, чтобы не звучало излишне резко)
#define SPEAKER_SELF_TEST_TONE_MS 500
#define SPEAKER_SELF_TEST_AMPLITUDE 8000

// Три хорошо различимых на слух тона (каждый на октаву выше предыдущего)
static const uint32_t SPEAKER_SELF_TEST_FREQS_HZ[] = {440, 880, 1760};

// Размер блока при генерации/записи через I2S — 100 мс, чтобы не держать
// большой буфер и достаточно часто отдавать данные в DMA
#define SPEAKER_WRITE_CHUNK_SAMPLES (CONFIG_SPEAKER_SAMPLE_RATE / 10)

static const char *TAG = "caeppaer_speaker";
static i2s_chan_handle_t s_tx_chan;
static uint32_t s_sample_rate;

// Пишет n моно-сэмплов через I2S, дублируя каждый в оба стерео-канала —
// PCM5102 ждёт именно стерео-поток
static esp_err_t write_mono_as_stereo(const int16_t *mono, size_t n)
{
    static int16_t s_stereo[SPEAKER_WRITE_CHUNK_SAMPLES * 2];

    size_t done = 0;
    while (done < n) {
        size_t chunk = n - done;
        if (chunk > SPEAKER_WRITE_CHUNK_SAMPLES) {
            chunk = SPEAKER_WRITE_CHUNK_SAMPLES;
        }
        for (size_t i = 0; i < chunk; i++) {
            s_stereo[i * 2] = mono[done + i];
            s_stereo[i * 2 + 1] = mono[done + i];
        }

        size_t bytes_written = 0;
        esp_err_t err = i2s_channel_write(s_tx_chan, s_stereo, chunk * 2 * sizeof(int16_t),
                                           &bytes_written, portMAX_DELAY);
        if (err != ESP_OK) {
            return err;
        }
        done += chunk;
    }
    return ESP_OK;
}

// Генерирует и проигрывает синус заданной частоты и длительности
static esp_err_t play_tone(uint32_t freq_hz, uint32_t duration_ms)
{
    static int16_t s_tone[SPEAKER_WRITE_CHUNK_SAMPLES];
    size_t total = (size_t)CONFIG_SPEAKER_SAMPLE_RATE * duration_ms / 1000;

    size_t done = 0;
    while (done < total) {
        size_t chunk = total - done;
        if (chunk > SPEAKER_WRITE_CHUNK_SAMPLES) {
            chunk = SPEAKER_WRITE_CHUNK_SAMPLES;
        }
        for (size_t i = 0; i < chunk; i++) {
            double phase = 2.0 * M_PI * freq_hz * (double)(done + i) / CONFIG_SPEAKER_SAMPLE_RATE;
            s_tone[i] = (int16_t)(SPEAKER_SELF_TEST_AMPLITUDE * sin(phase));
        }

        esp_err_t err = write_mono_as_stereo(s_tone, chunk);
        if (err != ESP_OK) {
            return err;
        }
        done += chunk;
    }
    return ESP_OK;
}

esp_err_t speaker_init(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    // Без этого TX-канал по кольцевым DMA-буферам зацикленно повторяет
    // последний отправленный кусок звука, если новых данных нет — с
    // auto_clear драйвер сам подставляет тишину вместо повтора
    chan_cfg.auto_clear = true;
    esp_err_t err = i2s_new_channel(&chan_cfg, &s_tx_chan, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel: %s", esp_err_to_name(err));
        return err;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(CONFIG_SPEAKER_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = CONFIG_SPEAKER_I2S_BCK_GPIO,
            .ws = CONFIG_SPEAKER_I2S_WS_GPIO,
            .dout = CONFIG_SPEAKER_I2S_DOUT_GPIO,
            .din = I2S_GPIO_UNUSED,
        },
    };

    err = i2s_channel_init_std_mode(s_tx_chan, &std_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_init_std_mode: %s", esp_err_to_name(err));
        goto fail;
    }

    err = i2s_channel_enable(s_tx_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_enable: %s", esp_err_to_name(err));
        goto fail;
    }

    s_sample_rate = CONFIG_SPEAKER_SAMPLE_RATE;

    ESP_LOGI(TAG, "I2S speaker init: BCK=GPIO%d WS=GPIO%d DIN=GPIO%d, %d Hz",
             CONFIG_SPEAKER_I2S_BCK_GPIO, CONFIG_SPEAKER_I2S_WS_GPIO, CONFIG_SPEAKER_I2S_DOUT_GPIO,
             CONFIG_SPEAKER_SAMPLE_RATE);
    return ESP_OK;

fail:
    i2s_del_channel(s_tx_chan);
    s_tx_chan = NULL;
    return err;
}

void speaker_deinit(void)
{
    if (s_tx_chan == NULL) {
        return;
    }
    i2s_channel_disable(s_tx_chan);
    i2s_del_channel(s_tx_chan);
    s_tx_chan = NULL;
}

esp_err_t speaker_self_test(void)
{
    if (s_tx_chan == NULL) {
        ESP_LOGE(TAG, "Канал I2S не инициализирован (speaker_init не вызван или упал с ошибкой)");
        return ESP_ERR_INVALID_STATE;
    }

    size_t n_freqs = sizeof(SPEAKER_SELF_TEST_FREQS_HZ) / sizeof(SPEAKER_SELF_TEST_FREQS_HZ[0]);
    ESP_LOGI(TAG, "Самопроверка: %u сигнала по %d мс", (unsigned)n_freqs, SPEAKER_SELF_TEST_TONE_MS);

    led_pulse_start(LED_COLOR_BLUE, SPEAKER_LED_PULSE_PERIOD_MS);

    esp_err_t result = ESP_OK;
    for (size_t i = 0; i < n_freqs; i++) {
        uint32_t freq = SPEAKER_SELF_TEST_FREQS_HZ[i];
        ESP_LOGI(TAG, "Сигнал %u/%u: %lu Гц", (unsigned)(i + 1), (unsigned)n_freqs, (unsigned long)freq);
        esp_err_t err = play_tone(freq, SPEAKER_SELF_TEST_TONE_MS);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "i2s_channel_write: %s — проверьте BCK/LRCK/DIN и питание ЦАП",
                     esp_err_to_name(err));
            result = err;
            break;
        }
    }

    led_pulse_stop();

    if (result == ESP_OK) {
        ESP_LOGI(TAG, "Самопроверка завершена — если сигналов не было слышно, проверьте "
                      "подключение и питание PCM5102 (обратной связи по I2S TX нет, критерий "
                      "успеха — на слух)");
    }
    return result;
}

esp_err_t speaker_set_sample_rate(uint32_t rate_hz)
{
    if (s_tx_chan == NULL) {
        ESP_LOGE(TAG, "Канал I2S не инициализирован (speaker_init не вызван или упал с ошибкой)");
        return ESP_ERR_INVALID_STATE;
    }
    if (rate_hz == s_sample_rate) {
        return ESP_OK;
    }

    esp_err_t err = i2s_channel_disable(s_tx_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_disable: %s", esp_err_to_name(err));
        return err;
    }

    i2s_std_clk_config_t clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(rate_hz);
    err = i2s_channel_reconfig_std_clock(s_tx_chan, &clk_cfg);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Частота воспроизведения: %lu -> %lu Гц",
                 (unsigned long)s_sample_rate, (unsigned long)rate_hz);
        s_sample_rate = rate_hz;
    } else {
        ESP_LOGE(TAG, "i2s_channel_reconfig_std_clock: %s", esp_err_to_name(err));
    }

    esp_err_t enable_err = i2s_channel_enable(s_tx_chan);
    if (enable_err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_enable: %s", esp_err_to_name(enable_err));
        return enable_err;
    }
    return err;
}

esp_err_t speaker_write(const int16_t *pcm_data, size_t sample_count)
{
    if (s_tx_chan == NULL) {
        ESP_LOGE(TAG, "Канал I2S не инициализирован (speaker_init не вызван или упал с ошибкой)");
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = write_mono_as_stereo(pcm_data, sample_count);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_write: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t speaker_play(const int16_t *pcm_data, size_t sample_count)
{
    ESP_LOGI(TAG, "Воспроизведение: %u сэмплов (%.1f с)",
             (unsigned)sample_count, (double)sample_count / s_sample_rate);
    led_pulse_start(LED_COLOR_BLUE, SPEAKER_LED_PULSE_PERIOD_MS);
    esp_err_t err = speaker_write(pcm_data, sample_count);
    led_pulse_stop();
    return err;
}
