#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "led.h"
#include "wifi.h"
#include "assistant.h"

#define BOOT_BTN_GPIO GPIO_NUM_0
#define WIFI_WAIT_MS 15000

#define QUESTION "Какая загруженность по календарю?"

static const char *TAG = "caeppaer";

static TaskHandle_t s_main_task;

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
    portYIELD_FROM_ISR(higher_prio_woken);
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
    s_main_task = xTaskGetCurrentTaskHandle();
    configure_button();
    wifi_init();

    while (1) {
        ESP_LOGI(TAG, "Waiting for BOOT button press");
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        led_breathe_start();

        esp_err_t err = ESP_FAIL;
        if (wifi_wait_connected(pdMS_TO_TICKS(WIFI_WAIT_MS))) {
            err = assistant_ask(QUESTION);
        } else {
            ESP_LOGE(TAG, "WiFi is not connected, request skipped");
        }

        led_breathe_stop();
        led_blink(err == ESP_OK ? LED_COLOR_GREEN : LED_COLOR_RED, 2);

        // Сбрасываем нажатия, накопившиеся за время запроса
        ulTaskNotifyTake(pdTRUE, 0);
    }
}
