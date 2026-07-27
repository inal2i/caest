#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"

#include "settings.h"

#define SETTINGS_NAMESPACE "config"
#define KEY_CONFIG_MODE "config_mode"

static const char *TAG = "caeppaer_settings";

esp_err_t settings_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    return err;
}

bool settings_config_mode(void)
{
    nvs_handle_t h;
    if (nvs_open(SETTINGS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return true;
    }
    uint8_t mode = 1;
    esp_err_t err = nvs_get_u8(h, KEY_CONFIG_MODE, &mode);
    nvs_close(h);
    return err != ESP_OK || mode != 0;
}

esp_err_t settings_set_config_mode(bool enabled)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(SETTINGS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u8(h, KEY_CONFIG_MODE, enabled ? 1 : 0);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

esp_err_t settings_get_str(const char *key, char *buf, size_t buf_size)
{
    buf[0] = '\0';
    nvs_handle_t h;
    esp_err_t err = nvs_open(SETTINGS_NAMESPACE, NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    if (err != ESP_OK) {
        return err;
    }
    size_t len = buf_size;
    err = nvs_get_str(h, key, buf, &len);
    nvs_close(h);
    if (err != ESP_OK) {
        buf[0] = '\0';
        ESP_LOGD(TAG, "get \"%s\": %s", key, esp_err_to_name(err));
    }
    return err;
}

esp_err_t settings_set_str(const char *key, const char *value)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(SETTINGS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(h, key, value);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}
