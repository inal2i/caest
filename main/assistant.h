#pragma once

#include "esp_err.h"

// Отправляет вопрос AI-ассистенту (POST /api/chat) и логирует запрос и ответ.
// Возвращает ESP_OK при HTTP 2xx, иначе код ошибки.
esp_err_t assistant_ask(const char *question);
