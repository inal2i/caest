# caeppaer

Тонкий клиент голосового AI-ассистента на ESP32-S3. Название — «цæппæр» («кнопка» по-осетински).

## Платформа

- Чип: **ESP32-S3** (target `esp32s3`)
- Фреймворк: ESP-IDF (установлен в `~/esp/esp-idf`)
- Плата: ESP32-S3-DevKitC-1 (адресуемый RGB-светодиод WS2812 на GPIO 48)

## Команды

Перед работой с `idf.py` активировать окружение:

```bash
source ~/esp/esp-idf/export.sh
```

- `idf.py build` — сборка
- `idf.py flash monitor` — прошивка и монитор порта (выход из монитора: Ctrl+])
- `idf.py menuconfig` — конфигурация (настройки blink — в меню "Caeppaer Blink Configuration")
- `idf.py fullclean` — полная очистка сборки

## Структура

- `main/caeppaer.c` — точка входа (`app_main`), сейчас — blink на RGB-светодиоде
- `main/Kconfig.projbuild` — опции конфигурации приложения (тип LED, GPIO, период)
- `main/idf_component.yml` — зависимости из component registry (`espressif/led_strip`)
- `sdkconfig` — генерируется, вручную не редактировать (менять через menuconfig или `sdkconfig.defaults`)

## Соглашения

- Прошивку (`flash`) и монитор не запускать без явной просьбы пользователя.
