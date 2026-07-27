#include <stdint.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "driver/i2s_std.h"

#include "mic.h"
#include "led.h"

// Период быстрой зелёной пульсации, которой mic сопровождает каждое
// собственное чтение с I2S — заметно быстрее «дыхания» (3000 мс),
// которым led.c показывает ожидание ответа ассистента
#define MIC_LED_PULSE_PERIOD_MS 400

// ~200 мс сэмплов на частоте по умолчанию — достаточно, чтобы поймать
// собственный шум микрофона, но не слишком долго держать задачу занятой
#define MIC_SELF_TEST_SAMPLES 3200
// Размер блока для mic_monitor_levels: 250 мс, чтобы уровень в логе успевал
// заметно откликаться на голос, но лог не захлёбывался строками
#define MIC_MONITOR_CHUNK_SAMPLES (CONFIG_MIC_SAMPLE_RATE / 4)
// Порог размаха сигнала (после отбрасывания младших 8 бит 32-битного слова),
// ниже которого сигнал считается подозрительно слабым
#define MIC_SILENCE_THRESHOLD 8

// Размер одного блока при записи фразы (mic_record) — примерно 200 мс,
// чтобы достаточно часто проверять, не нажата ли кнопка повторно
#define MIC_RECORD_CHUNK_SAMPLES (CONFIG_MIC_SAMPLE_RATE / 5)
// Таймаут чтения одного блока — заметно больше длительности блока, чтобы
// не считать кратковременные заминки I2S фатальной ошибкой
#define MIC_RECORD_READ_TIMEOUT_MS 500

static const char *TAG = "caeppaer_mic";
static i2s_chan_handle_t s_rx_chan;

// Читает до buf_samples сэмплов, возвращает их размах (после отбрасывания
// младших 8 бит 32-битного слова) и признак того, что все сэмплы одинаковы
static esp_err_t read_level(int32_t *buf, size_t buf_samples, TickType_t timeout,
                             size_t *out_n, int32_t *out_min, int32_t *out_max, bool *out_all_same)
{
    size_t bytes_read = 0;
    esp_err_t err = i2s_channel_read(s_rx_chan, buf, buf_samples * sizeof(int32_t), &bytes_read, timeout);
    if (err != ESP_OK) {
        return err;
    }

    size_t n = bytes_read / sizeof(int32_t);
    *out_n = n;
    if (n == 0) {
        return ESP_OK;
    }

    // Данные INMP441 занимают старшие 24 бита 32-битного слова
    int32_t first = buf[0] >> 8;
    int32_t min_v = first, max_v = first;
    bool all_same = true;
    for (size_t i = 1; i < n; i++) {
        int32_t sample = buf[i] >> 8;
        if (sample != first) {
            all_same = false;
        }
        if (sample < min_v) {
            min_v = sample;
        }
        if (sample > max_v) {
            max_v = sample;
        }
    }
    *out_min = min_v;
    *out_max = max_v;
    *out_all_same = all_same;
    return ESP_OK;
}

esp_err_t mic_init(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    esp_err_t err = i2s_new_channel(&chan_cfg, NULL, &s_rx_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel: %s", esp_err_to_name(err));
        return err;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(CONFIG_MIC_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = CONFIG_MIC_I2S_SCK_GPIO,
            .ws = CONFIG_MIC_I2S_WS_GPIO,
            .dout = I2S_GPIO_UNUSED,
            .din = CONFIG_MIC_I2S_SD_GPIO,
        },
    };
    // INMP441 при L/R, подтянутом к GND, отдаёт данные в левом слоте
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;

    err = i2s_channel_init_std_mode(s_rx_chan, &std_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_init_std_mode: %s", esp_err_to_name(err));
        goto fail;
    }

    err = i2s_channel_enable(s_rx_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_enable: %s", esp_err_to_name(err));
        goto fail;
    }

    ESP_LOGI(TAG, "I2S mic init: SCK=GPIO%d WS=GPIO%d SD=GPIO%d, %d Hz",
             CONFIG_MIC_I2S_SCK_GPIO, CONFIG_MIC_I2S_WS_GPIO, CONFIG_MIC_I2S_SD_GPIO,
             CONFIG_MIC_SAMPLE_RATE);
    return ESP_OK;

fail:
    i2s_del_channel(s_rx_chan);
    s_rx_chan = NULL;
    return err;
}

void mic_deinit(void)
{
    if (s_rx_chan == NULL) {
        return;
    }
    i2s_channel_disable(s_rx_chan);
    i2s_del_channel(s_rx_chan);
    s_rx_chan = NULL;
}

esp_err_t mic_self_test(void)
{
    if (s_rx_chan == NULL) {
        ESP_LOGE(TAG, "Канал I2S не инициализирован (mic_init не вызван или упал с ошибкой)");
        return ESP_ERR_INVALID_STATE;
    }

    led_pulse_start(LED_COLOR_GREEN, MIC_LED_PULSE_PERIOD_MS);

    esp_err_t result;
    static int32_t s_samples[MIC_SELF_TEST_SAMPLES];
    size_t n = 0;
    int32_t min_v = 0, max_v = 0;
    bool all_same = true;
    esp_err_t err = read_level(s_samples, MIC_SELF_TEST_SAMPLES, pdMS_TO_TICKS(1000),
                                &n, &min_v, &max_v, &all_same);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Нет данных от микрофона (%s) — проверьте SCK и WS: без тактирования "
                      "I2S не сможет прочитать ни одного сэмпла", esp_err_to_name(err));
        result = err;
        goto done;
    }
    if (n == 0) {
        ESP_LOGE(TAG, "Получено 0 байт — проверьте питание (VDD) и общий провод (GND) микрофона");
        result = ESP_FAIL;
        goto done;
    }
    if (n != MIC_SELF_TEST_SAMPLES) {
        ESP_LOGW(TAG, "Прочитано меньше сэмплов, чем запрошено: %u из %u",
                 (unsigned)n, (unsigned)MIC_SELF_TEST_SAMPLES);
    }

    int32_t peak_to_peak = max_v - min_v;

    ESP_LOGI(TAG, "Самопроверка: %u сэмплов, размах = %ld (min=%ld, max=%ld)",
             (unsigned)n, (long)peak_to_peak, (long)min_v, (long)max_v);

    if (all_same) {
        ESP_LOGE(TAG, "Сигнал не меняется совсем — вероятен обрыв линии SD (DOUT), "
                      "либо неверно подключён L/R (проверьте, что он на GND, а не в воздухе)");
        result = ESP_FAIL;
        goto done;
    }

    if (peak_to_peak < MIC_SILENCE_THRESHOLD) {
        ESP_LOGW(TAG, "Очень слабый сигнал (размах=%ld) — проверьте VDD/GND и L/R микрофона; "
                      "если в помещении сейчас тихо, это может быть нормой", (long)peak_to_peak);
        result = ESP_ERR_INVALID_RESPONSE;
        goto done;
    }

    ESP_LOGI(TAG, "Микрофон работает: I2S принимает меняющиеся данные");
    result = ESP_OK;

done:
    led_pulse_stop();
    return result;
}

esp_err_t mic_record(int16_t *buf, size_t max_samples, size_t *out_samples)
{
    if (s_rx_chan == NULL) {
        ESP_LOGE(TAG, "Канал I2S не инициализирован (mic_init не вызван или упал с ошибкой)");
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(TAG, "Запись начата — говорите (нажмите кнопку ещё раз, чтобы закончить)");
    led_pulse_start(LED_COLOR_GREEN, MIC_LED_PULSE_PERIOD_MS);

    static int32_t s_raw[MIC_RECORD_CHUNK_SAMPLES];
    size_t total = 0;
    esp_err_t result = ESP_OK;

    while (total < max_samples) {
        // Повторное нажатие кнопки посылает task notification этой же
        // задаче (см. основной цикл в caeppaer.c) — это сигнал остановки
        if (ulTaskNotifyTake(pdTRUE, 0) > 0) {
            ESP_LOGI(TAG, "Повторное нажатие кнопки — запись остановлена");
            break;
        }

        size_t want = MIC_RECORD_CHUNK_SAMPLES;
        if (want > max_samples - total) {
            want = max_samples - total;
        }

        size_t bytes_read = 0;
        esp_err_t err = i2s_channel_read(s_rx_chan, s_raw, want * sizeof(int32_t), &bytes_read,
                                          pdMS_TO_TICKS(MIC_RECORD_READ_TIMEOUT_MS));
        if (err == ESP_ERR_TIMEOUT) {
            continue;
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "i2s_channel_read: %s", esp_err_to_name(err));
            result = err;
            break;
        }

        size_t n = bytes_read / sizeof(int32_t);
        for (size_t i = 0; i < n; i++) {
            // Данные INMP441 занимают старшие 24 бита 32-битного слова;
            // для 16-bit PCM берём старшие 16 бит (сдвиг сохраняет знак)
            buf[total + i] = (int16_t)(s_raw[i] >> 16);
        }
        total += n;
    }

    if (total >= max_samples) {
        ESP_LOGW(TAG, "Буфер записи заполнен (%u сэмплов) — фраза обрезана", (unsigned)max_samples);
    }

    led_pulse_stop();
    ESP_LOGI(TAG, "Запись остановлена: %u сэмплов (%.1f с)",
             (unsigned)total, (double)total / CONFIG_MIC_SAMPLE_RATE);

    *out_samples = total;
    return result;
}

void mic_monitor_levels(uint32_t duration_ms)
{
    if (s_rx_chan == NULL) {
        ESP_LOGE(TAG, "Канал I2S не инициализирован — mic_monitor_levels пропущен");
        return;
    }

    ESP_LOGI(TAG, "Мониторинг уровня сигнала %lu мс — говорите в микрофон", (unsigned long)duration_ms);

    led_pulse_start(LED_COLOR_GREEN, MIC_LED_PULSE_PERIOD_MS);

    static int32_t s_chunk[MIC_MONITOR_CHUNK_SAMPLES];
    int64_t deadline_us = esp_timer_get_time() + (int64_t)duration_ms * 1000;
    while (esp_timer_get_time() < deadline_us) {
        size_t n = 0;
        int32_t min_v = 0, max_v = 0;
        bool all_same = true;
        esp_err_t err = read_level(s_chunk, MIC_MONITOR_CHUNK_SAMPLES, pdMS_TO_TICKS(1000),
                                    &n, &min_v, &max_v, &all_same);
        if (err != ESP_OK || n == 0) {
            ESP_LOGW(TAG, "Нет данных от микрофона (%s)", esp_err_to_name(err));
            continue;
        }
        ESP_LOGI(TAG, "Уровень сигнала: %ld%s", (long)(max_v - min_v),
                 all_same ? " (не меняется!)" : "");
    }

    led_pulse_stop();
    ESP_LOGI(TAG, "Мониторинг завершён");
}
