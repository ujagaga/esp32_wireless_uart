#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_crt_bundle.h"
#include "wu_link.h"
#include "wu_ota.h"

#define REPO_URL "https://raw.githubusercontent.com/ujagaga/esp32_wireless_uart/main/firmware/"
#define VERSION_KEY "#define FW_VERSION"
#define HTTP_TIMEOUT_MS 10000
#define RETRY_MS 5000

static const char *TAG = "wu_ota";

// FW_VERSION from a config.h on GitHub (its first 1 KB), or -1.
static int remote_version(const char *url)
{
    const esp_http_client_config_t cfg = {
        .url = url, .timeout_ms = HTTP_TIMEOUT_MS, .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    char buf[1024];
    int len = -1;

    if (esp_http_client_open(client, 0) == ESP_OK && esp_http_client_fetch_headers(client) >= 0 &&
        esp_http_client_get_status_code(client) == 200) {
        len = esp_http_client_read_response(client, buf, sizeof(buf) - 1);
    }
    esp_http_client_cleanup(client);
    if (len <= 0) {
        ESP_LOGW(TAG, "reading %s failed", url);
        return -1;
    }
    buf[len] = 0;
    const char *p = strstr(buf, VERSION_KEY);
    return p ? atoi(p + strlen(VERSION_KEY)) : -1;
}

// Restarts on success.
static void flash(const char *url, int version)
{
    const esp_http_client_config_t http = {
        .url = url, .timeout_ms = HTTP_TIMEOUT_MS, .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 1024, .buffer_size_tx = 1024, .keep_alive_enable = true,
    };
    const esp_https_ota_config_t cfg = { .http_config = &http };
    esp_https_ota_handle_t ota;
    esp_app_desc_t desc;
    esp_err_t err;

    ESP_LOGI(TAG, "downloading %s", url);
    if (esp_https_ota_begin(&cfg, &ota) != ESP_OK) {
        ESP_LOGW(TAG, "download failed");
        return;
    }
    // The binary must have been rebuilt with the new FW_VERSION (its app version), or every start would flash it again.
    if (esp_https_ota_get_img_desc(ota, &desc) != ESP_OK || atoi(desc.version) <= version) {
        ESP_LOGW(TAG, "binary on GitHub has version %s, not newer: not flashed", desc.version);
        esp_https_ota_abort(ota);
        return;
    }
    while ((err = esp_https_ota_perform(ota)) == ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
    }
    if (err != ESP_OK || !esp_https_ota_is_complete_data_received(ota)) {
        ESP_LOGW(TAG, "download failed: %s", esp_err_to_name(err));
        esp_https_ota_abort(ota);
        return;
    }
    if (esp_https_ota_finish(ota) != ESP_OK) {
        ESP_LOGW(TAG, "image rejected");
        return;
    }
    ESP_LOGI(TAG, "updated to version %s, restarting", desc.version);
    esp_restart();
}

void wu_ota_run(const char *dir, const char *bin, int version)
{
    const TickType_t end = xTaskGetTickCount() + pdMS_TO_TICKS(WU_OTA_TIMEOUT_S * 1000);
    char url[160];
    wu_wifi_t wifi;
    int remote = -1;

    if (!wu_wifi_load(&wifi)) {
        ESP_LOGI(TAG, "no internet WiFi saved, no update check");
        return;
    }
    ESP_LOGI(TAG, "version %d, checking GitHub for an update", version);
    snprintf(url, sizeof(url), REPO_URL "%s/main/config.h", dir);
    while (true) {
        int32_t left_ms = (int32_t)(end - xTaskGetTickCount()) * portTICK_PERIOD_MS;
        if (left_ms <= 0) {
            break;
        }
        if (wu_wifi_connect(&wifi, left_ms) && (remote = remote_version(url)) >= 0) {
            break;
        }
        wu_wifi_disconnect();   // back on the ESP-NOW channel between tries
        vTaskDelay(pdMS_TO_TICKS(RETRY_MS));
    }
    if (remote < 0) {
        ESP_LOGW(TAG, "WiFi \"%s\" or GitHub not reachable within %d s, no update", wifi.ssid, WU_OTA_TIMEOUT_S);
    } else if (remote <= version) {
        ESP_LOGI(TAG, "version %d on GitHub, no update", remote);
    } else {
        snprintf(url, sizeof(url), REPO_URL "%s/bin/%s", dir, bin);
        flash(url, version);
    }
    wu_wifi_disconnect();
}
