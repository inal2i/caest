#pragma once

#include <stdbool.h>
#include "freertos/FreeRTOS.h"

// Инициализирует NVS, сетевой стек и запускает подключение к Wi-Fi (STA).
void wifi_init(void);

// Ждёт подключения (получения IP) не дольше timeout. true — подключены.
bool wifi_wait_connected(TickType_t timeout);
