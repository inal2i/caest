#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

// Отправляет вопрос AI-ассистенту (POST /api/chat) и логирует запрос и ответ.
// Возвращает ESP_OK при HTTP 2xx, иначе код ошибки.
esp_err_t assistant_ask(const char *question);

// Отправляет голосовую фразу AI-ассистенту (POST /api/voice): pcm_data —
// PCM 16-bit little-endian моно 16 кГц, sample_count — число сэмплов (не
// байт).
// Ответ сервера может быть в двух видах (см. Content-Type):
//   - application/octet-stream — аудио-ответ (PCM); проигрывается через
//     ЦАП потоково, по мере получения HTTP-чанков (см. speaker.h), частота
//     берётся из заголовка X-Audio-Format;
//   - application/json — reply/transcript разбираются и пишутся в лог.
// Возвращает ESP_OK при HTTP 2xx (в т.ч. для текстовой деградации), иначе
// код ошибки.
esp_err_t assistant_ask_voice(const int16_t *pcm_data, size_t sample_count);
