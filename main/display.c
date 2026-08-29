#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_gc9a01.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "qrcode.h"

#include "display.h"

#define DISPLAY_WIDTH  240
#define DISPLAY_HEIGHT 240

// 40 МГц уверенно держат и контроллер, и короткие провода; при артефактах
// на длинных дюпон-проводах в первую очередь снижать эту частоту
#define DISPLAY_PIXEL_CLOCK_HZ (40 * 1000 * 1000)

// Кадр отправляется полосами: полный кадр (240*240*2 = 112.5 КБ) не влезает
// во внутреннюю DMA-память без риска фрагментации, а PSRAM для SPI DMA
// использовать не хочется. 48 строк — 5 полос по 22.5 КБ
#define DISPLAY_STRIPE_ROWS 48

// --- Геометрия глаза (экран 240x240, центр 120,120) ---
// Монохромный «неоновый» стиль: фон и склера чёрные, видны только
// светящиеся контуры — кольцо по границе радужки, зрачок и линия век
#define EYE_CX 120
#define EYE_CY 120
#define EYE_IRIS_R      64  // граница радужки — неоновое кольцо этого радиуса
#define EYE_RING_W       6  // толщина яркой части кольца
#define EYE_PUPIL_R     26  // зрачок — неоновый круг
#define EYE_PUPIL_DOT_R  9  // чёрная точка по центру зрачка
#define EYE_LID_EDGE     6  // толщина яркой линии века на границе с глазом
#define EYE_GLOW_W       6  // ширина тусклого «свечения» вокруг ярких элементов

// Пиксельный стиль: изображение семплируется крупными блоками — один
// «пиксель» глаза занимает EYE_PIXEL_SIZE x EYE_PIXEL_SIZE точек экрана,
// между блоками тёмный зазор EYE_PIXEL_GAP точек (как у LED-матрицы;
// 0 — сплошные блоки). Толщины контуров выше подобраны под размер блока.
// DISPLAY_STRIPE_ROWS должен быть кратен EYE_PIXEL_SIZE
#define EYE_PIXEL_SIZE   6
#define EYE_PIXEL_GAP    1
// Веки — круглые дуги, проходящие через фиксированные уголки глаза
// (±EYE_LID_W по x, y=0) с «стрелой» открытия open_half_px в центре —
// уголки не сдвигаются к центру при закрытии, меняется только кривизна
// дуги (при open_half_px=0 дуга вырождается в прямую линию через уголки)
#define EYE_LID_W      118
#define EYE_OPEN_MAX   100

// Моргание: время закрытия/открытия века определяется временем отрисовки
// кадра (искусственной задержки между кадрами нет), поэтому меньше кадров
// в переходе — быстрее движение век
#define EYE_BLINK_STEPS    3
#define EYE_BLINK_HOLD_MS  90  // пауза с сомкнутыми веками
#define EYE_BLINK_GAP_MS   350 // пауза между морганиями подряд

// Неоновый цвет (яркое ядро и тусклый ореол свечения)
#define EYE_NEON_BRIGHT rgb565(0x00, 0xFF, 0xCC)
#define EYE_NEON_DIM    rgb565(0x00, 0x50, 0x40)
#define EYE_BLACK       rgb565(0x00, 0x00, 0x00)

// --- QR-код режима настройки: показывается вместо радужки со зрачком,
// пока открыта глазная щель. Печатается модуль-в-блок (без масштабирования)
// той же пиксельной сеткой, что и остальной глаз (EYE_PIXEL_SIZE), поэтому
// каждый модуль QR остаётся чётким блоком — это важно для распознаваемости
// камерой телефона. Схема "HTTP://..." (заглавными） укладывается в
// буквенно-цифровой режим кодирования QR — самый компактный ---
#define DISPLAY_QR_TEXT "HTTP://192.168.4.1/"
// Верхняя граница версии QR только ограничивает временный буфер генерации;
// фактическая версия подбирается библиотекой по длине текста (для строки
// выше это версия 1, 21x21 модуль) — с запасом на случай, если адрес
// когда-нибудь станет длиннее
#define DISPLAY_QR_MAX_VERSION 4
#define DISPLAY_QR_MAX_SIDE (17 + 4 * DISPLAY_QR_MAX_VERSION)

// --- Фоновая анимация вне морганий: случайные микро-движения зрачка
// (саккады) и периодические самопроизвольные моргания ---
#define EYE_SACCADE_MAX_OFFSET   20  // макс. смещение зрачка от центра, px
#define EYE_SACCADE_MOVE_MIN_MS  80  // длительность броска взгляда
#define EYE_SACCADE_MOVE_MAX_MS  200
#define EYE_SACCADE_HOLD_MIN_MS  400 // пауза фиксации взгляда между бросками
#define EYE_SACCADE_HOLD_MAX_MS  5000
#define EYE_IDLE_BLINK_MIN_MS   2000 // интервал между самопроизвольными морганиями
#define EYE_IDLE_BLINK_MAX_MS  11000
#define EYE_IDLE_TICK_MS          30 // период опроса фоновой задачи (кадр анимации)
#define EYE_DEG2RAD 0.017453292f
#define EYE_RAD2DEG 57.295780f

// --- Режим «раздумья»: пока отправлен запрос на сервер и ожидается ответ,
// кольцо радужки, зрачок и веко вместо однотонного неонового цвета
// переливаются цветовыми секторами радуги, вращающимися вокруг центра
// зрачка. Сам зрачок смотрит вверх и вместо полной неподвижности (как в
// остальное время заморозки глаза после нажатия кнопки, см.
// display_eye_notify_button_press_from_isr) слегка и случайно блуждает
// влево-вправо — как у настоящего глаза, «бегающего» при раздумье ---
#define EYE_THINK_PUPIL_DY        -14 // зрачок смотрит вверх (px от центра)
#define EYE_THINK_ROT_DEG_TICK      8 // скорость вращения радужных секторов, град/тик
#define EYE_THINK_GLOW_VALUE      0.3f // яркость радужного цвета в зоне свечения
#define EYE_THINK_DX_MAX_OFFSET     6 // макс. отклонение зрачка влево-вправо, px
#define EYE_THINK_DX_MOVE_MIN_MS   80 // длительность броска взгляда влево-вправо
#define EYE_THINK_DX_MOVE_MAX_MS  180
#define EYE_THINK_DX_HOLD_MIN_MS  400 // пауза фиксации взгляда между бросками
#define EYE_THINK_DX_HOLD_MAX_MS 1400

// Длительность плавного перехода цвета радужки/зрачка/века между обычным
// неоновым и радужным (режим «раздумья») при смене режима — см.
// s_color_blend и eye_update_color_blend
#define EYE_COLOR_TRANSITION_MS 500

// --- Режим «озвучивания»: пока проигрывается аудио-ответ через ЦАП,
// зрачок неподвижно стоит по центру обычным неоновым цветом (в отличие от
// режима «раздумья» — без радуги и без взгляда вверх) и пульсирует
// диаметром в такт мгновенной громкости, которую сообщает speaker.c через
// display_eye_set_talking_level() ---
#define EYE_TALK_PUPIL_MAX_R    42.0f // радиус зрачка на пике громкости, px
#define EYE_TALK_SMOOTH_ALPHA   0.35f // сглаживание пульсации (0..1: больше — отзывчивее, меньше — плавнее)

// --- Режим «прослушивания»: пока микрофон записывает фразу, зрачок
// неподвижно стоит по центру обычным неоновым цветом и пульсирует
// диаметром в такт мгновенной громкости входного сигнала, которую
// сообщает mic.c через display_eye_set_listening_level() — визуально то
// же самое, что и режим «озвучивания» (EYE_TALK_*), только источник
// уровня другой (вход микрофона вместо выхода ЦАП) ---
#define EYE_LISTEN_PUPIL_MAX_R  42.0f // радиус зрачка на пике громкости, px
#define EYE_LISTEN_SMOOTH_ALPHA 0.35f // сглаживание пульсации (0..1: больше — отзывчивее, меньше — плавнее)

static const char *TAG = "caest_display";

static esp_lcd_panel_handle_t s_panel;
static uint16_t *s_stripe_buf;
static SemaphoreHandle_t s_trans_done;

// RGB565 с перестановкой байтов: SPI шлёт байты по порядку адресов, а
// GC9A01 ждёт старший байт цвета первым
static inline uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    uint16_t c = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
    return (uint16_t)((c >> 8) | (c << 8));
}

// Цвет радуги для угла hue_deg (0..360, произвольный вход нормализуется)
// при насыщенности 1.0 и заданной яркости value (0..1) — используется для
// вращающихся цветовых секторов режима «раздумья» (см. EYE_THINK_*)
static uint16_t hue_to_rgb565(float hue_deg, float value)
{
    hue_deg = fmodf(hue_deg, 360.0f);
    if (hue_deg < 0.0f) {
        hue_deg += 360.0f;
    }
    float c = value;
    float x = c * (1.0f - fabsf(fmodf(hue_deg / 60.0f, 2.0f) - 1.0f));
    float r, g, b;
    if (hue_deg < 60.0f)       { r = c; g = x; b = 0.0f; }
    else if (hue_deg < 120.0f) { r = x; g = c; b = 0.0f; }
    else if (hue_deg < 180.0f) { r = 0.0f; g = c; b = x; }
    else if (hue_deg < 240.0f) { r = 0.0f; g = x; b = c; }
    else if (hue_deg < 300.0f) { r = x; g = 0.0f; b = c; }
    else                       { r = c; g = 0.0f; b = x; }
    return rgb565((uint8_t)(r * 255.0f), (uint8_t)(g * 255.0f), (uint8_t)(b * 255.0f));
}

// Линейная интерполяция между двумя цветами rgb565 (уже с переставленными
// байтами для SPI, см. rgb565()) — используется для плавного перехода
// между обычным неоновым цветом и радужным цветом режима «раздумья»
// (см. s_color_blend/EYE_COLOR_TRANSITION_MS)
static uint16_t rgb565_lerp(uint16_t c1, uint16_t c2, float t)
{
    if (t <= 0.0f) {
        return c1;
    }
    if (t >= 1.0f) {
        return c2;
    }
    uint16_t u1 = (uint16_t)((c1 >> 8) | (c1 << 8));
    uint16_t u2 = (uint16_t)((c2 >> 8) | (c2 << 8));
    int r1 = (u1 >> 8) & 0xF8, g1 = (u1 >> 3) & 0xFC, b1 = (u1 << 3) & 0xF8;
    int r2 = (u2 >> 8) & 0xF8, g2 = (u2 >> 3) & 0xFC, b2 = (u2 << 3) & 0xF8;
    uint8_t r = (uint8_t)(r1 + (r2 - r1) * t);
    uint8_t g = (uint8_t)(g1 + (g2 - g1) * t);
    uint8_t b = (uint8_t)(b1 + (b2 - b1) * t);
    return rgb565(r, g, b);
}

static bool on_color_trans_done(esp_lcd_panel_io_handle_t io,
                                esp_lcd_panel_io_event_data_t *edata, void *user_ctx)
{
    BaseType_t higher_prio_woken = pdFALSE;
    xSemaphoreGiveFromISR(s_trans_done, &higher_prio_woken);
    return higher_prio_woken == pdTRUE;
}

esp_err_t display_init(void)
{
    s_trans_done = xSemaphoreCreateBinary();
    if (s_trans_done == NULL) {
        return ESP_ERR_NO_MEM;
    }

    s_stripe_buf = heap_caps_malloc(DISPLAY_WIDTH * DISPLAY_STRIPE_ROWS * sizeof(uint16_t),
                                    MALLOC_CAP_DMA);
    if (s_stripe_buf == NULL) {
        ESP_LOGE(TAG, "Не удалось выделить DMA-буфер полосы кадра");
        return ESP_ERR_NO_MEM;
    }

    spi_bus_config_t bus_cfg = {
        .sclk_io_num = CONFIG_DISPLAY_SPI_SCLK_GPIO,
        .mosi_io_num = CONFIG_DISPLAY_SPI_MOSI_GPIO,
        .miso_io_num = -1,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = DISPLAY_WIDTH * DISPLAY_STRIPE_ROWS * sizeof(uint16_t),
    };
    esp_err_t err = spi_bus_initialize(SPI2_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_initialize: %s", esp_err_to_name(err));
        return err;
    }

    esp_lcd_panel_io_spi_config_t io_cfg = {
        .dc_gpio_num = CONFIG_DISPLAY_DC_GPIO,
        .cs_gpio_num = CONFIG_DISPLAY_SPI_CS_GPIO,
        .pclk_hz = DISPLAY_PIXEL_CLOCK_HZ,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .spi_mode = 0,
        .trans_queue_depth = 4,
        .on_color_trans_done = on_color_trans_done,
    };
    esp_lcd_panel_io_handle_t io = NULL;
    err = esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI2_HOST, &io_cfg, &io);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_new_panel_io_spi: %s", esp_err_to_name(err));
        return err;
    }

    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = CONFIG_DISPLAY_RST_GPIO,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR,
        .bits_per_pixel = 16,
    };
    err = esp_lcd_new_panel_gc9a01(io, &panel_cfg, &s_panel);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_new_panel_gc9a01: %s", esp_err_to_name(err));
        return err;
    }

    ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));
    // GC9A01 без инверсии показывает цвета негативом
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(s_panel, true));
    // Без этого изображение зеркалится по горизонтали (незаметно для
    // симметричных зрачка/радужки, но переворачивает текст и QR-код)
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(s_panel, true, false));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(s_panel, true));

#if CONFIG_DISPLAY_BL_GPIO >= 0
    gpio_config_t bl_cfg = {
        .pin_bit_mask = 1ULL << CONFIG_DISPLAY_BL_GPIO,
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&bl_cfg));
    gpio_set_level(CONFIG_DISPLAY_BL_GPIO, 1);
#endif

    ESP_LOGI(TAG, "GC9A01 240x240 готов (SCLK=%d MOSI=%d CS=%d DC=%d RST=%d BL=%d)",
             CONFIG_DISPLAY_SPI_SCLK_GPIO, CONFIG_DISPLAY_SPI_MOSI_GPIO,
             CONFIG_DISPLAY_SPI_CS_GPIO, CONFIG_DISPLAY_DC_GPIO,
             CONFIG_DISPLAY_RST_GPIO, CONFIG_DISPLAY_BL_GPIO);
    return ESP_OK;
}

// Граница века (расстояние по y от центральной линии глаза) в каждой
// колонке экрана для текущего кадра — круглая дуга через фиксированные
// уголки, пересчитывается в eye_draw_frame
static float s_lid_open[DISPLAY_WIDTH];

// Текущее смещение радужки со зрачком от центра глаза («взгляд») — веки
// от него не зависят, двигается вся цветная часть глаза как единое целое
static int s_pupil_dx, s_pupil_dy;

// Режим «раздумья» (см. EYE_THINK_*): пока true, кольцо радужки и зрачок
// красятся вращающимся цветом радуги вместо EYE_NEON_BRIGHT/DIM, угол
// поворота — s_thinking_phase (в градусах, наращивается фоновой задачей)
static volatile bool s_eye_thinking;
static float s_thinking_phase;

// Плавный переход цвета радужки/зрачка/века между обычным неоновым (0.0)
// и радужным режима «раздумья» (1.0) — см. EYE_COLOR_TRANSITION_MS.
// Подтягивается к цели самой фоновой задачей глаза (eye_idle_task) через
// eye_update_color_blend на каждом тике, поэтому смена s_eye_thinking не
// дёргает цвет мгновенно, а плавно перетекает за EYE_COLOR_TRANSITION_MS
static float s_color_blend;

// Режим «озвучивания» (см. EYE_TALK_*): пока true, зрачок стоит по центру
// и пульсирует радиусом s_talk_pupil_r вместо EYE_PUPIL_R. Целевой уровень
// громкости выставляется извне (speaker.c) в s_talk_target_level,
// сглаженный текущий радиус s_talk_pupil_r считает только сама фоновая
// задача глаза (eye_idle_task) — как и s_thinking_phase выше
static volatile bool s_eye_talking;
static volatile float s_talk_target_level;
static float s_talk_pupil_r = EYE_PUPIL_R;

// Режим «прослушивания» (см. EYE_LISTEN_*) — устроен зеркально режиму
// «озвучивания» выше, источник уровня — mic.c вместо speaker.c
static volatile bool s_eye_listening;
static volatile float s_listen_target_level;
static float s_listen_pupil_r = EYE_PUPIL_R;

// Содержимое, рисуемое внутри открытой глазной щели вместо радужки со
// зрачком. Переключение между режимами всегда идёт через eye_reveal_mode:
// новый режим подставляется на сомкнутых веках, поэтому смена содержимого
// на экране видна только во время открытия века (см. display.h)
typedef enum {
    EYE_MODE_NORMAL = 0, // радужка, зрачок — обычный «живой» глаз
    EYE_MODE_WIFI_PROMPT, // значок wifi + «ПОДКЛЮЧИТЕСЬ К CAEST»
    EYE_MODE_QR, // QR-код на страницу настройки
} eye_mode_t;

static volatile eye_mode_t s_eye_mode = EYE_MODE_NORMAL;
// Режим, ожидающий показа через eye_reveal_mode — выставляется извне
// (display_eye_show_*), забирается фоновой задачей глаза на следующем
// тике. -1 — переключение не запрошено
static volatile int s_pending_mode = -1;

static uint8_t s_qr_bits[DISPLAY_QR_MAX_SIDE][DISPLAY_QR_MAX_SIDE];
static int s_qr_side;

// --- Мини-шрифт 5x7 для режима EYE_MODE_WIFI_PROMPT: только те буквы,
// что нужны для «ПОДКЛЮЧИТЕСЬ К CAEST» (заглавные — так кириллица на
// таком маленьком растре читается заметно увереннее строчной) ---
#define WIFI_FONT_COLS 5
#define WIFI_FONT_ROWS 7
#define WIFI_FONT_SCALE 2 // масштаб при выводе на экран, в пикселях на растровую точку
#define WIFI_FONT_GAP    1 // зазор между буквами (в растровых точках, до масштабирования)

typedef const char *const wifi_glyph_t[WIFI_FONT_ROWS];

static const wifi_glyph_t WIFI_GLYPH_SPACE = {
    ".....", ".....", ".....", ".....", ".....", ".....", "....."};
static const wifi_glyph_t WIFI_GLYPH_P = { // П
    "#####", "#...#", "#...#", "#...#", "#...#", "#...#", "#...#"};
static const wifi_glyph_t WIFI_GLYPH_O = { // О
    ".###.", "#...#", "#...#", "#...#", "#...#", "#...#", ".###."};
static const wifi_glyph_t WIFI_GLYPH_D = { // Д
    ".###.", "#...#", "#...#", "#...#", "#...#", "#####", "#.#.#"};
static const wifi_glyph_t WIFI_GLYPH_K = { // К
    "#...#", "#..#.", "#.#..", "##...", "#.#..", "#..#.", "#...#"};
static const wifi_glyph_t WIFI_GLYPH_L = { // Л
    "..#..", ".#.#.", ".#.#.", "#...#", "#...#", "#...#", "#...#"};
static const wifi_glyph_t WIFI_GLYPH_YU = { // Ю
    "#..#.", "#.#.#", "###.#", "###.#", "###.#", "#.#.#", "#..#."};
static const wifi_glyph_t WIFI_GLYPH_CH = { // Ч
    "#...#", "#...#", "#...#", ".####", "....#", "....#", "....#"};
static const wifi_glyph_t WIFI_GLYPH_I = { // И
    "#...#", "#...#", "#..##", "#.#.#", "##..#", "#...#", "#...#"};
static const wifi_glyph_t WIFI_GLYPH_T = { // Т/T (общий для кириллицы и латиницы)
    "#####", "..#..", "..#..", "..#..", "..#..", "..#..", "..#.."};
static const wifi_glyph_t WIFI_GLYPH_E = { // Е/E (общий для кириллицы и латиницы)
    "#####", "#....", "#....", "####.", "#....", "#....", "#####"};
static const wifi_glyph_t WIFI_GLYPH_C = { // С/C (общий для кириллицы и латиницы)
    ".###.", "#....", "#....", "#....", "#....", "#....", ".###."};
static const wifi_glyph_t WIFI_GLYPH_SOFT = { // Ь
    "#....", "#....", "#....", "#.##.", "#.#.#", "#.#.#", "#.##."};
static const wifi_glyph_t WIFI_GLYPH_A = { // A (латинская)
    ".###.", "#...#", "#...#", "#####", "#...#", "#...#", "#...#"};
static const wifi_glyph_t WIFI_GLYPH_S = { // S (латинская)
    ".####", "#....", "#....", ".###.", "....#", "....#", "####."};

// «ПОДКЛЮЧИТЕСЬ»
static const wifi_glyph_t *const WIFI_LINE1[] = {
    &WIFI_GLYPH_P, &WIFI_GLYPH_O, &WIFI_GLYPH_D, &WIFI_GLYPH_K, &WIFI_GLYPH_L,
    &WIFI_GLYPH_YU, &WIFI_GLYPH_CH, &WIFI_GLYPH_I, &WIFI_GLYPH_T, &WIFI_GLYPH_E,
    &WIFI_GLYPH_C, &WIFI_GLYPH_SOFT,
};
// «К CAEST»
static const wifi_glyph_t *const WIFI_LINE2[] = {
    &WIFI_GLYPH_K, &WIFI_GLYPH_SPACE, &WIFI_GLYPH_C, &WIFI_GLYPH_A,
    &WIFI_GLYPH_E, &WIFI_GLYPH_S, &WIFI_GLYPH_T,
};

#define WIFI_LINE1_TOP_Y 115
#define WIFI_LINE2_TOP_Y 137

// true и *outc, если (x,y) попадает в зажжённую точку одной из букв
// строки glyphs (count букв), верх строки — line_top_y, строка
// центрируется по горизонтали относительно center_x
static bool wifi_line_pixel(const wifi_glyph_t *const *glyphs, int count,
                            int line_top_y, int center_x, int x, int y,
                            uint16_t *outc)
{
    int cell_w = (WIFI_FONT_COLS + WIFI_FONT_GAP) * WIFI_FONT_SCALE;
    int total_w = count * cell_w - WIFI_FONT_GAP * WIFI_FONT_SCALE;
    int rel_x = x - (center_x - total_w / 2);
    int rel_y = y - line_top_y;
    if (rel_x < 0 || rel_x >= total_w || rel_y < 0 || rel_y >= WIFI_FONT_ROWS * WIFI_FONT_SCALE) {
        return false;
    }
    int glyph_idx = rel_x / cell_w;
    int gx = rel_x % cell_w;
    int col = gx / WIFI_FONT_SCALE;
    if (glyph_idx >= count || col >= WIFI_FONT_COLS) {
        return false; // зазор между буквами
    }
    int row = rel_y / WIFI_FONT_SCALE;
    if ((*glyphs[glyph_idx])[row][col] != '#') {
        return false;
    }
    *outc = EYE_NEON_BRIGHT;
    return true;
}

// Процедурный значок wifi: точка и три дуги-«веера» над ней внутри
// раствора WIFI_ICON_CONE_DEG от вертикали — тем же способом, что и
// остальные элементы глаза (сравнение с квадратом расстояния/дистанцией)
#define WIFI_ICON_CX EYE_CX
#define WIFI_ICON_DOT_CY 96
#define WIFI_ICON_DOT_R 4
#define WIFI_ICON_RING_W 3.0f
#define WIFI_ICON_CONE_DEG 50.0f
#define WIFI_RAD2DEG 57.295780f

static bool wifi_icon_pixel(int x, int y, uint16_t *outc)
{
    int dx = x - WIFI_ICON_CX;
    int dy = y - WIFI_ICON_DOT_CY;
    int d2 = dx * dx + dy * dy;
    if (d2 <= WIFI_ICON_DOT_R * WIFI_ICON_DOT_R) {
        *outc = EYE_NEON_BRIGHT;
        return true;
    }
    if (dy >= 0) {
        return false; // дуги рисуются только выше точки
    }

    float dist = sqrtf((float)d2);
    float angle_deg = atan2f(fabsf((float)dx), (float)(-dy)) * WIFI_RAD2DEG;
    if (angle_deg > WIFI_ICON_CONE_DEG) {
        return false;
    }

    static const float radii[] = {12.0f, 22.0f, 32.0f};
    for (size_t i = 0; i < sizeof(radii) / sizeof(radii[0]); i++) {
        if (fabsf(dist - radii[i]) <= WIFI_ICON_RING_W / 2.0f) {
            *outc = EYE_NEON_BRIGHT;
            return true;
        }
    }
    return false;
}

// Значок wifi и обе строки текста режима EYE_MODE_WIFI_PROMPT
static inline uint16_t eye_wifi_prompt_pixel(int x, int y)
{
    uint16_t c;
    if (wifi_icon_pixel(x, y, &c)) {
        return c;
    }
    if (wifi_line_pixel(WIFI_LINE1, sizeof(WIFI_LINE1) / sizeof(WIFI_LINE1[0]),
                        WIFI_LINE1_TOP_Y, EYE_CX, x, y, &c)) {
        return c;
    }
    if (wifi_line_pixel(WIFI_LINE2, sizeof(WIFI_LINE2) / sizeof(WIFI_LINE2[0]),
                        WIFI_LINE2_TOP_Y, EYE_CX, x, y, &c)) {
        return c;
    }
    return EYE_BLACK;
}

// Цвет пикселя глаза; граница век берётся из s_lid_open, смещение
// радужки+зрачка — из s_pupil_dx/s_pupil_dy
// Насколько глубоко пиксель (x,y) «утоплен» под линию века: >0 — под
// веком (величина — насколько глубоко, для полос неон/тускло/чёрный),
// <=0 — внутри открытой глазной щели. Общая для eye_pixel и для
// блочной отрисовки века в eye_draw_frame
static inline float eye_lid_over(int x, int y)
{
    return (float)abs(y - EYE_CY) - s_lid_open[x];
}

static inline uint16_t eye_pixel(int x, int y)
{
    static const int ring_out2 = EYE_IRIS_R * EYE_IRIS_R;
    static const int ring_in2 = (EYE_IRIS_R - EYE_RING_W) * (EYE_IRIS_R - EYE_RING_W);
    static const int ring_glow_out2 = (EYE_IRIS_R + EYE_GLOW_W) * (EYE_IRIS_R + EYE_GLOW_W);
    static const int ring_glow_in2 =
        (EYE_IRIS_R - EYE_RING_W - EYE_GLOW_W) * (EYE_IRIS_R - EYE_RING_W - EYE_GLOW_W);
    // В режиме «озвучивания» или «прослушивания» радиус зрачка пульсирует
    // (s_talk_pupil_r/s_listen_pupil_r), в остальное время — фиксированный
    // EYE_PUPIL_R
    float pupil_r = s_eye_talking ? s_talk_pupil_r
                    : s_eye_listening ? s_listen_pupil_r
                    : (float)EYE_PUPIL_R;
    int pupil_r2 = (int)(pupil_r * pupil_r);
    int pupil_glow2 = (int)((pupil_r + EYE_GLOW_W) * (pupil_r + EYE_GLOW_W));
    static const int dot_r2 = EYE_PUPIL_DOT_R * EYE_PUPIL_DOT_R;

    int dx = x - EYE_CX;
    int dy = y - EYE_CY;

    // Радужка (кольцо) и зрачок с точкой двигаются вместе — все три
    // считаются от одного смещённого центра
    int pdx = dx - s_pupil_dx;
    int pdy = dy - s_pupil_dy;
    int pr2 = pdx * pdx + pdy * pdy;

    // В режиме «раздумья» угол вокруг центра зрачка (а не геометрического
    // центра глаза — зрачок сам немного блуждает, см. EYE_THINK_DX_*) задаёт
    // оттенок радуги — общий для века, радужки и зрачка, вместе с
    // нарастающим s_thinking_phase получаются цветовые секторы, вращающиеся
    // вокруг центра, а не заливка одним цветом
    float think_hue = atan2f((float)pdy, (float)pdx) * EYE_RAD2DEG + s_thinking_phase;

    float over = eye_lid_over(x, y);
    if (over > 0.0f) {
        // Веко: неоновая дуга по границе глазной щели с ореолом,
        // дальше от щели — чернота сомкнутого века
        if (over <= EYE_LID_EDGE) {
            return rgb565_lerp(EYE_NEON_BRIGHT, hue_to_rgb565(think_hue, 1.0f), s_color_blend);
        }
        if (over <= EYE_LID_EDGE + EYE_GLOW_W) {
            return rgb565_lerp(EYE_NEON_DIM, hue_to_rgb565(think_hue, EYE_THINK_GLOW_VALUE), s_color_blend);
        }
        return EYE_BLACK;
    }

    if (s_eye_mode == EYE_MODE_QR) {
        // Модуль-в-блок: блок текущего пикселя сопоставляется напрямую
        // клетке QR-кода той же сетки, без интерполяции — за пределами
        // QR-кода внутри открытой щели просто чернота
        static const int blocks = DISPLAY_WIDTH / EYE_PIXEL_SIZE;
        int qx = x / EYE_PIXEL_SIZE - blocks / 2 + s_qr_side / 2;
        int qy = y / EYE_PIXEL_SIZE - blocks / 2 + s_qr_side / 2;
        if (qx >= 0 && qx < s_qr_side && qy >= 0 && qy < s_qr_side && s_qr_bits[qy][qx]) {
            return EYE_NEON_BRIGHT;
        }
        return EYE_BLACK;
    }

    if (s_eye_mode == EYE_MODE_WIFI_PROMPT) {
        return eye_wifi_prompt_pixel(x, y);
    }

    if (pr2 <= dot_r2) {
        return EYE_BLACK; // точка по центру зрачка
    }
    if (pr2 <= pupil_r2) {
        return rgb565_lerp(EYE_NEON_BRIGHT, hue_to_rgb565(think_hue, 1.0f), s_color_blend); // зрачок
    }
    if (pr2 <= pupil_glow2) {
        return rgb565_lerp(EYE_NEON_DIM, hue_to_rgb565(think_hue, EYE_THINK_GLOW_VALUE),
                           s_color_blend); // свечение вокруг зрачка
    }
    if (pr2 <= ring_out2 && pr2 >= ring_in2) {
        return rgb565_lerp(EYE_NEON_BRIGHT, hue_to_rgb565(think_hue, 1.0f), s_color_blend); // кольцо по границе радужки
    }
    if (pr2 <= ring_glow_out2 && pr2 >= ring_glow_in2) {
        return rgb565_lerp(EYE_NEON_DIM, hue_to_rgb565(think_hue, EYE_THINK_GLOW_VALUE),
                           s_color_blend); // свечение вокруг кольца
    }
    return EYE_BLACK; // склера и фон — чёрные
}

// Рисует полный кадр глаза с заданной полувысотой глазной щели (в центре;
// 0 — веки сомкнуты, EYE_OPEN_MAX — открыт), полосами через DMA-буфер
static esp_err_t eye_draw_frame(int open_half_px)
{
    // Круглая дуга через уголки (-EYE_LID_W,0) и (EYE_LID_W,0) со
    // «стрелой» open_half_px в центре: радиус и центр дуги, найденные из
    // условия прохождения через оба уголка и вершину — уголки остаются
    // на месте при любом open_half_px, меняется только кривизна дуги
    float h = (float)open_half_px;
    for (int x = 0; x < DISPLAY_WIDTH; x++) {
        float dx = (float)(x - EYE_CX);
        if (h <= 0.0f || fabsf(dx) >= EYE_LID_W) {
            s_lid_open[x] = 0.0f;
            continue;
        }
        float w2 = (float)(EYE_LID_W * EYE_LID_W);
        float r = (w2 + h * h) / (2.0f * h);
        float yc = (h * h - w2) / (2.0f * h);
        float disc = fmaxf(r * r - dx * dx, 0.0f);
        s_lid_open[x] = fmaxf(yc + sqrtf(disc), 0.0f);
    }

    // Готовая строка блоков текущего блочного ряда (с зазорами по x)
    static uint16_t s_block_row[DISPLAY_WIDTH];

    for (int y0 = 0; y0 < DISPLAY_HEIGHT; y0 += DISPLAY_STRIPE_ROWS) {
        uint16_t *p = s_stripe_buf;
        for (int y = y0; y < y0 + DISPLAY_STRIPE_ROWS; y++) {
            if (s_eye_mode == EYE_MODE_WIFI_PROMPT) {
                // Веко остаётся крупноблочным, как и в остальных режимах
                // (класс блока решается по его центру); а вот внутри
                // открытой глазной щели семплируем каждый экранный пиксель
                // отдельно — иначе мелкие значок и буквы превращаются в
                // нечитаемое пятно
                for (int x = 0; x < DISPLAY_WIDTH; x++) {
                    int bx = (x / EYE_PIXEL_SIZE) * EYE_PIXEL_SIZE + EYE_PIXEL_SIZE / 2;
                    int by = (y / EYE_PIXEL_SIZE) * EYE_PIXEL_SIZE + EYE_PIXEL_SIZE / 2;
                    if (eye_lid_over(bx, by) > 0.0f) {
                        int xi = x % EYE_PIXEL_SIZE;
                        int yi = y % EYE_PIXEL_SIZE;
                        *p++ = (xi < EYE_PIXEL_GAP || yi < EYE_PIXEL_GAP)
                                   ? EYE_BLACK : eye_pixel(bx, by);
                    } else {
                        *p++ = eye_wifi_prompt_pixel(x, y);
                    }
                }
                continue;
            }
            // Цвет каждого блока берётся в его центре; строка блоков
            // пересчитывается на первой строке каждого блочного ряда
            if (y % EYE_PIXEL_SIZE == 0) {
                int by = y + EYE_PIXEL_SIZE / 2;
                for (int x = 0; x < DISPLAY_WIDTH; x += EYE_PIXEL_SIZE) {
                    uint16_t c = eye_pixel(x + EYE_PIXEL_SIZE / 2, by);
                    for (int i = 0; i < EYE_PIXEL_SIZE && x + i < DISPLAY_WIDTH; i++) {
                        s_block_row[x + i] = (i < EYE_PIXEL_GAP) ? EYE_BLACK : c;
                    }
                }
            }
            if (y % EYE_PIXEL_SIZE < EYE_PIXEL_GAP) {
                // Горизонтальный зазор между блочными рядами
                for (int x = 0; x < DISPLAY_WIDTH; x++) {
                    *p++ = EYE_BLACK;
                }
            } else {
                memcpy(p, s_block_row, sizeof(s_block_row));
                p += DISPLAY_WIDTH;
            }
        }
        esp_err_t err = esp_lcd_panel_draw_bitmap(s_panel, 0, y0, DISPLAY_WIDTH,
                                                  y0 + DISPLAY_STRIPE_ROWS, s_stripe_buf);
        if (err != ESP_OK) {
            return err;
        }
        // Буфер один — дожидаемся конца DMA-передачи перед перерисовкой
        xSemaphoreTake(s_trans_done, portMAX_DELAY);
    }
    return ESP_OK;
}

// Кадры полувысоты щели для одного моргания: от EYE_OPEN_MAX до 0 с
// квадратичным замедлением к концу (веко ускоряется, закрываясь)
static void eye_compute_blink_steps(int *steps)
{
    for (int i = 0; i < EYE_BLINK_STEPS; i++) {
        float t = (float)i / (float)(EYE_BLINK_STEPS - 1);
        steps[i] = (int)((1.0f - t * t) * EYE_OPEN_MAX + 0.5f);
    }
    steps[EYE_BLINK_STEPS - 1] = 0;
}

// Один или несколько циклов моргания (закрыть-подержать-открыть) поверх
// текущего смещения зрачка (s_pupil_dx/s_pupil_dy). Число кадров закрытия
// — EYE_BLINK_STEPS (ускорение движения век относительно базовой скорости
// заложено в самой константе, см. её описание выше)
static esp_err_t eye_blink(int times)
{
    int steps[EYE_BLINK_STEPS];
    eye_compute_blink_steps(steps);

    for (int b = 0; b < times; b++) {
        for (int i = 1; i < EYE_BLINK_STEPS; i++) {
            esp_err_t err = eye_draw_frame(steps[i]);
            if (err != ESP_OK) {
                return err;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(EYE_BLINK_HOLD_MS)); // веки сомкнуты
        for (int i = EYE_BLINK_STEPS - 2; i >= 0; i--) {
            esp_err_t err = eye_draw_frame(steps[i]);
            if (err != ESP_OK) {
                return err;
            }
        }
        if (b < times - 1) {
            vTaskDelay(pdMS_TO_TICKS(EYE_BLINK_GAP_MS)); // пауза между морганиями
        }
    }
    return ESP_OK;
}

// Переключает содержимое глазной щели на new_mode через одно моргание:
// подмена происходит в момент, когда веки сомкнуты, поэтому на экране
// новое содержимое появляется только во время последующего открытия века
static esp_err_t eye_reveal_mode(eye_mode_t new_mode)
{
    int steps[EYE_BLINK_STEPS];
    eye_compute_blink_steps(steps);

    for (int i = 1; i < EYE_BLINK_STEPS; i++) {
        esp_err_t err = eye_draw_frame(steps[i]);
        if (err != ESP_OK) {
            return err;
        }
    }
    vTaskDelay(pdMS_TO_TICKS(EYE_BLINK_HOLD_MS)); // веки сомкнуты

    s_eye_mode = new_mode;

    for (int i = EYE_BLINK_STEPS - 2; i >= 0; i--) {
        esp_err_t err = eye_draw_frame(steps[i]);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}

esp_err_t display_self_test(void)
{
    if (s_panel == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(TAG, "Self-test: глаз, два моргания");

    esp_err_t err = eye_draw_frame(EYE_OPEN_MAX);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Ошибка отрисовки: %s", esp_err_to_name(err));
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(600));

    return eye_blink(2);
}

// --- Фоновая анимация: случайные микро-движения зрачка (саккады) и
// периодические самопроизвольные моргания. Нажатие кнопки (см.
// display_eye_notify_button_press_from_isr) прерывает саккады: глаз
// дважды моргает, зрачок встаёт по центру и остаётся неподвижным ---

static TaskHandle_t s_eye_task;
static volatile bool s_eye_frozen;

// Случайное целое число в [lo, hi] на аппаратном ГСЧ ESP32
static int eye_rand_range(int lo, int hi)
{
    return lo + (int)(esp_random() % (uint32_t)(hi - lo + 1));
}

// Плавно подтягивает s_color_blend к цели (1.0 — радужный цвет режима
// «раздумья», 0.0 — обычный неоновый) со скоростью, дающей полный переход
// за EYE_COLOR_TRANSITION_MS — вызывается на каждом тике eye_idle_task,
// пока идёт отрисовка кадра, независимо от того, какая именно ветка
// (раздумье/озвучивание/обычный режим) сейчас рисует
static void eye_update_color_blend(int64_t now)
{
    static int64_t last_us;
    int64_t dt_us = (last_us == 0) ? 0 : (now - last_us);
    last_us = now;
    float target = s_eye_thinking ? 1.0f : 0.0f;
    float step = (float)dt_us / ((float)EYE_COLOR_TRANSITION_MS * 1000.0f);
    if (s_color_blend < target) {
        s_color_blend = fminf(s_color_blend + step, target);
    } else {
        s_color_blend = fmaxf(s_color_blend - step, target);
    }
}

// Случайная точка в пределах круга допустимого смещения зрачка
static void eye_pick_saccade_target(int *out_dx, int *out_dy)
{
    int r = eye_rand_range(0, EYE_SACCADE_MAX_OFFSET);
    float rad = (float)eye_rand_range(0, 359) * EYE_DEG2RAD;
    *out_dx = (int)((float)r * cosf(rad));
    *out_dy = (int)((float)r * sinf(rad));
}

static void eye_idle_task(void *arg)
{
    int cur_dx = 0, cur_dy = 0;
    int from_dx = 0, from_dy = 0;
    int target_dx = 0, target_dy = 0;
    int64_t move_start_us = esp_timer_get_time();
    int64_t move_dur_us = 0;
    int64_t next_move_us = move_start_us; // сразу выбрать первую цель взгляда
    int64_t next_blink_us =
        move_start_us + (int64_t)eye_rand_range(EYE_IDLE_BLINK_MIN_MS, EYE_IDLE_BLINK_MAX_MS) * 1000;

    // Микро-саккады зрачка влево-вправо в режиме «раздумья» (см.
    // EYE_THINK_DX_*) — та же логика брос/пауза, что и у обычных саккад
    // выше, но только по x и в куда более узком диапазоне
    bool was_thinking = false; // была ли активна анимация раздумья на предыдущем тике
    int think_cur_dx = 0, think_from_dx = 0, think_target_dx = 0;
    int64_t think_move_start_us = 0, think_move_dur_us = 0, think_next_move_us = 0;

    while (1) {
        // Короткий таймаут — это же и есть частота кадров саккад; если
        // за это время пришло уведомление о нажатии кнопки, обрабатываем
        // его вместо обычного тика анимации
        if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(EYE_IDLE_TICK_MS)) > 0) {
            s_pupil_dx = 0;
            s_pupil_dy = 0;
            s_eye_thinking = false;
            s_eye_talking = false;
            s_eye_listening = false;
            s_color_blend = 0.0f;
            was_thinking = false;
            eye_draw_frame(EYE_OPEN_MAX);
            eye_blink(1);
            cur_dx = cur_dy = from_dx = from_dy = target_dx = target_dy = 0;
            s_eye_frozen = true;
            continue;
        }

        if (s_pending_mode >= 0) {
            eye_mode_t mode = (eye_mode_t)s_pending_mode;
            s_pending_mode = -1;
            eye_reveal_mode(mode);
            continue;
        }

        // Раз в тик, независимо от режима — иначе при возврате из режима,
        // где кадр не перерисовывается (см. ниже), s_color_blend скакнёт
        // рывком вместо плавного перехода за EYE_COLOR_TRANSITION_MS
        int64_t now = esp_timer_get_time();
        eye_update_color_blend(now);

        if (s_eye_frozen) {
            if (s_eye_thinking && s_eye_mode == EYE_MODE_NORMAL) {
                if (!was_thinking) {
                    // Раздумье только что началось — сбрасываем микро-саккады
                    // и сразу выбираем первую цель броска взгляда
                    think_cur_dx = think_from_dx = think_target_dx = 0;
                    think_next_move_us = now;
                    was_thinking = true;
                }

                if (now >= think_next_move_us) {
                    think_from_dx = think_cur_dx;
                    think_target_dx = eye_rand_range(-EYE_THINK_DX_MAX_OFFSET, EYE_THINK_DX_MAX_OFFSET);
                    think_move_start_us = now;
                    think_move_dur_us =
                        (int64_t)eye_rand_range(EYE_THINK_DX_MOVE_MIN_MS, EYE_THINK_DX_MOVE_MAX_MS) * 1000;
                    think_next_move_us = now + think_move_dur_us +
                        (int64_t)eye_rand_range(EYE_THINK_DX_HOLD_MIN_MS, EYE_THINK_DX_HOLD_MAX_MS) * 1000;
                }

                float t = (think_move_dur_us > 0)
                              ? (float)(now - think_move_start_us) / (float)think_move_dur_us
                              : 1.0f;
                if (t > 1.0f) {
                    t = 1.0f;
                }
                think_cur_dx = think_from_dx + (int)((float)(think_target_dx - think_from_dx) * t);

                // Зрачок смотрит вверх и слегка блуждает по x (заморожен —
                // обычные саккады не идут), а кольцо радужки, зрачок и веко
                // вращают радужные секторы — кадр перерисовывается на каждом
                // тике, пока идёт запрос
                s_pupil_dx = think_cur_dx;
                s_pupil_dy = EYE_THINK_PUPIL_DY;
                s_thinking_phase += EYE_THINK_ROT_DEG_TICK;
                eye_draw_frame(EYE_OPEN_MAX);
            } else if (s_eye_talking && s_eye_mode == EYE_MODE_NORMAL) {
                was_thinking = false;

                // Зрачок стоит по центру (в отличие от «раздумья» — без
                // взгляда вверх и без блуждания) и его радиус плавно
                // подтягивается к цели, заданной мгновенной громкостью
                // текущего проигрываемого куска аудио — кадр перерисовывается
                // на каждом тике, пока идёт озвучивание
                s_pupil_dx = 0;
                s_pupil_dy = 0;
                float target_r = (float)EYE_PUPIL_R +
                    s_talk_target_level * (EYE_TALK_PUPIL_MAX_R - (float)EYE_PUPIL_R);
                s_talk_pupil_r += (target_r - s_talk_pupil_r) * EYE_TALK_SMOOTH_ALPHA;
                eye_draw_frame(EYE_OPEN_MAX);
            } else if (s_eye_listening && s_eye_mode == EYE_MODE_NORMAL) {
                was_thinking = false;

                // Зеркально режиму «озвучивания» выше, но уровень берётся
                // из входного сигнала микрофона (см. display_eye_set_listening_level)
                s_pupil_dx = 0;
                s_pupil_dy = 0;
                float target_r = (float)EYE_PUPIL_R +
                    s_listen_target_level * (EYE_LISTEN_PUPIL_MAX_R - (float)EYE_PUPIL_R);
                s_listen_pupil_r += (target_r - s_listen_pupil_r) * EYE_LISTEN_SMOOTH_ALPHA;
                eye_draw_frame(EYE_OPEN_MAX);
            } else {
                was_thinking = false;
            }
            continue;
        }

        if (now >= next_move_us) {
            from_dx = cur_dx;
            from_dy = cur_dy;
            eye_pick_saccade_target(&target_dx, &target_dy);
            move_start_us = now;
            move_dur_us = (int64_t)eye_rand_range(EYE_SACCADE_MOVE_MIN_MS, EYE_SACCADE_MOVE_MAX_MS) * 1000;
            next_move_us = now + move_dur_us +
                           (int64_t)eye_rand_range(EYE_SACCADE_HOLD_MIN_MS, EYE_SACCADE_HOLD_MAX_MS) * 1000;
        }

        float t = (move_dur_us > 0) ? (float)(now - move_start_us) / (float)move_dur_us : 1.0f;
        if (t > 1.0f) {
            t = 1.0f;
        }
        cur_dx = from_dx + (int)((float)(target_dx - from_dx) * t);
        cur_dy = from_dy + (int)((float)(target_dy - from_dy) * t);

        if (now >= next_blink_us) {
            eye_blink(eye_rand_range(1, 2));
            next_blink_us = esp_timer_get_time() +
                             (int64_t)eye_rand_range(EYE_IDLE_BLINK_MIN_MS, EYE_IDLE_BLINK_MAX_MS) * 1000;
        }

        s_pupil_dx = cur_dx;
        s_pupil_dy = cur_dy;
        if (s_eye_mode == EYE_MODE_NORMAL) {
            // В режимах QR/wifi-приглашения зрачок не рисуется — смещение
            // взгляда никак не влияет на кадр, перерисовывать его на
            // каждом тике незачем (а для wifi-приглашения это ещё и
            // дороже — оно рисуется попиксельно, см. eye_draw_frame)
            eye_draw_frame(EYE_OPEN_MAX);
        }
    }
}

// Обратный вызов esp_qrcode_generate: хендл действителен только внутри
// этого вызова, поэтому модули сразу копируются в s_qr_bits
static void qr_store_cb(esp_qrcode_handle_t qrcode)
{
    s_qr_side = esp_qrcode_get_size(qrcode);
    for (int y = 0; y < s_qr_side; y++) {
        for (int x = 0; x < s_qr_side; x++) {
            s_qr_bits[y][x] = esp_qrcode_get_module(qrcode, x, y) ? 1 : 0;
        }
    }
}

// Запрашивает переход в новый режим содержимого глаза: если фоновая
// анимация уже запущена, переход пойдёт через eye_reveal_mode на её
// собственном тике (см. eye_idle_task) — новое содержимое появится во
// время открытия века. Если анимация ещё не запущена (задел на случай
// вызова до display_eye_start), рисуем сразу открытым кадром без моргания
static void eye_request_mode(eye_mode_t mode)
{
    if (s_eye_task == NULL) {
        s_eye_mode = mode;
        eye_draw_frame(EYE_OPEN_MAX);
        return;
    }
    s_pending_mode = mode;
}

void display_eye_show_wifi_wait(void)
{
    if (s_panel == NULL) {
        return;
    }
    eye_request_mode(EYE_MODE_WIFI_PROMPT);
}

void display_eye_show_qr(void)
{
    if (s_panel == NULL) {
        return;
    }

    esp_qrcode_config_t cfg = ESP_QRCODE_CONFIG_DEFAULT();
    cfg.display_func = qr_store_cb;
    cfg.max_qrcode_version = DISPLAY_QR_MAX_VERSION;
    cfg.qrcode_ecc_level = ESP_QRCODE_ECC_LOW;
    esp_err_t err = esp_qrcode_generate(&cfg, DISPLAY_QR_TEXT);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Не удалось сгенерировать QR-код: %s", esp_err_to_name(err));
        return;
    }

    ESP_LOGI(TAG, "QR-код готов (%dx%d модулей): %s", s_qr_side, s_qr_side, DISPLAY_QR_TEXT);
    eye_request_mode(EYE_MODE_QR);
}

void display_eye_start(void)
{
    if (s_panel == NULL || s_eye_task != NULL) {
        return;
    }
    xTaskCreate(eye_idle_task, "eye_idle", 4096, NULL, 2, &s_eye_task);
}

void display_eye_notify_button_press_from_isr(BaseType_t *higher_prio_task_woken)
{
    if (s_eye_task != NULL) {
        vTaskNotifyGiveFromISR(s_eye_task, higher_prio_task_woken);
    }
}

void display_eye_show_thinking(void)
{
    if (s_eye_task == NULL) {
        return;
    }
    // Смещение зрачка (взгляд вверх + микро-саккады по x) выставляет сама
    // eye_idle_task на очередном тике — здесь только просим начать
    s_thinking_phase = 0.0f;
    s_eye_thinking = true;
}

void display_eye_start_talking(void)
{
    if (s_eye_task == NULL) {
        return;
    }
    // Смещение зрачка к центру и сам радиус выставляет eye_idle_task на
    // очередном тике (см. ветку s_eye_talking выше) — здесь только
    // переключаем режим и сбрасываем сглаженный радиус, чтобы пульсация
    // стартовала от обычного размера, а не от последнего значения
    // предыдущего озвучивания
    s_eye_thinking = false;
    s_talk_target_level = 0.0f;
    s_talk_pupil_r = EYE_PUPIL_R;
    s_eye_talking = true;
}

void display_eye_set_talking_level(float level)
{
    if (level < 0.0f) {
        level = 0.0f;
    } else if (level > 1.0f) {
        level = 1.0f;
    }
    s_talk_target_level = level;
}

void display_eye_start_listening(void)
{
    if (s_eye_task == NULL) {
        return;
    }
    // Смещение зрачка к центру и сам радиус выставляет eye_idle_task на
    // очередном тике (см. ветку s_eye_listening выше) — здесь только
    // переключаем режим и сбрасываем сглаженный радиус, чтобы пульсация
    // стартовала от обычного размера, а не от последнего значения
    // предыдущей записи
    s_listen_target_level = 0.0f;
    s_listen_pupil_r = EYE_PUPIL_R;
    s_eye_listening = true;
}

void display_eye_set_listening_level(float level)
{
    if (level < 0.0f) {
        level = 0.0f;
    } else if (level > 1.0f) {
        level = 1.0f;
    }
    s_listen_target_level = level;
}

void display_eye_stop_listening(void)
{
    s_eye_listening = false;
}

void display_eye_unfreeze(void)
{
    s_eye_thinking = false;
    s_eye_talking = false;
    s_eye_listening = false;
    s_eye_frozen = false;
}
