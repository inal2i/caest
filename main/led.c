#include "led.h"

#include <math.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "sdkconfig.h"

#ifdef CONFIG_BLINK_LED_STRIP
#include "led_strip.h"
#endif

#define BLINK_ON_MS 150
#define BLINK_OFF_MS 150
#define BREATHE_PERIOD_MS 3000
#define BREATHE_STEP_MS 20
#define BREATHE_MAX 64

static const char *TAG = "led";

#ifdef CONFIG_BLINK_LED_STRIP

static led_strip_handle_t led_strip;

static void led_on(led_color_t color)
{
    static const uint8_t colors[][3] = {
        [LED_COLOR_RED] = {16, 0, 0},
        [LED_COLOR_GREEN] = {0, 16, 0},
        [LED_COLOR_BLUE] = {0, 0, 16},
        [LED_COLOR_CYAN] = {0, 16, 16},
    };
    const uint8_t *c = colors[color];
    led_strip_set_pixel(led_strip, 0, c[0], c[1], c[2]);
    led_strip_refresh(led_strip);
}

static void led_off(void)
{
    led_strip_clear(led_strip);
}

static volatile bool s_pulse;
static led_color_t s_pulse_color;
static uint32_t s_pulse_period_ms;
static TaskHandle_t s_pulse_task;
static SemaphoreHandle_t s_pulse_done;

static void pulse_task(void *arg)
{
    static const uint8_t axis[][3] = {
        [LED_COLOR_RED] = {1, 0, 0},
        [LED_COLOR_GREEN] = {0, 1, 0},
        [LED_COLOR_BLUE] = {0, 0, 1},
        [LED_COLOR_CYAN] = {0, 1, 1},
    };

    while (1) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        const uint8_t *ax = axis[s_pulse_color];
        uint32_t period_ms = s_pulse_period_ms;
        uint32_t t = 0;
        while (s_pulse) {
            // Треугольная волна 0..1..0 с гамма-коррекцией под восприятие глаза
            float phase = (float)t / period_ms;
            float tri = phase < 0.5f ? phase * 2.0f : 2.0f - phase * 2.0f;
            uint8_t level = (uint8_t)(BREATHE_MAX * powf(tri, 2.2f) + 0.5f);
            led_strip_set_pixel(led_strip, 0, ax[0] * level, ax[1] * level, ax[2] * level);
            led_strip_refresh(led_strip);
            vTaskDelay(pdMS_TO_TICKS(BREATHE_STEP_MS));
            t = (t + BREATHE_STEP_MS) % period_ms;
        }
        led_off();
        xSemaphoreGive(s_pulse_done);
    }
}

void led_pulse_start(led_color_t color, uint32_t period_ms)
{
    s_pulse_color = color;
    s_pulse_period_ms = period_ms;
    s_pulse = true;
    xTaskNotifyGive(s_pulse_task);
}

void led_pulse_stop(void)
{
    s_pulse = false;
    xSemaphoreTake(s_pulse_done, portMAX_DELAY);
}

void led_breathe_start(void)
{
    led_pulse_start(LED_COLOR_BLUE, BREATHE_PERIOD_MS);
}

void led_breathe_stop(void)
{
    led_pulse_stop();
}

void led_init(void)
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

    s_pulse_done = xSemaphoreCreateBinary();
    xTaskCreate(pulse_task, "led_pulse", 2048, NULL, 3, &s_pulse_task);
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

void led_init(void)
{
    ESP_LOGI(TAG, "Configured GPIO LED on GPIO%d", CONFIG_BLINK_GPIO);
    gpio_reset_pin(CONFIG_BLINK_GPIO);
    gpio_set_direction(CONFIG_BLINK_GPIO, GPIO_MODE_OUTPUT);
}

// Обычный GPIO-светодиод не умеет яркость и цвет: вместо пульсации просто горит
void led_pulse_start(led_color_t color, uint32_t period_ms)
{
    (void)period_ms;
    led_on(color);
}

void led_pulse_stop(void)
{
    led_off();
}

void led_breathe_start(void)
{
    led_pulse_start(LED_COLOR_BLUE, BREATHE_PERIOD_MS);
}

void led_breathe_stop(void)
{
    led_pulse_stop();
}

#endif

void led_blink(led_color_t color, int times)
{
    for (int i = 0; i < times; i++) {
        led_on(color);
        vTaskDelay(pdMS_TO_TICKS(BLINK_ON_MS));
        led_off();
        vTaskDelay(pdMS_TO_TICKS(BLINK_OFF_MS));
    }
}
