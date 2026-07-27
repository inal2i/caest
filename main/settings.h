#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

// Ключи настроек в NVS (неймспейс "config")
#define SETTINGS_KEY_WIFI_SSID "wifi_ssid"
#define SETTINGS_KEY_WIFI_PASS "wifi_pass"
#define SETTINGS_KEY_USERNAME  "username"
#define SETTINGS_KEY_AUTH_PASS "auth_pass"

// Максимальные длины значений (включая завершающий ноль)
#define SETTINGS_WIFI_SSID_LEN 33
#define SETTINGS_WIFI_PASS_LEN 65
#define SETTINGS_USERNAME_LEN  65
#define SETTINGS_AUTH_PASS_LEN 65

// Инициализирует NVS. Вызывать первым делом в app_main.
esp_err_t settings_init(void);

// true — требуется настройка: флаг config_mode отсутствует или равен true.
bool settings_config_mode(void);

// Устанавливает флаг config_mode.
esp_err_t settings_set_config_mode(bool enabled);

// Читает строковую настройку. При отсутствии ключа возвращает
// ESP_ERR_NVS_NOT_FOUND, buf при этом — пустая строка.
esp_err_t settings_get_str(const char *key, char *buf, size_t buf_size);

// Сохраняет строковую настройку.
esp_err_t settings_set_str(const char *key, const char *value);
