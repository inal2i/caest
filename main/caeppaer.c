#include <math.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"

#include "wifi.h"
#include "assistant.h"

#ifdef CONFIG_BLINK_LED_STRIP
#include "led_strip.h"
#endif

#define BOOT_BTN_GPIO GPIO_NUM_0
#define BLINK_ON_MS 150
#define BLINK_OFF_MS 150
#define BREATHE_PERIOD_MS 3000
#define BREATHE_STEP_MS 20
#define BREATHE_MAX 64
#define WIFI_WAIT_MS 15000

#define QUESTION "Какая загруженность по календарю?"

typedef enum {
    LED_COLOR_RED,
    LED_COLOR_GREEN,
    LED_COLOR_BLUE,
} led_color_t;

static const char *TAG = "caeppaer";

static TaskHandle_t s_main_task;

#ifdef CONFIG_BLINK_LED_STRIP

static led_strip_handle_t led_strip;

static void led_on(led_color_t color)
{
    static const uint8_t colors[][3] = {
        [LED_COLOR_RED] = {16, 0, 0},
        [LED_COLOR_GREEN] = {0, 16, 0},
        [LED_COLOR_BLUE] = {0, 0, 16},
    };
    const uint8_t *c = colors[color];
    led_strip_set_pixel(led_strip, 0, c[0], c[1], c[2]);
    led_strip_refresh(led_strip);
}

static void led_off(void)
{
    led_strip_clear(led_strip);
}

static volatile bool s_breathe;
static TaskHandle_t s_breathe_task;
static SemaphoreHandle_t s_breathe_done;

static void breathe_task(void *arg)
{
    while (1) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        uint32_t t = 0;
        while (s_breathe) {
            // Треугольная волна 0..1..0 с гамма-коррекцией под восприятие глаза
            float phase = (float)t / BREATHE_PERIOD_MS;
            float tri = phase < 0.5f ? phase * 2.0f : 2.0f - phase * 2.0f;
            uint8_t level = (uint8_t)(BREATHE_MAX * powf(tri, 2.2f) + 0.5f);
            led_strip_set_pixel(led_strip, 0, 0, 0, level);
            led_strip_refresh(led_strip);
            vTaskDelay(pdMS_TO_TICKS(BREATHE_STEP_MS));
            t = (t + BREATHE_STEP_MS) % BREATHE_PERIOD_MS;
        }
        led_off();
        xSemaphoreGive(s_breathe_done);
    }
}

static void led_breathe_start(void)
{
    s_breathe = true;
    xTaskNotifyGive(s_breathe_task);
}

static void led_breathe_stop(void)
{
    s_breathe = false;
    xSemaphoreTake(s_breathe_done, portMAX_DELAY);
}

static void configure_led(void)
{
    ESP_LOGI(TAG, "Configured addressable LED on GPIO%d", CONFIG_BLINK_GPIO);
    led_strip_config_t strip_config = {
        .strip_gpio_num = CONFIG_BLINK_GPIO,
        .max_leds = 1,
    };
    led_strip_rmt_config_t rmt_config = {
        .resolution_hz = 10 * 1000 * 1000, // 10 МГц
    };
    ESP_ERROR_CHECK(led_strip_new_rmt_device(&strip_config, &rmt_config, &led_strip));
    led_strip_clear(led_strip);

    s_breathe_done = xSemaphoreCreateBinary();
    xTaskCreate(breathe_task, "breathe", 2048, NULL, 3, &s_breathe_task);
}

#elif CONFIG_BLINK_LED_GPIO

// Обычный GPIO-светодиод не умеет цвета: просто включается/выключается
static void led_on(led_color_t color)
{
    (void)color;
    gpio_set_level(CONFIG_BLINK_GPIO, 1);
}

static void led_off(void)
{
    gpio_set_level(CONFIG_BLINK_GPIO, 0);
}

static void configure_led(void)
{
    ESP_LOGI(TAG, "Configured GPIO LED on GPIO%d", CONFIG_BLINK_GPIO);
    gpio_reset_pin(CONFIG_BLINK_GPIO);
    gpio_set_direction(CONFIG_BLINK_GPIO, GPIO_MODE_OUTPUT);
}

// Обычный GPIO-светодиод не умеет яркость: вместо дыхания просто горит
static void led_breathe_start(void)
{
    led_on(LED_COLOR_BLUE);
}

static void led_breathe_stop(void)
{
    led_off();
}

#endif

static void blink(led_color_t color, int times)
{
    for (int i = 0; i < times; i++) {
        led_on(color);
        vTaskDelay(pdMS_TO_TICKS(BLINK_ON_MS));
        led_off();
        vTaskDelay(pdMS_TO_TICKS(BLINK_OFF_MS));
    }
}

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
    configure_led();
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
        blink(err == ESP_OK ? LED_COLOR_GREEN : LED_COLOR_RED, 2);

        // Сбрасываем нажатия, накопившиеся за время запроса
        ulTaskNotifyTake(pdTRUE, 0);
    }
}
