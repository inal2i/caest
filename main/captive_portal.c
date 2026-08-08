#include <string.h>
#include <ctype.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_http_server.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "lwip/sockets.h"

#include "captive_portal.h"
#include "settings.h"
#include "display.h"

#define AP_SSID "Caest"
#define AP_MAX_CONNECTIONS 4
#define DNS_PORT 53
#define RESTART_DELAY_US (2 * 1000 * 1000)

static const char *TAG = "caeppaer_portal";

static esp_ip4_addr_t s_ap_ip;

static const char FORM_HTML[] =
    "<!DOCTYPE html><html lang=\"ru\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>Настройка Caest</title><style>"
    "body{font-family:sans-serif;background:#1a1a2e;color:#eee;margin:0;"
    "display:flex;justify-content:center;align-items:center;min-height:100vh}"
    "main{width:min(90vw,20rem)}h1{text-align:center}"
    "label{display:block;margin:1rem 0 .25rem}"
    "input{width:100%;padding:.5rem;border:1px solid #555;border-radius:.25rem;"
    "background:#16213e;color:#eee;box-sizing:border-box}"
    "button{width:100%;margin-top:1.5rem;padding:.75rem;border:0;"
    "border-radius:.25rem;background:#0f6cbd;color:#fff;font-size:1rem}"
    "</style></head><body><main><h1>Caest</h1>"
    "<form method=\"post\" action=\"/apply\">"
    "<label for=\"ssid\">Wi-Fi сеть (SSID)</label>"
    "<input id=\"ssid\" name=\"ssid\" maxlength=\"32\" required>"
    "<label for=\"pass\">Пароль Wi-Fi</label>"
    "<input id=\"pass\" name=\"pass\" type=\"password\" maxlength=\"64\">"
    "<label for=\"user\">Имя пользователя ассистента</label>"
    "<input id=\"user\" name=\"user\" maxlength=\"64\">"
    "<label for=\"authpass\">Пароль ассистента</label>"
    "<input id=\"authpass\" name=\"authpass\" type=\"password\" maxlength=\"64\">"
    "<button type=\"submit\">Применить</button>"
    "</form></main></body></html>";

static const char SUCCESS_HTML[] =
    "<!DOCTYPE html><html lang=\"ru\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>Настройка Caest</title><style>"
    "body{font-family:sans-serif;background:#1a1a2e;color:#eee;margin:0;"
    "display:flex;justify-content:center;align-items:center;min-height:100vh;"
    "text-align:center}</style></head><body><main>"
    "<h1>Успешно</h1><p>Устройство перезагружается…</p>"
    "</main></body></html>";

// ---------- DNS: отвечаем на любой A-запрос адресом точки доступа ----------

static void dns_server_task(void *arg)
{
    uint8_t buf[512];

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0) {
        ESP_LOGE(TAG, "DNS: failed to create socket");
        vTaskDelete(NULL);
        return;
    }
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(DNS_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "DNS: failed to bind port %d", DNS_PORT);
        close(sock);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "DNS server started");

    while (1) {
        struct sockaddr_in src;
        socklen_t src_len = sizeof(src);
        // Оставляем в буфере место под запись-ответ (16 байт)
        int len = recvfrom(sock, buf, sizeof(buf) - 16, 0,
                           (struct sockaddr *)&src, &src_len);
        if (len < 12) {
            continue;
        }

        // Пропускаем QNAME (последовательность меток), затем QTYPE и QCLASS
        int off = 12;
        while (off < len && buf[off] != 0) {
            off += buf[off] + 1;
        }
        off += 1 + 4;
        if (off > len) {
            continue;
        }

        buf[2] |= 0x80;              // QR = 1 (ответ)
        buf[3] = 0x00;               // RCODE = 0
        buf[6] = 0; buf[7] = 1;      // ANCOUNT = 1
        buf[8] = 0; buf[9] = 0;      // NSCOUNT = 0
        buf[10] = 0; buf[11] = 0;    // ARCOUNT = 0

        uint8_t answer[16] = {
            0xC0, 0x0C,             // имя — ссылка на QNAME
            0x00, 0x01,             // TYPE = A
            0x00, 0x01,             // CLASS = IN
            0x00, 0x00, 0x00, 0x3C, // TTL = 60 c
            0x00, 0x04,             // RDLENGTH = 4
        };
        memcpy(&answer[12], &s_ap_ip.addr, 4);
        memcpy(buf + off, answer, sizeof(answer));

        sendto(sock, buf, off + sizeof(answer), 0,
               (struct sockaddr *)&src, src_len);
    }
}

// ---------- HTTP ----------

// Декодирует application/x-www-form-urlencoded значение (in-place допустимо)
static void url_decode(const char *src, char *dst, size_t dst_size)
{
    size_t di = 0;
    for (size_t si = 0; src[si] != '\0' && di + 1 < dst_size; si++) {
        char c = src[si];
        if (c == '+') {
            c = ' ';
        } else if (c == '%' && isxdigit((unsigned char)src[si + 1])
                            && isxdigit((unsigned char)src[si + 2])) {
            char hex[3] = { src[si + 1], src[si + 2], '\0' };
            c = (char)strtol(hex, NULL, 16);
            si += 2;
        }
        dst[di++] = c;
    }
    dst[di] = '\0';
}

// Достаёт из тела формы значение поля key и URL-декодирует его.
// Отсутствующее поле — пустая строка.
static void get_form_value(const char *body, const char *key,
                           char *out, size_t out_size)
{
    // Запас на URL-кодирование: каждый байт может стать %XX
    char encoded[3 * SETTINGS_WIFI_PASS_LEN];
    if (httpd_query_key_value(body, key, encoded, sizeof(encoded)) != ESP_OK) {
        out[0] = '\0';
        return;
    }
    url_decode(encoded, out, out_size);
}

static esp_err_t root_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, FORM_HTML, HTTPD_RESP_USE_STRLEN);
}

static void restart_timer_cb(void *arg)
{
    esp_restart();
}

static esp_err_t apply_post_handler(httpd_req_t *req)
{
    char body[512];
    if (req->content_len >= sizeof(body)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Form too large");
    }

    int received = 0;
    while (received < req->content_len) {
        int n = httpd_req_recv(req, body + received, req->content_len - received);
        if (n <= 0) {
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                       "Failed to read request");
        }
        received += n;
    }
    body[received] = '\0';

    char ssid[SETTINGS_WIFI_SSID_LEN];
    char pass[SETTINGS_WIFI_PASS_LEN];
    char user[SETTINGS_USERNAME_LEN];
    char authpass[SETTINGS_AUTH_PASS_LEN];
    get_form_value(body, "ssid", ssid, sizeof(ssid));
    get_form_value(body, "pass", pass, sizeof(pass));
    get_form_value(body, "user", user, sizeof(user));
    get_form_value(body, "authpass", authpass, sizeof(authpass));

    if (ssid[0] == '\0') {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "SSID is required");
    }

    esp_err_t err = settings_set_str(SETTINGS_KEY_WIFI_SSID, ssid);
    if (err == ESP_OK) {
        err = settings_set_str(SETTINGS_KEY_WIFI_PASS, pass);
    }
    if (err == ESP_OK) {
        err = settings_set_str(SETTINGS_KEY_USERNAME, user);
    }
    if (err == ESP_OK) {
        err = settings_set_str(SETTINGS_KEY_AUTH_PASS, authpass);
    }
    if (err == ESP_OK) {
        err = settings_set_config_mode(false);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to save settings: %s", esp_err_to_name(err));
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "Failed to save settings");
    }

    ESP_LOGI(TAG, "Settings saved (SSID \"%s\", user \"%s\"), restarting", ssid, user);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, SUCCESS_HTML, HTTPD_RESP_USE_STRLEN);

    // Перезагрузка с задержкой, чтобы ответ успел уйти клиенту
    const esp_timer_create_args_t timer_args = {
        .callback = restart_timer_cb,
        .name = "portal_restart",
    };
    esp_timer_handle_t timer;
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &timer));
    ESP_ERROR_CHECK(esp_timer_start_once(timer, RESTART_DELAY_US));
    return ESP_OK;
}

// Любой незнакомый URL (в т.ч. проверки captive portal у Android/iOS)
// перенаправляем на страницу настройки — так ОС открывает портал сама.
static esp_err_t redirect_handler(httpd_req_t *req, httpd_err_code_t err)
{
    char location[32];
    snprintf(location, sizeof(location), "http://" IPSTR "/", IP2STR(&s_ap_ip));
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", location);
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t start_http_server(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.lru_purge_enable = true;

    httpd_handle_t server = NULL;
    esp_err_t err = httpd_start(&server, &config);
    if (err != ESP_OK) {
        return err;
    }

    const httpd_uri_t root = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = root_get_handler,
    };
    const httpd_uri_t apply = {
        .uri = "/apply",
        .method = HTTP_POST,
        .handler = apply_post_handler,
    };
    httpd_register_uri_handler(server, &root);
    httpd_register_uri_handler(server, &apply);
    httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, redirect_handler);
    return ESP_OK;
}

// ---------- Wi-Fi AP ----------

// Телефон подключился к точке доступа — значит, пользователь уже увидел
// приглашение на глазу и начал настройку; переключаем глаз на QR-код
// страницы настройки (см. display_eye_show_qr)
static void ap_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        ESP_LOGI(TAG, "Station connected to AP, showing QR code");
        display_eye_show_qr();
    }
}

esp_err_t captive_portal_start(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *ap_netif = esp_netif_create_default_wifi_ap();

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED, ap_event_handler, NULL, NULL));

    wifi_config_t ap_cfg = {
        .ap = {
            .ssid = AP_SSID,
            .ssid_len = strlen(AP_SSID),
            .authmode = WIFI_AUTH_OPEN,
            .max_connection = AP_MAX_CONNECTIONS,
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    esp_netif_ip_info_t ip_info;
    ESP_ERROR_CHECK(esp_netif_get_ip_info(ap_netif, &ip_info));
    s_ap_ip = ip_info.ip;

    esp_err_t err = start_http_server();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTP server: %s", esp_err_to_name(err));
        return err;
    }

    if (xTaskCreate(dns_server_task, "dns_server", 4096, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to start DNS server task");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Captive portal is up: AP \"%s\", http://" IPSTR "/",
             AP_SSID, IP2STR(&s_ap_ip));
    return ESP_OK;
}
