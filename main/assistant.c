#include <string.h>
#include <stdio.h>
#include "esp_log.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"

#include "assistant.h"

#define ASSISTANT_URL "https://inal.tuaev.ru/api/chat"
// Ответ генерирует LLM + Google Calendar — может занимать десятки секунд
#define ASSISTANT_TIMEOUT_MS 60000
#define RESPONSE_BUF_SIZE 4096

static const char *TAG = "caeppaer_assistant";

static char s_response[RESPONSE_BUF_SIZE];
static int s_response_len;

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    if (evt->event_id == HTTP_EVENT_ON_DATA) {
        int space = RESPONSE_BUF_SIZE - 1 - s_response_len;
        int n = evt->data_len < space ? evt->data_len : space;
        if (n > 0) {
            memcpy(s_response + s_response_len, evt->data, n);
            s_response_len += n;
        }
    }
    return ESP_OK;
}

esp_err_t assistant_ask(const char *question)
{
    char body[512];
    int body_len = snprintf(body, sizeof(body),
                            "{\"messages\":[{\"role\":\"user\",\"text\":\"%s\"}]}",
                            question);
    if (body_len < 0 || body_len >= sizeof(body)) {
        ESP_LOGE(TAG, "Question is too long");
        return ESP_ERR_INVALID_ARG;
    }

    ESP_LOGI(TAG, "POST %s", ASSISTANT_URL);
    ESP_LOGI(TAG, "Request: %s", body);

    s_response_len = 0;
    esp_http_client_config_t config = {
        .url = ASSISTANT_URL,
        .method = HTTP_METHOD_POST,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = ASSISTANT_TIMEOUT_MS,
        .event_handler = http_event_handler,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        ESP_LOGE(TAG, "Failed to init HTTP client");
        return ESP_FAIL;
    }
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_post_field(client, body, body_len);

    esp_err_t err = esp_http_client_perform(client);
    if (err == ESP_OK) {
        int status = esp_http_client_get_status_code(client);
        s_response[s_response_len] = '\0';
        ESP_LOGI(TAG, "Status: %d", status);
        ESP_LOGI(TAG, "Response: %s", s_response);
        if (status < 200 || status >= 300) {
            err = ESP_FAIL;
        }
    } else {
        ESP_LOGE(TAG, "HTTP request failed: %s", esp_err_to_name(err));
    }
    esp_http_client_cleanup(client);
    return err;
}
