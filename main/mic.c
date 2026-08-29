#include <stdint.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "driver/i2s_std.h"

#include "mic.h"
#include "led.h"
#include "display.h"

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

// Пик 16-битного сэмпла, соответствующий уровню 1.0 для пульсации зрачка
// в режиме «прослушивания» (см. display_eye_set_listening_level) — заметно
// ниже полной шкалы (32767), потому что обычная речь до неё не дотягивает
#define MIC_LISTEN_LEVEL_PEAK 6000.0f

static const char *TAG = "caest_mic";
static i2s_chan_handle_t s_rx_chan;

// Слот INMP441, используемый на данный момент. По даташиту L/R на GND
// означает левый слот (см. README) — с этого и начинаем. На практике же
// с новым I2S-драйвером ESP-IDF на части плат/партий INMP441 назначение
// слотов оказывается инвертированным относительно даташита при формально
// верной проводке: mic_self_test(), обнаружив на текущем слоте абсолютно
// нулевой (а не просто слабый) сигнал, один раз пробует переключиться на
// противоположный слот — см. try_switch_slot()
static i2s_std_slot_mask_t s_active_slot = I2S_STD_SLOT_LEFT;

static inline const char *slot_name(i2s_std_slot_mask_t slot)
{
    return slot == I2S_STD_SLOT_LEFT ? "левый" : "правый";
}

// Переключает уже включённый RX-канал на другой слот (лево/право) без
// пересоздания канала целиком — согласно i2s_std.h, реконфигурация слота
// допустима только на выключенном канале, поэтому канал ненадолго
// отключается и включается заново
static esp_err_t try_switch_slot(i2s_std_slot_mask_t slot)
{
    esp_err_t err = i2s_channel_disable(s_rx_chan);
    if (err != ESP_OK) {
        return err;
    }

    i2s_std_slot_config_t slot_cfg =
        I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO);
    slot_cfg.slot_mask = slot;
    err = i2s_channel_reconfig_std_slot(s_rx_chan, &slot_cfg);
    if (err != ESP_OK) {
        i2s_channel_enable(s_rx_chan);
        return err;
    }

    err = i2s_channel_enable(s_rx_chan);
    if (err != ESP_OK) {
        return err;
    }

    s_active_slot = slot;
    return ESP_OK;
}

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
    // Начинаем с левого слота (INMP441 при L/R на GND по даташиту отдаёт
    // данные именно в нём) — mic_self_test() при необходимости переключит
    // на правый, см. s_active_slot
    s_active_slot = I2S_STD_SLOT_LEFT;
    std_cfg.slot_cfg.slot_mask = s_active_slot;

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

    esp_err_t result = ESP_FAIL;
    static int32_t s_samples[MIC_SELF_TEST_SAMPLES];

    // Не больше двух попыток: исходный слот и, если сигнал на нём
    // абсолютно нулевой, один раз — противоположный (см. s_active_slot)
    for (int attempt = 0; attempt < 2; attempt++) {
        size_t n = 0;
        int32_t min_v = 0, max_v = 0;
        bool all_same = true;
        esp_err_t err = read_level(s_samples, MIC_SELF_TEST_SAMPLES, pdMS_TO_TICKS(1000),
                                    &n, &min_v, &max_v, &all_same);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Нет данных от микрофона (%s) — проверьте SCK и WS: без тактирования "
                          "I2S не сможет прочитать ни одного сэмпла", esp_err_to_name(err));
            result = err;
            break;
        }
        if (n == 0) {
            ESP_LOGE(TAG, "Получено 0 байт — проверьте питание (VDD) и общий провод (GND) микрофона");
            result = ESP_FAIL;
            break;
        }
        if (n != MIC_SELF_TEST_SAMPLES) {
            ESP_LOGW(TAG, "Прочитано меньше сэмплов, чем запрошено: %u из %u",
                     (unsigned)n, (unsigned)MIC_SELF_TEST_SAMPLES);
        }

        int32_t peak_to_peak = max_v - min_v;
        ESP_LOGI(TAG, "Самопроверка (%s слот): %u сэмплов, размах = %ld (min=%ld, max=%ld)",
                 slot_name(s_active_slot), (unsigned)n, (long)peak_to_peak, (long)min_v, (long)max_v);

        if (all_same) {
            if (attempt == 0) {
                i2s_std_slot_mask_t other =
                    (s_active_slot == I2S_STD_SLOT_LEFT) ? I2S_STD_SLOT_RIGHT : I2S_STD_SLOT_LEFT;
                ESP_LOGW(TAG, "Сигнал не меняется совсем на %s слоте — пробую %s (известная "
                              "особенность I2S-драйвера с INMP441: назначение слотов иногда не "
                              "совпадает с L/R по даташиту при формально верной проводке)",
                         slot_name(s_active_slot), slot_name(other));
                err = try_switch_slot(other);
                if (err != ESP_OK) {
                    ESP_LOGE(TAG, "Не удалось переключить слот: %s", esp_err_to_name(err));
                    result = err;
                    break;
                }
                continue;
            }
            ESP_LOGE(TAG, "Сигнал не меняется совсем ни на одном из слотов — вероятен обрыв "
                          "линии SD (DOUT), либо проблема с питанием (VDD/GND)");
            result = ESP_FAIL;
            break;
        }

        if (peak_to_peak < MIC_SILENCE_THRESHOLD) {
            ESP_LOGW(TAG, "Очень слабый сигнал (размах=%ld) — проверьте VDD/GND микрофона; "
                          "если в помещении сейчас тихо, это может быть нормой", (long)peak_to_peak);
            result = ESP_ERR_INVALID_RESPONSE;
            break;
        }

        ESP_LOGI(TAG, "Микрофон работает: I2S принимает меняющиеся данные (%s слот)",
                 slot_name(s_active_slot));
        result = ESP_OK;
        break;
    }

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
    display_eye_start_listening();

    static int32_t s_raw[MIC_RECORD_CHUNK_SAMPLES];
    size_t total = 0;
    esp_err_t result = ESP_OK;

    while (total < max_samples) {
        // Повторное нажатие кнопки посылает task notification этой же
        // задаче (см. основной цикл в caest.c) — это сигнал остановки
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
        int32_t chunk_peak = 0;
        for (size_t i = 0; i < n; i++) {
            // Данные INMP441 занимают старшие 24 бита 32-битного слова;
            // для 16-bit PCM берём старшие 16 бит (сдвиг сохраняет знак)
            int16_t sample = (int16_t)(s_raw[i] >> 16);
            buf[total + i] = sample;
            int32_t abs_sample = sample < 0 ? -(int32_t)sample : sample;
            if (abs_sample > chunk_peak) {
                chunk_peak = abs_sample;
            }
        }
        total += n;
        if (n > 0) {
            display_eye_set_listening_level((float)chunk_peak / MIC_LISTEN_LEVEL_PEAK);
        }
    }

    display_eye_stop_listening();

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
