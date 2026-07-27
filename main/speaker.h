#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

// Инициализирует I2S TX-канал для ЦАП PCM5102 (стерео, 16-бит; моно-сигнал
// дублируется в оба канала, т.к. PCM5102 ждёт стерео-поток). Пины и частота
// — из Kconfig.
esp_err_t speaker_init(void);

// Самопроверка ЦАП: проигрывает три сигнала по 0.5 с на разных частотах
// (440, 880, 1760 Гц) — на слух легко отличить друг от друга и убедиться,
// что тракт BCK/LRCK/DIN и сам модуль исправны.
// Возвращает:
//   ESP_OK                — все три сигнала проиграны без ошибок I2S;
//   ESP_ERR_INVALID_STATE — speaker_init() не вызывался или завершился ошибкой;
//   иное                  — ошибка i2s_channel_write (обрыв BCK/WS/DIN).
// Само наличие звука на выходе self-test не проверяет (обратной связи по
// I2S TX нет) — критерий успеха в конечном счёте на слух.
esp_err_t speaker_self_test(void);

// Проигрывает pcm_data (16-bit little-endian моно, частота —
// CONFIG_SPEAKER_SAMPLE_RATE) через ЦАП. sample_count — число сэмплов (не
// байт). Блокирует вызывающую задачу до конца воспроизведения.
esp_err_t speaker_play(const int16_t *pcm_data, size_t sample_count);

// Останавливает канал и освобождает ресурсы I2S.
void speaker_deinit(void);
