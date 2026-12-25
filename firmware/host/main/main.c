// Host: USB host for one USB-RS485 adapter (CH34x, CP210x, FTDI, PL2303 or standard CDC-ACM). Frames
// received from RS485 go to the dongle over ESP-NOW; frames from the dongle are written to RS485 in one
// piece. Line coding set on the dongle's computer is applied to the adapter.
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/stream_buffer.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "usb/usb_host.h"
#include "usb/cdc_acm_host.h"
#include "usb/vcp_ch34x.h"
#include "usb/vcp_cp210x.h"
#include "usb/vcp_ftdi.h"
#include "wu_link.h"
#include "wifi_cfg.h"

// Work for the main task besides WU_MSG_DATA and WU_MSG_CODING. Data: VID, PID.
#define WORK_ADAPTER_NEW  0x80
#define WORK_ADAPTER_GONE 0x81
#define WORK_SEND_WIFI    0x82  // no data: send the saved WiFi credentials to the dongle

#define PL2303_VID 0x067B
#define PL2303_PID 0x2303

typedef struct {
    uint8_t type;
    uint16_t len;
    uint8_t data[WU_MAX_DATA];
} work_t;

static const char *TAG = "wu_host";
static QueueHandle_t work_queue;        // in order: data and line coding from the dongle, adapter events
static StreamBufferHandle_t from_rs485;
static uint8_t dongle_mac[6];
static volatile bool dongle_known;
static TickType_t last_beacon;          // last beacon from the dongle, only the Wi-Fi task uses it
static volatile bool have_coding;       // false until the dongle sends its line coding
static volatile uint32_t gap_ticks;     // frame end silence for the current line coding
static bool adapter_pl2303;             // the driver has no line coding for it: apply_coding() sends it

static void post_work(work_t *w, uint8_t type, const void *data, size_t len, TickType_t wait)
{
    w->type = type;
    w->len = len;
    memcpy(w->data, data, len);
    if (!xQueueSend(work_queue, w, wait)) {
        ESP_LOGW(TAG, "work queue full, message type %u dropped", type);
    }
}

static void rx_cb(const uint8_t mac[6], uint8_t type, const uint8_t *data, size_t len)
{
    static work_t w;    // only the Wi-Fi task calls this

    if (type == WU_MSG_BEACON) {
        const wu_beacon_data_t *b = (const wu_beacon_data_t *)data;
        if (len != sizeof(*b) || b->role != WU_ROLE_DONGLE) {
            return;
        }
        TickType_t now = xTaskGetTickCount();
        if (!dongle_known || memcmp(mac, dongle_mac, 6) != 0) {
            ESP_LOGI(TAG, "dongle " MACSTR, MAC2STR(mac));
            memcpy(dongle_mac, mac, 6);
            dongle_known = true;
            post_work(&w, WORK_SEND_WIFI, NULL, 0, 0);
        } else if (now - last_beacon > pdMS_TO_TICKS(3000)) {
            // Back after a gap: it may have missed a WiFi change or lost its NVS.
            ESP_LOGI(TAG, "dongle back");
            post_work(&w, WORK_SEND_WIFI, NULL, 0, 0);
        }
        last_beacon = now;
        // After a reboot of this host: take the line coding from the beacon.
        if (!have_coding && b->coding.baud != 0) {
            post_work(&w, WU_MSG_CODING, &b->coding, sizeof(b->coding), 0);
        }
        return;
    }
    if (!dongle_known || memcmp(mac, dongle_mac, 6) != 0 ||
        !(type == WU_MSG_DATA || (type == WU_MSG_CODING && len == sizeof(wu_coding_t)))) {
        return;
    }
    post_work(&w, type, data, len, 0);
}

// Called from the wifi_cfg task.
static void wifi_saved_cb(void)
{
    static work_t w;

    post_work(&w, WORK_SEND_WIFI, NULL, 0, portMAX_DELAY);
}

// Called from the CDC-ACM driver task.
static void new_dev_cb(usb_device_handle_t usb_dev)
{
    static work_t w;
    const usb_device_desc_t *desc;

    if (usb_host_get_device_descriptor(usb_dev, &desc) == ESP_OK) {
        const uint16_t ids[2] = { desc->idVendor, desc->idProduct };
        post_work(&w, WORK_ADAPTER_NEW, ids, sizeof(ids), portMAX_DELAY);
    }
}

// Called from the CDC-ACM driver task.
static void adapter_event_cb(const cdc_acm_host_dev_event_data_t *event, void *ctx)
{
    static work_t w;

    if (event->type == CDC_ACM_HOST_DEVICE_DISCONNECTED) {
        post_work(&w, WORK_ADAPTER_GONE, NULL, 0, portMAX_DELAY);
    } else if (event->type == CDC_ACM_HOST_ERROR) {
        ESP_LOGW(TAG, "adapter error %d", event->data.error);
    }
}

// Called from the CDC-ACM driver task.
static bool adapter_data_cb(const uint8_t *data, size_t len, void *ctx)
{
    xStreamBufferSend(from_rs485, data, len, 0);    // drops when full
    return true;
}

// RS485 -> dongle. A frame ends after a silence of 3.5 characters, or when the buffer is full.
static void from_rs485_task(void *arg)
{
    static uint8_t frame[WU_MAX_DATA];
    size_t len = 0;

    while (true) {
        size_t n = xStreamBufferReceive(from_rs485, frame + len, sizeof(frame) - len, len ? gap_ticks : portMAX_DELAY);
        len += n;
        if (len == sizeof(frame) || (len > 0 && n == 0)) {
            if (dongle_known) {
                wu_link_send(dongle_mac, WU_MSG_DATA, frame, len);
            }
            len = 0;
        }
    }
}

static void usb_lib_task(void *arg)
{
    while (true) {
        uint32_t flags;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
        if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            usb_host_device_free_all();
        }
    }
}

static void apply_coding(cdc_acm_dev_hdl_t adapter, const wu_coding_t *c)
{
    cdc_acm_line_coding_t lc = {
        .dwDTERate = c->baud, .bCharFormat = c->stop_bits, .bParityType = c->parity, .bDataBits = c->data_bits,
    };
    if (!adapter) {
        return;
    }
    // PL2303: CDC SET_LINE_CODING request to interface 0.
    esp_err_t err = adapter_pl2303 ? cdc_acm_host_send_custom_request(adapter, 0x21, 0x20, 0, 0, sizeof(lc), (uint8_t *)&lc)
                                   : cdc_acm_host_line_coding_set(adapter, &lc);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "adapter rejected line coding");
    }
}

// Prolific PL2303 (HX, HXD, TA, TB; not the older H or the newer HXN): vendor start-up sequence of the
// Linux pl2303 driver, then reset of the data pipes.
static esp_err_t pl2303_init(cdc_acm_dev_hdl_t adapter)
{
    static const struct { bool read; uint16_t value, index; } seq[] = {
        { true, 0x8484, 0 }, { false, 0x0404, 0 }, { true, 0x8484, 0 }, { true, 0x8383, 0 },
        { true, 0x8484, 0 }, { false, 0x0404, 1 }, { true, 0x8484, 0 }, { true, 0x8383, 0 },
        { false, 0, 1 }, { false, 1, 0 }, { false, 2, 0x44 }, { false, 8, 0 }, { false, 9, 0 },
    };
    uint8_t buf;

    for (size_t i = 0; i < sizeof(seq) / sizeof(seq[0]); i++) {
        esp_err_t err = cdc_acm_host_send_custom_request(adapter, seq[i].read ? 0xC0 : 0x40, 0x01,
                                                         seq[i].value, seq[i].index, seq[i].read, &buf);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}

static cdc_acm_dev_hdl_t open_adapter(uint16_t vid, uint16_t pid)
{
    const cdc_acm_host_device_config_t cfg = {
        .connection_timeout_ms = 1000,
        .out_buffer_size = WU_MAX_DATA,     // a whole frame in one transfer: no gaps on RS485
        .event_cb = adapter_event_cb,
        .data_cb = adapter_data_cb,
    };
    cdc_acm_dev_hdl_t adapter = NULL;
    esp_err_t err;

    adapter_pl2303 = vid == PL2303_VID && pid == PL2303_PID;
    if (vid == NANJING_QINHENG_MICROE_VID && (pid == CH340_PID || pid == CH340_PID_1 || pid == CH341_PID)) {
        err = ch34x_vcp_open(pid, 0, &cfg, &adapter);
    } else if (vid == SILICON_LABS_VID) {
        err = cp210x_vcp_open(pid, 0, &cfg, &adapter);
    } else if (vid == FTDI_VID) {
        err = ftdi_vcp_open(pid, 0, &cfg, &adapter);
    } else {
        // PL2303, and standard CDC-ACM adapters (CH343, CH9102, ...)
        err = cdc_acm_host_open(vid, pid, 0, &cfg, &adapter);
        if (err == ESP_OK && adapter_pl2303 && (err = pl2303_init(adapter)) != ESP_OK) {
            cdc_acm_host_close(adapter);
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "opening adapter %04x:%04x failed: %s", vid, pid, esp_err_to_name(err));
        return NULL;
    }
    ESP_LOGI(TAG, "adapter %04x:%04x opened", vid, pid);
    return adapter;
}

void app_main(void)
{
    static work_t w;
    wu_coding_t coding = WU_CODING_DEFAULT;
    cdc_acm_dev_hdl_t adapter = NULL;

    gap_ticks = wu_gap_ticks(&coding);
    work_queue = xQueueCreate(8, sizeof(work_t));
    from_rs485 = xStreamBufferCreate(4096, 1);

    const usb_host_config_t host_cfg = { .intr_flags = ESP_INTR_FLAG_LEVEL1 };
    ESP_ERROR_CHECK(usb_host_install(&host_cfg));
    xTaskCreate(usb_lib_task, "usb_lib", 4096, NULL, 10, NULL);
    const cdc_acm_host_driver_config_t cdc_cfg = {
        .driver_task_stack_size = 4096,
        .driver_task_priority = 10,
        .xCoreID = 0,
        .new_dev_cb = new_dev_cb,
    };
    ESP_ERROR_CHECK(cdc_acm_host_install(&cdc_cfg));

    wu_link_init(WU_ROLE_HOST, rx_cb);
    wifi_cfg_init(wifi_saved_cb);
    xTaskCreate(from_rs485_task, "from_rs485", 3072, NULL, 5, NULL);

    while (true) {
        xQueueReceive(work_queue, &w, portMAX_DELAY);
        switch (w.type) {
        case WU_MSG_DATA:
            if (!adapter) {
                ESP_LOGW(TAG, "no adapter, %u bytes dropped", w.len);
                break;
            }
            // The transfer ends when the adapter has taken the data, at line speed.
            uint32_t timeout_ms = w.len * wu_char_us(&coding) / 1000 + 500;
            if (cdc_acm_host_data_tx_blocking(adapter, w.data, w.len, timeout_ms) != ESP_OK) {
                ESP_LOGW(TAG, "writing %u bytes to the adapter failed", w.len);
            }
            break;
        case WU_MSG_CODING:
            memcpy(&coding, w.data, sizeof(coding));
            have_coding = true;
            gap_ticks = wu_gap_ticks(&coding);
            ESP_LOGI(TAG, "line coding %lu baud, %u data bits, parity %u, stop bits %u",
                     (unsigned long)coding.baud, coding.data_bits, coding.parity, coding.stop_bits);
            apply_coding(adapter, &coding);
            break;
        case WORK_ADAPTER_NEW:
            if (!adapter) {
                uint16_t ids[2];
                memcpy(ids, w.data, sizeof(ids));
                adapter = open_adapter(ids[0], ids[1]);
                apply_coding(adapter, &coding);
            }
            break;
        case WORK_SEND_WIFI: {
            wu_wifi_t wifi;
            if (dongle_known && wu_wifi_load(&wifi)) {
                wu_link_send(dongle_mac, WU_MSG_WIFI, &wifi, sizeof(wifi));
            }
            break;
        }
        case WORK_ADAPTER_GONE:
            ESP_LOGI(TAG, "adapter disconnected");
            cdc_acm_host_close(adapter);
            adapter = NULL;
            break;
        }
    }
}
