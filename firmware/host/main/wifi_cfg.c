// Open config AP and web page to set the internet WiFi.
//
// The AP shares the radio with ESP-NOW, on WU_WIFI_CHANNEL. Joining a router moves the radio to the router's
// channel, so new credentials are tried with a brief connection, and the AP is then restarted on
// WU_WIFI_CHANNEL, which brings ESP-NOW back. The RS485 link is down for those few seconds.
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "cJSON.h"
#include "wu_link.h"
#include "wifi_cfg.h"

#define CONNECT_TIMEOUT_MS 15000
#define MAX_SCAN           20

#define GOT_IP       BIT0
#define DISCONNECTED BIT1

static const char *TAG = "wifi_cfg";
static void (*on_saved)(void);
static TaskHandle_t cfg_task_hdl;
static EventGroupHandle_t sta_events;
static wifi_config_t ap_cfg;
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static wu_wifi_t pending;       // guarded by lock: set by the save handler, tried by cfg_task
static char status[128];        // guarded by lock: shown on the page

// wifi_cfg.html, NUL-terminated (EMBED_TXTFILES).
extern const char page_start[] asm("_binary_wifi_cfg_html_start");

static void set_status(const char *fmt, ...)
{
    char buf[sizeof(status)];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    ESP_LOGI(TAG, "%s", buf);
    taskENTER_CRITICAL(&lock);
    memcpy(status, buf, sizeof(status));
    taskEXIT_CRITICAL(&lock);
}

static esp_err_t page_get(httpd_req_t *req)
{
    return httpd_resp_sendstr(req, page_start);
}

static esp_err_t status_get(httpd_req_t *req)
{
    char buf[sizeof(status)];

    taskENTER_CRITICAL(&lock);
    memcpy(buf, status, sizeof(buf));
    taskEXIT_CRITICAL(&lock);
    return httpd_resp_sendstr(req, buf);
}

// JSON list of [{ssid, rssi, open}].
static esp_err_t scan_get(httpd_req_t *req)
{
    static wifi_ap_record_t aps[MAX_SCAN];  // only the server task uses it
    uint16_t n = MAX_SCAN;

    if (esp_wifi_scan_start(NULL, true) != ESP_OK || esp_wifi_scan_get_ap_records(&n, aps) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "scan failed");
    }
    cJSON *list = cJSON_CreateArray();
    for (int i = 0; i < n; i++) {
        if (aps[i].ssid[0] == 0) {
            continue;   // hidden network
        }
        cJSON *ap = cJSON_CreateObject();
        cJSON_AddStringToObject(ap, "ssid", (const char *)aps[i].ssid);
        cJSON_AddNumberToObject(ap, "rssi", aps[i].rssi);
        cJSON_AddBoolToObject(ap, "open", aps[i].authmode == WIFI_AUTH_OPEN);
        cJSON_AddItemToArray(list, ap);
    }
    char *json = cJSON_PrintUnformatted(list);
    cJSON_Delete(list);
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr(req, json);
    cJSON_free(json);
    return err;
}

// Body: SSID, NUL, password.
static esp_err_t save_post(httpd_req_t *req)
{
    char body[sizeof(pending.ssid) + sizeof(pending.pass)];
    wu_wifi_t w = { 0 };
    int len = 0, n;

    if (req->content_len >= sizeof(body)) {
        return httpd_resp_sendstr(req, "SSID or password too long.");
    }
    while (len < req->content_len) {
        if ((n = httpd_req_recv(req, body + len, req->content_len - len)) <= 0) {
            return ESP_FAIL;
        }
        len += n;
    }
    body[len] = 0;
    size_t ssid_len = strlen(body);
    const char *pass = ssid_len < len ? body + ssid_len + 1 : "";
    if (ssid_len == 0 || ssid_len >= sizeof(w.ssid) || strlen(pass) >= sizeof(w.pass)) {
        return httpd_resp_sendstr(req, "SSID must be 1-32 bytes, password up to 64.");
    }
    strcpy(w.ssid, body);
    strcpy(w.pass, pass);

    taskENTER_CRITICAL(&lock);
    pending = w;
    taskEXIT_CRITICAL(&lock);
    xTaskNotifyGive(cfg_task_hdl);
    return httpd_resp_sendstr(req, "Saved. Trying to connect: this page may lose the connection for a few seconds.");
}

static void sta_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    xEventGroupSetBits(sta_events, base == IP_EVENT ? GOT_IP : DISCONNECTED);
}

// Brief connection to the router, then back to WU_WIFI_CHANNEL.
static void try_connect(const wu_wifi_t *w)
{
    wifi_config_t cfg = { 0 };
    esp_netif_ip_info_t ip;

    memcpy(cfg.sta.ssid, w->ssid, strlen(w->ssid));
    memcpy(cfg.sta.password, w->pass, strlen(w->pass));
    set_status("Connecting to %s...", w->ssid);
    xEventGroupClearBits(sta_events, GOT_IP | DISCONNECTED);
    EventBits_t bits = 0;
    if (esp_wifi_set_config(WIFI_IF_STA, &cfg) == ESP_OK && esp_wifi_connect() == ESP_OK) {
        bits = xEventGroupWaitBits(sta_events, GOT_IP | DISCONNECTED, pdFALSE, pdFALSE, pdMS_TO_TICKS(CONNECT_TIMEOUT_MS));
    }
    if (bits & GOT_IP) {
        esp_netif_get_ip_info(esp_netif_get_handle_from_ifkey("WIFI_STA_DEF"), &ip);
        set_status("Saved. Connected to %s, got IP " IPSTR ".", w->ssid, IP2STR(&ip.ip));
        xEventGroupClearBits(sta_events, DISCONNECTED);
        esp_wifi_disconnect();
        xEventGroupWaitBits(sta_events, DISCONNECTED, pdFALSE, pdFALSE, pdMS_TO_TICKS(1000));
    } else {
        set_status("Saved, but connecting to %s failed. Check the SSID and password.", w->ssid);
        esp_wifi_disconnect();
    }
    // The AP followed the router's channel. esp_wifi_set_channel() must not be used while it has
    // stations, so restart the AP on WU_WIFI_CHANNEL: the radio, and ESP-NOW, go back there.
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
}

// Tries saved credentials, and turns the AP off when its time is up and nobody is connected to it.
static void cfg_task(void *arg)
{
    TickType_t since = xTaskGetTickCount();
    wifi_sta_list_t stations;
    wu_wifi_t w;

    while (true) {
        if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5000))) {
            taskENTER_CRITICAL(&lock);
            w = pending;
            taskEXIT_CRITICAL(&lock);
            wu_wifi_save(&w);
            try_connect(&w);
            on_saved();
            since = xTaskGetTickCount();    // the phone may need a moment to rejoin the AP
        } else if (xTaskGetTickCount() - since > pdMS_TO_TICKS(WIFI_CFG_AP_MINUTES * 60 * 1000) &&
                   esp_wifi_ap_get_sta_list(&stations) == ESP_OK && stations.num == 0) {
            break;
        }
    }
    ESP_LOGI(TAG, "config AP off");
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_channel(WU_WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE));
    // The server stays: it is unreachable without the AP.
    vTaskDelete(NULL);
}

void wifi_cfg_init(void (*saved_cb)(void))
{
    uint8_t mac[6];
    wu_wifi_t w;

    on_saved = saved_cb;
    sta_events = xEventGroupCreate();
    if (wu_wifi_load(&w)) {
        set_status("Saved network: %s", w.ssid);
    } else {
        set_status("No network saved.");
    }

    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, sta_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, sta_event, NULL));

    esp_netif_create_default_wifi_ap();
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP));
    ap_cfg.ap.ssid_len = snprintf((char *)ap_cfg.ap.ssid, sizeof(ap_cfg.ap.ssid), "WU-host-%02X%02X%02X",
                                  mac[3], mac[4], mac[5]);
    ap_cfg.ap.channel = WU_WIFI_CHANNEL;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
    ap_cfg.ap.max_connection = 4;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
    ESP_LOGI(TAG, "config AP \"%s\" for %d minutes, page http://192.168.4.1", ap_cfg.ap.ssid, WIFI_CFG_AP_MINUTES);

    httpd_handle_t server;
    httpd_config_t http_cfg = HTTPD_DEFAULT_CONFIG();
    ESP_ERROR_CHECK(httpd_start(&server, &http_cfg));
    const httpd_uri_t uris[] = {
        { .uri = "/", .method = HTTP_GET, .handler = page_get },
        { .uri = "/status", .method = HTTP_GET, .handler = status_get },
        { .uri = "/scan", .method = HTTP_GET, .handler = scan_get },
        { .uri = "/save", .method = HTTP_POST, .handler = save_post },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &uris[i]));
    }

    xTaskCreate(cfg_task, "wifi_cfg", 4096, NULL, 4, &cfg_task_hdl);
}
