#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_heap_caps.h"

#include "led.h"
#include "wifi.h"
#include "assistant.h"
#include "settings.h"
#include "captive_portal.h"
#include "mic.h"
#include "speaker.h"
#include "display.h"

#define BOOT_BTN_GPIO GPIO_NUM_0
#define WIFI_WAIT_MS 15000
// Удержание кнопки дольше этого времени взводит config_mode
#define CONFIG_RESET_HOLD_MS 5000

static const char *TAG = "caest";

static TaskHandle_t s_main_task;
// Буфер записи голосовой фразы, выделяется в PSRAM при старте
static int16_t *s_voice_buf;

static void IRAM_ATTR boot_btn_isr(void *arg)
{
    // Дребезг: игнорируем срабатывания чаще чем раз в 250 мс
    static int64_t s_last_press_us = 0;
    int64_t now = esp_timer_get_time();
    if (now - s_last_press_us < 250 * 1000) {
        return;
    }
    s_last_press_us = now;

    BaseType_t higher_prio_woken = pdFALSE;
    vTaskNotifyGiveFromISR(s_main_task, &higher_prio_woken);

    BaseType_t eye_woken = pdFALSE;
    display_eye_notify_button_press_from_isr(&eye_woken);

    portYIELD_FROM_ISR(higher_prio_woken || eye_woken);
}

static void configure_button(void)
{
    ESP_LOGI(TAG, "Configured BOOT button on GPIO%d", BOOT_BTN_GPIO);
    gpio_config_t io_conf = {
        .pin_bit_mask = 1ULL << BOOT_BTN_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_NEGEDGE,
    };
    ESP_ERROR_CHECK(gpio_config(&io_conf));
    ESP_ERROR_CHECK(gpio_install_isr_service(0));
    ESP_ERROR_CHECK(gpio_isr_handler_add(BOOT_BTN_GPIO, boot_btn_isr, NULL));
}

void app_main(void)
{
    led_init();

    // Самопроверка дисплея: глаз на весь экран, два моргания;
    // глаз остаётся на экране
    if (display_init() == ESP_OK) {
        display_self_test();
        display_eye_start();
    }

    ESP_ERROR_CHECK(settings_init());

    if (settings_config_mode()) {
        // Режим настройки: поднимаем captive portal и ждём «Применить»,
        // после которого устройство перезагрузится уже в рабочий режим
        ESP_LOGI(TAG, "Config mode: starting captive portal");
        ESP_ERROR_CHECK(captive_portal_start());
        display_eye_show_wifi_wait();
        led_breathe_start();
        return;
    }

    s_main_task = xTaskGetCurrentTaskHandle();
    configure_button();
    wifi_init();

    if (mic_init() == ESP_OK) {
        // Самопроверка: читает блок сэмплов и убеждается, что I2S
        // действительно принимает меняющиеся данные — ловит обрыв
        // подключения (SCK/WS/SD/L-R) ещё на старте, а не при первой
        // записи фразы. Не блокирует загрузку: слабый сигнал (тишина в
        // помещении) — не фатальная ошибка, подробности — в логе
        if (mic_self_test() != ESP_OK) {
            led_blink(LED_COLOR_RED, 3);
        }

        size_t voice_buf_bytes = MIC_RECORD_MAX_SAMPLES * sizeof(int16_t);
        s_voice_buf = heap_caps_malloc(voice_buf_bytes, MALLOC_CAP_SPIRAM);
        if (s_voice_buf == NULL) {
            ESP_LOGE(TAG, "Не удалось выделить буфер записи (%u байт) в PSRAM",
                     (unsigned)voice_buf_bytes);
        }
    }

    if (speaker_init() == ESP_OK) {
        speaker_self_test();
    }

    while (1) {
        ESP_LOGI(TAG, "Waiting for BOOT button press");
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        // Различаем короткое нажатие и удержание: следим за кнопкой,
        // пока она не отпущена или не истёк порог удержания
        int64_t press_start_us = esp_timer_get_time();
        bool long_press = false;
        while (gpio_get_level(BOOT_BTN_GPIO) == 0) {
            if (esp_timer_get_time() - press_start_us >= CONFIG_RESET_HOLD_MS * 1000LL) {
                long_press = true;
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
        }

        if (long_press) {
            ESP_LOGW(TAG, "Long press: enabling config mode");
            esp_err_t err = settings_set_config_mode(true);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Failed to enable config mode: %s", esp_err_to_name(err));
            }
            led_blink(LED_COLOR_RED, 3);

            // GPIO0 — страп-пин выбора режима загрузки. Если перезагрузиться,
            // пока кнопка ещё удерживается (GPIO0 в низком уровне), чип
            // стартует в режиме прошивки по UART вместо обычного запуска
            // приложения, и captive portal с Wi-Fi точкой никогда не поднимутся.
            // Дожидаемся отпускания кнопки перед esp_restart()
            while (gpio_get_level(BOOT_BTN_GPIO) == 0) {
                vTaskDelay(pdMS_TO_TICKS(50));
            }
            esp_restart();
        }

        if (s_voice_buf == NULL) {
            ESP_LOGE(TAG, "Буфер записи не выделен — голосовой запрос пропущен");
            led_blink(LED_COLOR_RED, 2);
            display_eye_unfreeze();
            ulTaskNotifyTake(pdTRUE, 0);
            continue;
        }

        // Запись идёт до повторного нажатия кнопки (см. mic_record) —
        // индикацию записи (зелёная пульсация) включает сам mic.c
        size_t samples = 0;
        esp_err_t err = mic_record(s_voice_buf, MIC_RECORD_MAX_SAMPLES, &samples);
        if (err != ESP_OK || samples == 0) {
            ESP_LOGE(TAG, "Запись не удалась: %s", esp_err_to_name(err));
            led_blink(LED_COLOR_RED, 2);
            display_eye_unfreeze();
            ulTaskNotifyTake(pdTRUE, 0);
            continue;
        }

        led_breathe_start();

        err = ESP_FAIL;
        if (wifi_wait_connected(pdMS_TO_TICKS(WIFI_WAIT_MS))) {
            display_eye_show_thinking();
            err = assistant_ask_voice(s_voice_buf, samples);
        } else {
            ESP_LOGE(TAG, "WiFi is not connected, request skipped");
        }

        led_breathe_stop();
        led_blink(err == ESP_OK ? LED_COLOR_GREEN : LED_COLOR_RED, 2);
        // Ответ сервера (или ошибка) получен — глаз, застывший после
        // нажатия кнопки (см. display_eye_notify_button_press_from_isr),
        // снова начинает двигаться
        display_eye_unfreeze();

        // Сбрасываем нажатия, накопившиеся за время запроса
        ulTaskNotifyTake(pdTRUE, 0);
    }
}
