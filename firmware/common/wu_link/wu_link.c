#include <stddef.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "esp_now.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "mbedtls/md.h"
#include "wu_link.h"
#include "wu_key.h"

#define MAGIC    0x57   // 'W'
#define HMAC_LEN 8
#define SEND_TIMEOUT_MS 100

#define GOT_IP       BIT0
#define DISCONNECTED BIT1

// Only the header and the used part of data go on air.
typedef struct __attribute__((packed)) {
    uint8_t magic;
    uint8_t type;
    uint16_t len;
    uint8_t data[WU_MAX_DATA];
} wu_msg_t;

#define HDR_LEN offsetof(wu_msg_t, data)

typedef struct __attribute__((packed)) {
    uint8_t magic;
    uint8_t type;
    uint16_t len;
    wu_beacon_data_t data;
    uint8_t hmac[HMAC_LEN];
} wu_beacon_t;

#define BEACON_SIGNED_LEN offsetof(wu_beacon_t, hmac)

_Static_assert(HDR_LEN + WU_MAX_DATA <= ESP_NOW_MAX_DATA_LEN_V2, "frame too long for ESP-NOW v2");

static const char *TAG = "wu_link";
static const uint8_t key[16] = WU_KEY;
static const uint8_t broadcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
static uint8_t my_role;
static wu_link_rx_cb_t rx_cb;
static wu_coding_t my_coding = WU_CODING_DEFAULT;
static portMUX_TYPE coding_lock = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t send_lock;     // one frame in flight at a time
static SemaphoreHandle_t send_done;
static volatile bool send_ok;
static EventGroupHandle_t sta_events;   // GOT_IP, DISCONNECTED

// HMAC-SHA256(key, sender MAC || beacon without hmac), truncated.
static void beacon_hmac(const uint8_t mac[6], const wu_beacon_t *b, uint8_t out[HMAC_LEN])
{
    uint8_t buf[6 + BEACON_SIGNED_LEN];
    uint8_t full[32];

    memcpy(buf, mac, 6);
    memcpy(buf + 6, b, BEACON_SIGNED_LEN);
    mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), key, sizeof(key), buf, sizeof(buf), full);
    memcpy(out, full, HMAC_LEN);
}

static void add_peer(const uint8_t mac[6], bool encrypt)
{
    if (esp_now_is_peer_exist(mac)) {
        return;
    }
    esp_now_peer_info_t peer = {
        .channel = WU_WIFI_CHANNEL,
        .ifidx = WIFI_IF_STA,
        .encrypt = encrypt,
    };
    memcpy(peer.peer_addr, mac, 6);
    memcpy(peer.lmk, key, sizeof(key));
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_now_add_peer(&peer));
}

static void recv_cb(const esp_now_recv_info_t *info, const uint8_t *data, int len)
{
    const wu_msg_t *msg = (const wu_msg_t *)data;

    if (len < HDR_LEN || msg->magic != MAGIC || HDR_LEN + msg->len > len) {
        return;
    }
    if (msg->type == WU_MSG_BEACON) {
        const wu_beacon_t *b = (const wu_beacon_t *)data;
        uint8_t expect[HMAC_LEN];
        if (len != sizeof(wu_beacon_t) || b->data.role == my_role) {
            return;
        }
        beacon_hmac(info->src_addr, b, expect);
        if (memcmp(expect, b->hmac, HMAC_LEN) != 0) {
            ESP_LOGW(TAG, "beacon with bad HMAC from " MACSTR " (different key?)", MAC2STR(info->src_addr));
            return;
        }
        add_peer(info->src_addr, true);
    } else if (!esp_now_is_peer_exist(info->src_addr)) {
        return;
    }
    rx_cb(info->src_addr, msg->type, msg->data, msg->len);
}

static void send_cb(const esp_now_send_info_t *info, esp_now_send_status_t status)
{
    send_ok = status == ESP_NOW_SEND_SUCCESS;
    xSemaphoreGive(send_done);
}

// Sends and waits for the send callback (ACK for unicast). Caller holds send_lock.
static bool send_wait(const uint8_t mac[6], const void *msg, size_t len)
{
    xSemaphoreTake(send_done, 0);   // drop a late callback from a timed-out send
    return esp_now_send(mac, msg, len) == ESP_OK && xSemaphoreTake(send_done, pdMS_TO_TICKS(SEND_TIMEOUT_MS)) && send_ok;
}

static void sta_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    xEventGroupSetBits(sta_events, base == IP_EVENT ? GOT_IP : DISCONNECTED);
}

static void beacon_task(void *arg)
{
    uint8_t mac[6];
    wu_beacon_t b = { .magic = MAGIC, .type = WU_MSG_BEACON, .len = sizeof(wu_beacon_data_t), .data.role = my_role };

    ESP_ERROR_CHECK(esp_wifi_get_mac(WIFI_IF_STA, mac));
    ESP_LOGI(TAG, "my MAC " MACSTR, MAC2STR(mac));

    while (true) {
        taskENTER_CRITICAL(&coding_lock);
        b.data.coding = my_coding;
        taskEXIT_CRITICAL(&coding_lock);
        beacon_hmac(mac, &b, b.hmac);
        xSemaphoreTake(send_lock, portMAX_DELAY);
        send_wait(broadcast, &b, sizeof(b));
        xSemaphoreGive(send_lock);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void wu_link_init(uint8_t role, wu_link_rx_cb_t cb)
{
    my_role = role;
    rx_cb = cb;
    send_lock = xSemaphoreCreateMutex();
    send_done = xSemaphoreCreateBinary();
    sta_events = xEventGroupCreate();

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    // Before esp_wifi_start(): the netif starts on the STA start event. Needed for DHCP when joining a router.
    esp_netif_create_default_wifi_sta();
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, sta_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, sta_event, NULL));
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_channel(WU_WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE));
    // No power save: it delays ESP-NOW frames by up to a beacon interval.
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    ESP_ERROR_CHECK(esp_now_init());
    ESP_ERROR_CHECK(esp_now_set_pmk(key));
    ESP_ERROR_CHECK(esp_now_register_recv_cb(recv_cb));
    ESP_ERROR_CHECK(esp_now_register_send_cb(send_cb));
    add_peer(broadcast, false);

    xTaskCreate(beacon_task, "wu_beacon", 3072, NULL, 3, NULL);
}

void wu_link_set_coding(const wu_coding_t *coding)
{
    taskENTER_CRITICAL(&coding_lock);
    my_coding = *coding;
    taskEXIT_CRITICAL(&coding_lock);
}

void wu_link_send(const uint8_t mac[6], uint8_t type, const void *data, size_t len)
{
    static wu_msg_t msg;    // guarded by send_lock

    xSemaphoreTake(send_lock, portMAX_DELAY);
    msg.magic = MAGIC;
    msg.type = type;
    msg.len = len;
    memcpy(msg.data, data, len);
    if (!send_wait(mac, &msg, HDR_LEN + len)) {
        ESP_LOGW(TAG, "message type %u (%u bytes) to " MACSTR " lost", type, (unsigned)len, MAC2STR(mac));
    }
    xSemaphoreGive(send_lock);
}

bool wu_wifi_load(wu_wifi_t *wifi)
{
    nvs_handle_t nvs;
    size_t len = sizeof(*wifi);
    bool ok = nvs_open("wu", NVS_READONLY, &nvs) == ESP_OK;

    if (ok) {
        ok = nvs_get_blob(nvs, "wifi", wifi, &len) == ESP_OK && len == sizeof(*wifi);
        nvs_close(nvs);
    }
    return ok;
}

void wu_wifi_save(const wu_wifi_t *wifi)
{
    wu_wifi_t old;
    nvs_handle_t nvs;

    if (wu_wifi_load(&old) && memcmp(&old, wifi, sizeof(old)) == 0) {
        return;
    }
    bool ok = nvs_open("wu", NVS_READWRITE, &nvs) == ESP_OK;
    if (ok) {
        ok = nvs_set_blob(nvs, "wifi", wifi, sizeof(*wifi)) == ESP_OK && nvs_commit(nvs) == ESP_OK;
        nvs_close(nvs);
    }
    if (ok) {
        ESP_LOGI(TAG, "WiFi credentials saved, SSID \"%s\"", wifi->ssid);
    } else {
        ESP_LOGE(TAG, "saving WiFi credentials failed");
    }
}

bool wu_wifi_connect(const wu_wifi_t *wifi, uint32_t timeout_ms)
{
    wifi_config_t cfg = { 0 };

    memcpy(cfg.sta.ssid, wifi->ssid, strlen(wifi->ssid));
    memcpy(cfg.sta.password, wifi->pass, strlen(wifi->pass));
    xEventGroupClearBits(sta_events, GOT_IP | DISCONNECTED);
    if (esp_wifi_set_config(WIFI_IF_STA, &cfg) != ESP_OK || esp_wifi_connect() != ESP_OK) {
        return false;
    }
    return xEventGroupWaitBits(sta_events, GOT_IP | DISCONNECTED, pdFALSE, pdFALSE, pdMS_TO_TICKS(timeout_ms)) & GOT_IP;
}

void wu_wifi_disconnect(void)
{
    wifi_mode_t mode;
    wifi_config_t ap;
    uint8_t channel;
    wifi_second_chan_t second;

    xEventGroupClearBits(sta_events, DISCONNECTED);
    if (esp_wifi_disconnect() == ESP_OK) {
        xEventGroupWaitBits(sta_events, DISCONNECTED, pdFALSE, pdFALSE, pdMS_TO_TICKS(1000));
    }
    // An AP follows the router's channel. esp_wifi_set_channel() must not be used while the AP has stations,
    // so restart the AP on WU_WIFI_CHANNEL instead: the radio goes with it.
    if (esp_wifi_get_mode(&mode) == ESP_OK && mode == WIFI_MODE_APSTA && esp_wifi_get_config(WIFI_IF_AP, &ap) == ESP_OK) {
        ap.ap.channel = WU_WIFI_CHANNEL;
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    } else {
        ESP_ERROR_CHECK(esp_wifi_set_channel(WU_WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE));
    }
    esp_wifi_get_channel(&channel, &second);
    ESP_LOGI(TAG, "left the internet WiFi, back on channel %u", channel);
}

uint32_t wu_char_us(const wu_coding_t *coding)
{
    uint32_t bits = 1 + coding->data_bits + (coding->parity ? 1 : 0) + (coding->stop_bits ? 2 : 1);
    return bits * 1000000u / coding->baud;
}

uint32_t wu_gap_ticks(const wu_coding_t *coding)
{
    uint32_t us = coding->baud > 19200 ? 1750 : wu_char_us(coding) * 7 / 2;
    // +1: a timeout of n ticks may end up to one tick early.
    return (us + portTICK_PERIOD_MS * 1000 - 1) / (portTICK_PERIOD_MS * 1000) + 1;
}
