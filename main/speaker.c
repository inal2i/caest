#include <math.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "esp_log.h"
#include "driver/i2s_std.h"

#include "speaker.h"
#include "led.h"
#include "display.h"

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

// --- Джиттер-буфер для потокового проигрывания (см. speaker_stream_start
// в speaker.h) ---

// Порог накопления перед стартом звука — компенсирует задержки между
// HTTP-чанками ценой фиксированной задержки перед началом воспроизведения
#define SPEAKER_STREAM_PREBUFFER_MS 200
// Общая ёмкость буфера — с запасом над преролом, чтобы поглощать всплески
// сетевой задержки, не переполняясь на них
#define SPEAKER_STREAM_CAPACITY_MS 600
// Сколько ждать места в буфере при переполнении, прежде чем считать
// воспроизведение зависшим (реальный сбой, а не джиттер сети)
#define SPEAKER_STREAM_PUSH_TIMEOUT_MS 5000
// Шаг ожидания данных в фоновой задаче — короткий, чтобы быстро заметить
// как новые данные, так и speaker_stream_finish()
#define SPEAKER_STREAM_WAIT_MS 50
// Размер одного чтения из буфера в фоновой задаче
#define SPEAKER_STREAM_READ_SAMPLES 512

#define SPEAKER_STREAM_CAPACITY_BYTES \
    ((size_t)CONFIG_SPEAKER_SAMPLE_RATE * 2 * SPEAKER_STREAM_CAPACITY_MS / 1000)
#define SPEAKER_STREAM_PREBUFFER_BYTES \
    ((size_t)CONFIG_SPEAKER_SAMPLE_RATE * 2 * SPEAKER_STREAM_PREBUFFER_MS / 1000)

#define SPEAKER_STREAM_TASK_STACK 4096
#define SPEAKER_STREAM_TASK_PRIO 5

// Усиление пиковой громкости куска для пульсации зрачка (см. eye_pixel):
// реальная речь почти никогда не доходит до клиппинга int16, без усиления
// пульсация была бы еле заметной
#define SPEAKER_TALK_LEVEL_GAIN 3.0f

static const char *TAG = "caest_speaker";
static i2s_chan_handle_t s_tx_chan;
static uint32_t s_sample_rate;

static StreamBufferHandle_t s_stream_buf;
static TaskHandle_t s_stream_task;
static SemaphoreHandle_t s_stream_start_sem;  // producer -> задача: начать новый поток
static SemaphoreHandle_t s_stream_done_sem;   // задача -> producer: поток доигран
static volatile bool s_stream_finish_requested;
static volatile esp_err_t s_stream_err;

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

// Пиковая громкость куска PCM, нормированная в 0..1 (от максимума int16,
// с усилением SPEAKER_TALK_LEVEL_GAIN) — передаётся в display.c для
// пульсации диаметра зрачка в такт голосу во время потокового
// воспроизведения (см. display_eye_set_talking_level)
static float pcm_peak_level(const int16_t *pcm, size_t n)
{
    int32_t peak = 0;
    for (size_t i = 0; i < n; i++) {
        int32_t v = pcm[i] < 0 ? -pcm[i] : pcm[i];
        if (v > peak) {
            peak = v;
        }
    }
    return (float)peak / 32768.0f * SPEAKER_TALK_LEVEL_GAIN;
}

// Фоновая задача потокового воспроизведения: ждёт speaker_stream_start(),
// накапливает SPEAKER_STREAM_PREBUFFER_BYTES перед стартом (сглаживание
// джиттера), затем вычитывает буфер и пишет в ЦАП до speaker_stream_finish()
// и полного опустошения буфера. Одиночный "хвостовой" байт на границе
// чтения переносится в следующую итерацию — тот же приём, что и при разборе
// HTTP-чанков в assistant.c (суммарно данных всегда чётное число байт, т.к.
// producer пишет только целые сэмплы, поэтому перенос не может "зависнуть").
static void speaker_stream_task(void *arg)
{
    static uint8_t s_chunk[SPEAKER_STREAM_READ_SAMPLES * 2];
    bool has_odd_byte = false;
    uint8_t odd_byte = 0;

    for (;;) {
        xSemaphoreTake(s_stream_start_sem, portMAX_DELAY);
        has_odd_byte = false;

        while (xStreamBufferBytesAvailable(s_stream_buf) < SPEAKER_STREAM_PREBUFFER_BYTES
               && !s_stream_finish_requested) {
            vTaskDelay(pdMS_TO_TICKS(SPEAKER_STREAM_WAIT_MS));
        }

        // Именно здесь начинается фактическое воспроизведение (а не в
        // момент прихода первых байт HTTP-ответа) — глаз переключаем в
        // режим «озвучивания» ровно в эту точку
        display_eye_start_talking();

        esp_err_t err = ESP_OK;
        for (;;) {
            size_t offset = 0;
            if (has_odd_byte) {
                s_chunk[0] = odd_byte;
                offset = 1;
                has_odd_byte = false;
            }
            size_t got = xStreamBufferReceive(s_stream_buf, s_chunk + offset, sizeof(s_chunk) - offset,
                                                pdMS_TO_TICKS(SPEAKER_STREAM_WAIT_MS));
            size_t avail = offset + got;

            if (avail == 0) {
                if (s_stream_finish_requested && xStreamBufferIsEmpty(s_stream_buf)) {
                    break;
                }
                continue;
            }

            if (avail % 2 != 0) {
                odd_byte = s_chunk[avail - 1];
                has_odd_byte = true;
                avail--;
            }
            if (avail > 0) {
                display_eye_set_talking_level(pcm_peak_level((const int16_t *)s_chunk, avail / 2));
                err = speaker_write((const int16_t *)s_chunk, avail / 2);
                if (err != ESP_OK) {
                    break;
                }
            }
        }

        s_stream_err = err;
        xSemaphoreGive(s_stream_done_sem);
    }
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

    s_stream_buf = xStreamBufferCreate(SPEAKER_STREAM_CAPACITY_BYTES, 1);
    s_stream_start_sem = xSemaphoreCreateBinary();
    s_stream_done_sem = xSemaphoreCreateBinary();
    if (s_stream_buf == NULL || s_stream_start_sem == NULL || s_stream_done_sem == NULL) {
        ESP_LOGE(TAG, "Не удалось выделить ресурсы джиттер-буфера");
        err = ESP_ERR_NO_MEM;
        goto fail;
    }
    if (xTaskCreate(speaker_stream_task, "speaker_stream", SPEAKER_STREAM_TASK_STACK, NULL,
                    SPEAKER_STREAM_TASK_PRIO, &s_stream_task) != pdPASS) {
        ESP_LOGE(TAG, "Не удалось создать задачу потокового воспроизведения");
        err = ESP_ERR_NO_MEM;
        goto fail;
    }

    ESP_LOGI(TAG, "I2S speaker init: BCK=GPIO%d WS=GPIO%d DIN=GPIO%d, %d Hz",
             CONFIG_SPEAKER_I2S_BCK_GPIO, CONFIG_SPEAKER_I2S_WS_GPIO, CONFIG_SPEAKER_I2S_DOUT_GPIO,
             CONFIG_SPEAKER_SAMPLE_RATE);
    return ESP_OK;

fail:
    if (s_stream_buf != NULL) {
        vStreamBufferDelete(s_stream_buf);
        s_stream_buf = NULL;
    }
    if (s_stream_start_sem != NULL) {
        vSemaphoreDelete(s_stream_start_sem);
        s_stream_start_sem = NULL;
    }
    if (s_stream_done_sem != NULL) {
        vSemaphoreDelete(s_stream_done_sem);
        s_stream_done_sem = NULL;
    }
    i2s_del_channel(s_tx_chan);
    s_tx_chan = NULL;
    return err;
}

void speaker_deinit(void)
{
    if (s_tx_chan == NULL) {
        return;
    }
    vTaskDelete(s_stream_task);
    s_stream_task = NULL;
    vStreamBufferDelete(s_stream_buf);
    s_stream_buf = NULL;
    vSemaphoreDelete(s_stream_start_sem);
    s_stream_start_sem = NULL;
    vSemaphoreDelete(s_stream_done_sem);
    s_stream_done_sem = NULL;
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

uint32_t speaker_get_sample_rate(void)
{
    return s_sample_rate;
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

esp_err_t speaker_stream_start(uint32_t sample_rate_hz)
{
    if (s_tx_chan == NULL) {
        ESP_LOGE(TAG, "Канал I2S не инициализирован (speaker_init не вызван или упал с ошибкой)");
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = speaker_set_sample_rate(sample_rate_hz);
    if (err != ESP_OK) {
        return err;
    }

    xStreamBufferReset(s_stream_buf);
    s_stream_finish_requested = false;
    s_stream_err = ESP_OK;
    xSemaphoreGive(s_stream_start_sem);
    return ESP_OK;
}

esp_err_t speaker_stream_write(const int16_t *pcm_data, size_t sample_count)
{
    if (sample_count == 0) {
        return ESP_OK;
    }

    const uint8_t *bytes = (const uint8_t *)pcm_data;
    size_t total = sample_count * sizeof(int16_t);
    size_t sent = 0;
    while (sent < total) {
        size_t n = xStreamBufferSend(s_stream_buf, bytes + sent, total - sent,
                                      pdMS_TO_TICKS(SPEAKER_STREAM_PUSH_TIMEOUT_MS));
        if (n == 0) {
            ESP_LOGE(TAG, "Буфер воспроизведения переполнен дольше %d мс — поток завис",
                     SPEAKER_STREAM_PUSH_TIMEOUT_MS);
            return ESP_ERR_TIMEOUT;
        }
        sent += n;
    }
    return ESP_OK;
}

esp_err_t speaker_stream_finish(void)
{
    s_stream_finish_requested = true;
    xSemaphoreTake(s_stream_done_sem, portMAX_DELAY);
    return s_stream_err;
}
