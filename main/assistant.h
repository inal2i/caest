#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

// Отправляет вопрос AI-ассистенту (POST /api/chat) и логирует запрос и ответ.
// Возвращает ESP_OK при HTTP 2xx, иначе код ошибки.
esp_err_t assistant_ask(const char *question);

// Отправляет голосовую фразу AI-ассистенту (POST /api/voice): pcm_data —
// PCM 16-bit little-endian моно 16 кГц, sample_count — число сэмплов (не
// байт). Разобранные из JSON-ответа transcript (распознанная речь) и reply
// (ответ ассистента) пишутся в лог.
// Возвращает ESP_OK при HTTP 2xx, иначе код ошибки.
esp_err_t assistant_ask_voice(const int16_t *pcm_data, size_t sample_count);
