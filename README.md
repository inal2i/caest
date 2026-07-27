# caeppaer

Тонкий клиент голосового AI-ассистента на ESP32-S3. Название — «цæппæр» («кнопка» по-осетински).

## Платформа

- Чип: **ESP32-S3** (target `esp32s3`)
- Фреймворк: ESP-IDF
- Плата: ESP32-S3-DevKitC-1 (адресуемый RGB-светодиод WS2812 на GPIO 48)

## Подключение микрофона (I2S, INMP441)

| INMP441 | ESP32-S3 (по умолчанию) | Назначение |
|---|---|---|
| VDD | 3.3V | Питание (только 3.3V, не 5V) |
| GND | GND | Общий провод |
| L/R | GND | Выбор канала — левый слот (жёстко задан в коде) |
| WS (LRCL) | GPIO5 | Word Select |
| SCK (BCLK) | GPIO4 | Bit Clock |
| SD (DOUT) | GPIO6 | Данные |

```
            INMP441                     ESP32-S3
         ┌───────────┐               ┌───────────┐
   3.3V ─┤ VDD        │               │            │
    GND ─┤ GND        │               │            │
    GND ─┤ L/R        │               │            │
         │        WS  ├───────────────┤ GPIO5      │
         │        SCK ├───────────────┤ GPIO4      │
         │        SD  ├───────────────┤ GPIO6      │
         └───────────┘               └───────────┘
```

Пины и частота дискретизации настраиваются в `idf.py menuconfig` →
**Caeppaer Microphone Configuration**. GPIO4/5/6 свободны на DevKitC-1 и не
пересекаются с уже занятыми GPIO0 (кнопка BOOT) и GPIO48 (RGB-светодиод).

L/R обязательно подтянуть именно к GND — иначе микрофон отдаёт данные в
правом слоте, а код читает левый, и при исправном подключении будет тишина.

## Команды

Перед работой с `idf.py` активировать окружение:

```bash
source ~/esp/esp-idf/export.sh
```

- `idf.py build` — сборка
- `idf.py flash monitor` — прошивка и монитор порта (выход из монитора: Ctrl+])
- `idf.py menuconfig` — конфигурация (LED — в меню "Caeppaer Blink Configuration",
  микрофон — в "Caeppaer Microphone Configuration")
- `idf.py fullclean` — полная очистка сборки

## Структура

- `main/caeppaer.c` — точка входа (`app_main`)
- `main/led.c` / `led.h` — индикация на RGB-светодиоде (моргание, «дыхание», пульсация)
- `main/mic.c` / `mic.h` — микрофон INMP441 по I2S: инициализация, самопроверка
  подключения, живой мониторинг уровня сигнала; во время работы сам зажигает
  быструю зелёную пульсацию на светодиоде
- `main/wifi.c` / `wifi.h` — подключение к Wi-Fi
- `main/assistant.c` / `assistant.h` — запрос к AI-ассистенту (текстом и
  голосом), разбор JSON-ответа `/api/voice` (аудио-ответ распознаётся, но
  проигрывать его нечем — данные отбрасываются)
- `main/settings.c` / `settings.h` — настройки устройства (режим конфигурации)
- `main/captive_portal.c` / `captive_portal.h` — captive portal для настройки Wi-Fi
- `main/Kconfig.projbuild` — опции конфигурации приложения
- `main/idf_component.yml` — зависимости из component registry (`espressif/led_strip`)
- `sdkconfig` — генерируется, вручную не редактировать (менять через menuconfig или `sdkconfig.defaults`)

## Соглашения

- Прошивку (`flash`) и монитор не запускать без явной просьбы пользователя.
