#pragma once

#include <stdint.h>

typedef enum {
    LED_COLOR_RED,
    LED_COLOR_GREEN,
    LED_COLOR_BLUE,
    LED_COLOR_CYAN,
} led_color_t;

// Настраивает светодиод (адресуемый или обычный GPIO — по Kconfig).
void led_init(void);

// Мигает заданным цветом указанное число раз (блокирует вызывающую задачу).
void led_blink(led_color_t color, int times);

// Запускает плавное «дыхание» синим в фоновой задаче.
void led_breathe_start(void);

// Останавливает «дыхание» и гасит светодиод (ждёт завершения фоновой задачи).
void led_breathe_stop(void);

// Запускает плавную пульсацию заданным цветом с заданным периодом (мс)
// в фоновой задаче.
void led_pulse_start(led_color_t color, uint32_t period_ms);

// Останавливает пульсацию и гасит светодиод (ждёт завершения фоновой задачи).
void led_pulse_stop(void);
