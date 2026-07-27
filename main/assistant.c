#include <string.h>
#include <stdio.h>
#include "esp_log.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "cJSON.h"

#include "assistant.h"

#define ASSISTANT_URL "https://inal.tuaev.ru/api/chat"
#define VOICE_URL "https://inal.tuaev.ru/api/voice"
// Ответ генерирует LLM + Google Calendar — может занимать десятки секунд.
#define ASSISTANT_TIMEOUT_MS 60000
// У /api/voice таймаут STT на бэкенде — 20 с, плюс время на ответ LLM
// (обычно несколько секунд, изредка заметно дольше при нагрузке/rate
// limit) — берём таймаут с запасом, а не впритык к рекомендованным 30-40 с
#define VOICE_TIMEOUT_MS 90000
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

// Разбирает JSON-ответ /api/voice ({"reply": "...", "transcript": "..."})
// и пишет transcript/reply в лог
static void log_voice_response(void)
{
    cJSON *root = cJSON_Parse(s_response);
    if (root == NULL) {
        ESP_LOGW(TAG, "Не удалось распарсить JSON-ответ");
        return;
    }

    cJSON *transcript = cJSON_GetObjectItemCaseSensitive(root, "transcript");
    if (cJSON_IsString(transcript)) {
        ESP_LOGI(TAG, "Распознано: %s", transcript->valuestring);
    }

    cJSON *reply = cJSON_GetObjectItemCaseSensitive(root, "reply");
    if (cJSON_IsString(reply)) {
        ESP_LOGI(TAG, "Ответ ассистента: %s", reply->valuestring);
    } else {
        ESP_LOGW(TAG, "В ответе нет поля reply");
    }

    cJSON_Delete(root);
}

esp_err_t assistant_ask_voice(const int16_t *pcm_data, size_t sample_count)
{
    if (sample_count == 0) {
        ESP_LOGE(TAG, "Пустая запись, запрос не отправлен");
        return ESP_ERR_INVALID_ARG;
    }

    int body_len = (int)(sample_count * sizeof(int16_t));

    ESP_LOGI(TAG, "POST %s (%d байт PCM)", VOICE_URL, body_len);

    s_response_len = 0;
    esp_http_client_config_t config = {
        .url = VOICE_URL,
        .method = HTTP_METHOD_POST,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = VOICE_TIMEOUT_MS,
        .event_handler = http_event_handler,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        ESP_LOGE(TAG, "Failed to init HTTP client");
        return ESP_FAIL;
    }
    esp_http_client_set_header(client, "Content-Type", "application/octet-stream");
    esp_http_client_set_post_field(client, (const char *)pcm_data, body_len);

    esp_err_t err = esp_http_client_perform(client);
    if (err == ESP_OK) {
        int status = esp_http_client_get_status_code(client);
        s_response[s_response_len] = '\0';
        ESP_LOGI(TAG, "Status: %d", status);
        ESP_LOGI(TAG, "Response: %s", s_response);
        log_voice_response();
        if (status < 200 || status >= 300) {
            err = ESP_FAIL;
        }
    } else {
        ESP_LOGE(TAG, "HTTP request failed: %s", esp_err_to_name(err));
    }
    esp_http_client_cleanup(client);
    return err;
}
