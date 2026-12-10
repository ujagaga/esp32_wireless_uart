// Host: USB host for one USB-RS485 adapter (CH34x or CP210x). Frames received from RS485 go to the
// dongle over ESP-NOW; frames from the dongle are written to RS485 in one piece. Line coding set on
// the dongle's computer is applied to the adapter.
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
#include "wu_link.h"

// Work for the main task besides WU_MSG_DATA and WU_MSG_CODING. Data: VID, PID.
#define WORK_ADAPTER_NEW  0x80
#define WORK_ADAPTER_GONE 0x81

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
static volatile bool have_coding;       // false until the dongle sends its line coding
static volatile uint32_t gap_ticks;     // frame end silence for the current line coding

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
        if (!dongle_known || memcmp(mac, dongle_mac, 6) != 0) {
            ESP_LOGI(TAG, "dongle " MACSTR, MAC2STR(mac));
            memcpy(dongle_mac, mac, 6);
            dongle_known = true;
        }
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
    if (adapter && cdc_acm_host_line_coding_set(adapter, &lc) != ESP_OK) {
        ESP_LOGW(TAG, "adapter rejected line coding");
    }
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

    if (vid == NANJING_QINHENG_MICROE_VID) {
        err = ch34x_vcp_open(pid, 0, &cfg, &adapter);
    } else if (vid == SILICON_LABS_VID) {
        err = cp210x_vcp_open(pid, 0, &cfg, &adapter);
    } else {
        ESP_LOGW(TAG, "USB device %04x:%04x is not a CH34x or CP210x adapter", vid, pid);
        return NULL;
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
        case WORK_ADAPTER_GONE:
            ESP_LOGI(TAG, "adapter disconnected");
            cdc_acm_host_close(adapter);
            adapter = NULL;
            break;
        }
    }
}
