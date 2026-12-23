// Dongle: USB serial port (CDC-ACM) on the computer. Frames the computer writes go to the host over
// ESP-NOW; frames from the host are written to the computer in one piece. Line coding (baud, parity,
// stop bits) set by the computer is sent to the host, after the data written before it.
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/stream_buffer.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "driver/gpio.h"
#include "tinyusb.h"
#include "tusb_cdc_acm.h"
#include "wu_link.h"
#include "wu_ota.h"
#include "config.h"

#define CDC_PORT TINYUSB_CDC_ACM_0
#define PIN_LED  17     // nanoUART-W1 board, active high

typedef struct {
    uint16_t len;
    uint8_t data[WU_MAX_DATA];
} frame_t;

static const char *TAG = "wu_dongle";
static StreamBufferHandle_t from_pc;    // bytes written by the computer
static QueueHandle_t pc_coding;         // latest line coding set by the computer (length 1)
static QueueHandle_t to_pc;             // frames from the host
static QueueHandle_t wifi_in;           // WiFi credentials from the host (length 1)
static uint8_t host_mac[6];
static volatile bool host_known;
static volatile TickType_t last_beacon; // last beacon from the host
static volatile TickType_t last_data;   // last frame to or from the host

static void cdc_rx_cb(int itf, cdcacm_event_t *event)
{
    uint8_t buf[64];
    size_t n;

    while (tinyusb_cdcacm_read(itf, buf, sizeof(buf), &n) == ESP_OK && n > 0) {
        xStreamBufferSend(from_pc, buf, n, 0);   // drops when full
    }
}

static void cdc_coding_cb(int itf, cdcacm_event_t *event)
{
    const cdc_line_coding_t *lc = event->line_coding_changed_data.p_line_coding;
    const wu_coding_t c = {
        .baud = lc->bit_rate, .stop_bits = lc->stop_bits, .parity = lc->parity, .data_bits = lc->data_bits,
    };
    xQueueOverwrite(pc_coding, &c);
}

static void rx_cb(const uint8_t mac[6], uint8_t type, const uint8_t *data, size_t len)
{
    static frame_t f;   // only the Wi-Fi task calls this

    if (type == WU_MSG_BEACON) {
        if (data[0] != WU_ROLE_HOST) {
            return;
        }
        if (!host_known || memcmp(mac, host_mac, 6) != 0) {
            ESP_LOGI(TAG, "host " MACSTR, MAC2STR(mac));
            memcpy(host_mac, mac, 6);
            host_known = true;
        }
        last_beacon = xTaskGetTickCount();
        return;
    }
    if (!host_known || memcmp(mac, host_mac, 6) != 0) {
        return;
    }
    if (type == WU_MSG_WIFI && len == sizeof(wu_wifi_t)) {
        xQueueOverwrite(wifi_in, data);
        return;
    }
    if (type != WU_MSG_DATA) {
        return;
    }
    last_data = xTaskGetTickCount();
    f.len = len;
    memcpy(f.data, data, len);
    if (!xQueueSend(to_pc, &f, 0)) {
        ESP_LOGW(TAG, "to computer: queue full, %u bytes dropped", (unsigned)len);
    }
}

static void send_to_host(uint8_t type, const void *data, size_t len)
{
    if (host_known) {
        wu_link_send(host_mac, type, data, len);
    }
}

// Host -> computer.
static void to_pc_task(void *arg)
{
    static frame_t f;

    while (true) {
        xQueueReceive(to_pc, &f, portMAX_DELAY);
        const uint8_t *p = f.data;
        size_t left = f.len;
        while (left > 0) {
            size_t n = tinyusb_cdcacm_write_queue(CDC_PORT, p, left);
            p += n;
            left -= n;
            if (tinyusb_cdcacm_write_flush(CDC_PORT, pdMS_TO_TICKS(100)) != ESP_OK && n == 0) {
                ESP_LOGW(TAG, "to computer: port not read, %u bytes dropped", (unsigned)left);
                break;
            }
        }
    }
}

// Computer -> host. A frame ends after a silence of 3.5 characters, or when the buffer is full.
static void from_pc_task(void *arg)
{
    static uint8_t frame[WU_MAX_DATA];
    size_t len = 0;
    wu_coding_t sent = WU_CODING_DEFAULT, now;

    while (true) {
        // While idle, wake every 10 ms to check for a line coding change.
        size_t n = xStreamBufferReceive(from_pc, frame + len, sizeof(frame) - len,
                                        len ? wu_gap_ticks(&sent) : pdMS_TO_TICKS(10));
        len += n;
        bool change = xQueuePeek(pc_coding, &now, 0) && memcmp(&now, &sent, sizeof(now)) != 0;
        if (len == sizeof(frame) || (len > 0 && (n == 0 || change))) {
            last_data = xTaskGetTickCount();
            send_to_host(WU_MSG_DATA, frame, len);
            len = 0;
        }
        // Data written before the change goes out first.
        if (change && xStreamBufferIsEmpty(from_pc)) {
            sent = now;
            ESP_LOGI(TAG, "line coding %lu baud, %u data bits, parity %u, stop bits %u",
                     (unsigned long)sent.baud, sent.data_bits, sent.parity, sent.stop_bits);
            send_to_host(WU_MSG_CODING, &sent, sizeof(sent));
            wu_link_set_coding(&sent);
        }
    }
}

// Stores WiFi credentials from the host, out of the Wi-Fi task.
static void wifi_save_task(void *arg)
{
    wu_wifi_t wifi;

    while (true) {
        xQueueReceive(wifi_in, &wifi, portMAX_DELAY);
        wifi.ssid[sizeof(wifi.ssid) - 1] = 0;
        wifi.pass[sizeof(wifi.pass) - 1] = 0;
        wu_wifi_save(&wifi);
    }
}

static void ota_task(void *arg)
{
    wu_ota_run("dongle", "wu_dongle.bin", FW_VERSION);
    vTaskDelete(NULL);
}

// Off: no host. Connected: short flash every 2 s. Transfer: fast blink.
static void led_task(void *arg)
{
    const gpio_config_t led = { .pin_bit_mask = 1ULL << PIN_LED, .mode = GPIO_MODE_OUTPUT };
    ESP_ERROR_CHECK(gpio_config(&led));

    for (uint32_t t = 0;; t++) {   // 50 ms steps
        TickType_t now = xTaskGetTickCount();
        bool on = false;
        if (host_known && now - last_beacon < pdMS_TO_TICKS(3000)) {
            on = now - last_data < pdMS_TO_TICKS(200) ? t % 2 == 0 : t % 40 == 0;
        }
        gpio_set_level(PIN_LED, on);
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

void app_main(void)
{
    from_pc = xStreamBufferCreate(4096, 1);
    pc_coding = xQueueCreate(1, sizeof(wu_coding_t));
    to_pc = xQueueCreate(4, sizeof(frame_t));
    wifi_in = xQueueCreate(1, sizeof(wu_wifi_t));

    const tinyusb_config_t tusb_cfg = { 0 };
    ESP_ERROR_CHECK(tinyusb_driver_install(&tusb_cfg));
    const tinyusb_config_cdcacm_t acm_cfg = {
        .usb_dev = TINYUSB_USBDEV_0,
        .cdc_port = CDC_PORT,
        .callback_rx = cdc_rx_cb,
        .callback_line_coding_changed = cdc_coding_cb,
    };
    ESP_ERROR_CHECK(tusb_cdc_acm_init(&acm_cfg));

    wu_link_init(WU_ROLE_DONGLE, rx_cb);
    xTaskCreate(to_pc_task, "to_pc", 3072, NULL, 5, NULL);
    xTaskCreate(from_pc_task, "from_pc", 3072, NULL, 5, NULL);
    xTaskCreate(wifi_save_task, "wifi_save", 3072, NULL, 2, NULL);
    xTaskCreate(led_task, "led", 2048, NULL, 2, NULL);
    xTaskCreate(ota_task, "ota", 8192, NULL, 3, NULL);
}
