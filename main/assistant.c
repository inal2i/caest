#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <strings.h>
#include "esp_log.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "cJSON.h"
#include "mbedtls/base64.h"

#include "assistant.h"
#include "speaker.h"
#include "settings.h"

#define ASSISTANT_URL "https://inal.tuaev.ru/api/chat"
#define VOICE_URL "https://inal.tuaev.ru/api/voice"
// Ответ генерирует LLM + Google Calendar — может занимать десятки секунд.
#define ASSISTANT_TIMEOUT_MS 60000
// У /api/voice таймаут STT на бэкенде — 20 с, плюс время на ответ LLM
// (обычно несколько секунд, изредка заметно дольше при нагрузке/rate
// limit) — берём таймаут с запасом, а не впритык к рекомендованным 30-40 с
#define VOICE_TIMEOUT_MS 90000
#define RESPONSE_BUF_SIZE 4096

// Буфер приёма HTTP-клиента для /api/voice: дефолтные 512 байт отдаются в
// event-хендлер слишком мелкими и частыми порциями — крупный буфер снижает
// частоту вызовов и повышает размер порций, оставляя запас на джиттер сети
#define VOICE_HTTP_BUFFER_SIZE 4096

// Буферы под сырые (base64) значения заголовков X-Reply-Text/X-Transcript —
// нужны только для логов, длинные значения обрезаются
#define HEADER_B64_BUF_SIZE 1024
#define CONTENT_TYPE_BUF_SIZE 64
#define AUDIO_FORMAT_BUF_SIZE 64

// Буфер под конвертацию входящего HTTP-чанка (сырые байты PCM) в сэмплы
// int16_t для speaker_write() — на 1 сэмпл больше половины
// VOICE_HTTP_BUFFER_SIZE, чтобы вместить "хвостовой" байт, перенесённый из
// предыдущего чанка, если граница чанка пришлась на середину сэмпла
#define STREAM_CHUNK_SAMPLES (VOICE_HTTP_BUFFER_SIZE / 2 + 1)

static const char *TAG = "caeppaer_assistant";

static char s_response[RESPONSE_BUF_SIZE];
static int s_response_len;

// Состояние разбора ответа /api/voice, живёт на время одного запроса
static char s_content_type[CONTENT_TYPE_BUF_SIZE];
static char s_audio_format[AUDIO_FORMAT_BUF_SIZE];
static char s_reply_text_b64[HEADER_B64_BUF_SIZE];
static char s_transcript_b64[HEADER_B64_BUF_SIZE];
static bool s_is_voice_request;
static bool s_body_kind_determined;
static bool s_is_audio_body;

// Состояние потокового проигрывания аудио-тела ответа /api/voice —
// живёт на время одного запроса, чанки пишутся в ЦАП по мере получения
static int16_t s_stream_chunk[STREAM_CHUNK_SAMPLES];
static uint8_t s_stream_odd_byte;
static bool s_stream_has_odd_byte;
static bool s_stream_write_failed;
static size_t s_stream_total_samples;
// true, если speaker_stream_start() успешно запустил фоновую задачу
// воспроизведения — только тогда в конце запроса нужно (и safe) звать
// speaker_stream_finish(), иначе она будет ждать задачу, которая не стартовала
static bool s_stream_started;

// Извлекает частоту дискретизации из значения заголовка X-Audio-Format
// ("pcm_s16le;rate=16000;channels=1"). Возвращает false, если поле rate=
// не найдено или не число — вызывающий тогда оставляет текущую частоту ЦАП.
static bool parse_audio_format_rate(const char *format, uint32_t *out_rate)
{
    const char *p = strstr(format, "rate=");
    if (p == NULL) {
        return false;
    }
    p += strlen("rate=");
    char *end = NULL;
    long rate = strtol(p, &end, 10);
    if (end == p || rate <= 0) {
        return false;
    }
    *out_rate = (uint32_t)rate;
    return true;
}

// Конвертирует очередной кусок сырых PCM-байт из HTTP-ответа в сэмплы и
// кладёт их в джиттер-буфер speaker.c (speaker_stream_write) — фактическое
// воспроизведение идёт в фоновой задаче, сглаживая неровности сетевого
// приёма. Байт, оставшийся не в паре на границе чанка, переносится в
// s_stream_odd_byte до следующего вызова.
static esp_err_t stream_audio_chunk(const uint8_t *data, int len)
{
    if (len <= 0) {
        return ESP_OK;
    }
    // Чанки HTTP-ответа ограничены буфером клиента (VOICE_HTTP_BUFFER_SIZE)
    // — обрезаем на случай, если библиотека когда-нибудь отдаст больше
    if ((size_t)len > VOICE_HTTP_BUFFER_SIZE) {
        len = VOICE_HTTP_BUFFER_SIZE;
    }

    size_t out = 0;
    size_t i = 0;

    if (s_stream_has_odd_byte) {
        uint8_t pair[2] = { s_stream_odd_byte, data[0] };
        memcpy(&s_stream_chunk[0], pair, sizeof(pair));
        out = 1;
        i = 1;
        s_stream_has_odd_byte = false;
    }

    size_t pair_bytes = ((size_t)len - i) / 2 * 2;
    if (pair_bytes > 0) {
        memcpy(&s_stream_chunk[out], data + i, pair_bytes);
        out += pair_bytes / 2;
        i += pair_bytes;
    }

    if (i < (size_t)len) {
        s_stream_odd_byte = data[i];
        s_stream_has_odd_byte = true;
    }

    if (out == 0) {
        return ESP_OK;
    }
    esp_err_t err = speaker_stream_write(s_stream_chunk, out);
    if (err == ESP_OK) {
        s_stream_total_samples += out;
    }
    return err;
}

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    if (evt->event_id == HTTP_EVENT_ON_HEADER) {
        if (!s_is_voice_request) {
            return ESP_OK;
        }
        if (strcasecmp(evt->header_key, "Content-Type") == 0) {
            snprintf(s_content_type, sizeof(s_content_type), "%s", evt->header_value);
        } else if (strcasecmp(evt->header_key, "X-Audio-Format") == 0) {
            snprintf(s_audio_format, sizeof(s_audio_format), "%s", evt->header_value);
        } else if (strcasecmp(evt->header_key, "X-Reply-Text") == 0) {
            snprintf(s_reply_text_b64, sizeof(s_reply_text_b64), "%s", evt->header_value);
        } else if (strcasecmp(evt->header_key, "X-Transcript") == 0) {
            snprintf(s_transcript_b64, sizeof(s_transcript_b64), "%s", evt->header_value);
        }
        return ESP_OK;
    }

    if (evt->event_id != HTTP_EVENT_ON_DATA) {
        return ESP_OK;
    }

    if (!s_is_voice_request) {
        int space = RESPONSE_BUF_SIZE - 1 - s_response_len;
        int n = evt->data_len < space ? evt->data_len : space;
        if (n > 0) {
            memcpy(s_response + s_response_len, evt->data, n);
            s_response_len += n;
        }
        return ESP_OK;
    }

    if (!s_body_kind_determined) {
        s_body_kind_determined = true;
        s_is_audio_body = strncasecmp(s_content_type, "application/octet-stream",
                                       strlen("application/octet-stream")) == 0;
        if (s_is_audio_body) {
            uint32_t rate;
            if (!parse_audio_format_rate(s_audio_format, &rate)) {
                rate = speaker_get_sample_rate();
                ESP_LOGW(TAG, "X-Audio-Format без rate= (%s) — используется текущая частота ЦАП",
                          s_audio_format);
            }
            esp_err_t start_err = speaker_stream_start(rate);
            if (start_err != ESP_OK) {
                ESP_LOGE(TAG, "speaker_stream_start: %s", esp_err_to_name(start_err));
                s_stream_write_failed = true;
            } else {
                s_stream_started = true;
            }
            ESP_LOGI(TAG, "Ответ — аудио (%s), проигрывание", s_content_type);
        } else {
            ESP_LOGI(TAG, "Ответ — текст (%s)", s_content_type);
        }
    }

    if (s_is_audio_body) {
        if (!s_stream_write_failed) {
            esp_err_t err = stream_audio_chunk((const uint8_t *)evt->data, evt->data_len);
            if (err != ESP_OK) {
                s_stream_write_failed = true;
            }
        }
    } else {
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
    s_is_voice_request = false;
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
// и пишет transcript/reply в лог — используется при деградации к тексту
// (Content-Type: application/json). Для аудио-ответа те же данные приходят
// в заголовках X-Reply-Text/X-Transcript — см. log_base64_header.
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

// Декодирует и логирует одно Base64-значение заголовка (X-Reply-Text или
// X-Transcript) — используется только при аудио-ответе, т.к. при
// JSON-фолбэке те же данные приходят открытым текстом в теле
static void log_base64_header(const char *label, const char *b64)
{
    if (b64[0] == '\0') {
        return;
    }

    unsigned char decoded[HEADER_B64_BUF_SIZE];
    size_t out_len = 0;
    int ret = mbedtls_base64_decode(decoded, sizeof(decoded) - 1, &out_len,
                                     (const unsigned char *)b64, strlen(b64));
    if (ret != 0) {
        ESP_LOGW(TAG, "%s: не удалось декодировать Base64 (%d)", label, ret);
        return;
    }
    decoded[out_len] = '\0';
    ESP_LOGI(TAG, "%s: %s", label, (const char *)decoded);
}

// Если в настройках задано имя пользователя (captive portal), помечает
// запрос HTTP Basic Auth — бэкенд трактует такой /api/voice как запрос
// владельца и открывает ассистенту дополнительные инструменты (почта,
// календарь и т.д.). Без имени пользователя запрос уходит анонимным —
// бэкенд это тоже поддерживает.
static void assistant_apply_owner_auth(esp_http_client_handle_t client)
{
    char username[SETTINGS_USERNAME_LEN];
    if (settings_get_str(SETTINGS_KEY_USERNAME, username, sizeof(username)) != ESP_OK
        || username[0] == '\0') {
        return;
    }

    char password[SETTINGS_AUTH_PASS_LEN];
    settings_get_str(SETTINGS_KEY_AUTH_PASS, password, sizeof(password));

    esp_http_client_set_username(client, username);
    esp_http_client_set_password(client, password);
    esp_http_client_set_authtype(client, HTTP_AUTH_TYPE_BASIC);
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
    s_is_voice_request = true;
    s_content_type[0] = '\0';
    s_audio_format[0] = '\0';
    s_reply_text_b64[0] = '\0';
    s_transcript_b64[0] = '\0';
    s_body_kind_determined = false;
    s_is_audio_body = false;
    s_stream_has_odd_byte = false;
    s_stream_write_failed = false;
    s_stream_total_samples = 0;
    s_stream_started = false;

    esp_http_client_config_t config = {
        .url = VOICE_URL,
        .method = HTTP_METHOD_POST,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = VOICE_TIMEOUT_MS,
        .event_handler = http_event_handler,
        .buffer_size = VOICE_HTTP_BUFFER_SIZE,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        ESP_LOGE(TAG, "Failed to init HTTP client");
        return ESP_FAIL;
    }
    assistant_apply_owner_auth(client);
    esp_http_client_set_header(client, "Content-Type", "application/octet-stream");
    esp_http_client_set_post_field(client, (const char *)pcm_data, body_len);

    esp_err_t err = esp_http_client_perform(client);

    // Если поток воспроизведения был запущен, его нужно закрыть в любом
    // случае — даже если esp_http_client_perform упал посреди тела ответа,
    // иначе фоновая задача в speaker.c зависнет в ожидании данных навсегда
    if (s_stream_started) {
        esp_err_t finish_err = speaker_stream_finish();
        if (finish_err != ESP_OK) {
            s_stream_write_failed = true;
        }
    }

    if (err == ESP_OK) {
        int status = esp_http_client_get_status_code(client);
        ESP_LOGI(TAG, "Status: %d", status);

        if (s_body_kind_determined && s_is_audio_body) {
            log_base64_header("Распознано", s_transcript_b64);
            log_base64_header("Ответ ассистента", s_reply_text_b64);
            if (s_stream_write_failed) {
                ESP_LOGW(TAG, "Аудио-ответ проигран частично: %u сэмплов, дальше — ошибка I2S",
                          (unsigned)s_stream_total_samples);
            } else {
                ESP_LOGI(TAG, "Аудио-ответ проигран: %u сэмплов", (unsigned)s_stream_total_samples);
            }
        } else {
            s_response[s_response_len] = '\0';
            ESP_LOGI(TAG, "Response: %s", s_response);
            log_voice_response();
        }

        if (status < 200 || status >= 300) {
            err = ESP_FAIL;
        }
    } else {
        ESP_LOGE(TAG, "HTTP request failed: %s", esp_err_to_name(err));
    }
    esp_http_client_cleanup(client);
    return err;
}
