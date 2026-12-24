// Client: RS-232 port of one CNC machine (ESP32-C3 + MAX3232). Bytes from the host are written to the
// UART as fast as the machine takes them (CTS); bytes from the machine go to the host, and RTS holds the
// machine off while they can't be taken. Line coding set on the host's computer is applied and saved.
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/stream_buffer.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "driver/uart.h"
#include "nvs.h"
#include "wu_link.h"

// ESP32-C3 SuperMini. Not GPIO20/21: the ROM prints boot messages on GPIO21. Not GPIO2: strapping pin.
#define UART_PORT  UART_NUM_1
#define PIN_TX     4
#define PIN_RX     3
#define PIN_RTS    1
#define PIN_CTS    0
#define SEND_TRIES 20

static const char *TAG = "wu_client";
static StreamBufferHandle_t to_uart;    // bytes from the host
static QueueHandle_t new_coding;        // line coding from the host (length 1)
static portMUX_TYPE status_lock = portMUX_INITIALIZER_UNLOCKED;
static wu_status_t status;              // guarded by status_lock
static TaskHandle_t status_task_h;
static uint8_t host_mac[6];
static volatile bool host_known;

static void rx_cb(const uint8_t mac[6], uint8_t type, const uint8_t *data, size_t len)
{
    if (type == WU_MSG_BEACON) {
        if (data[0] != WU_ROLE_HOST) {
            return;
        }
        if (!host_known || memcmp(mac, host_mac, 6) != 0) {
            ESP_LOGI(TAG, "host " MACSTR, MAC2STR(mac));
            memcpy(host_mac, mac, 6);
            host_known = true;
        }
        return;
    }
    if (!host_known || memcmp(mac, host_mac, 6) != 0) {
        return;
    }
    if (type == WU_MSG_CODING && len == sizeof(wu_coding_t)) {
        xQueueOverwrite(new_coding, data);
        return;
    }
    if (type != WU_MSG_DATA || len <= sizeof(wu_data_hdr_t)) {
        return;
    }
    wu_data_hdr_t h;
    memcpy(&h, data, sizeof(h));
    data += sizeof(h);
    len -= sizeof(h);

    taskENTER_CRITICAL(&status_lock);
    uint32_t pos = status.rx_pos;
    bool take = h.session == status.session && (int32_t)(h.offset - pos) >= 0;
    taskEXIT_CRITICAL(&status_lock);
    if (!take) {
        return;     // other session, or a retried frame already taken
    }
    // The host sends no more than fits, so this only drops after a lost status.
    size_t n = xStreamBufferSend(to_uart, data, len, 0);
    if (h.offset != pos || n < len) {
        ESP_LOGW(TAG, "from host: %lu bytes lost, %u dropped", (unsigned long)(h.offset - pos), (unsigned)(len - n));
    }
    taskENTER_CRITICAL(&status_lock);
    status.rx_pos = h.offset + len;
    status.drained += (h.offset - pos) + (len - n);
    taskEXIT_CRITICAL(&status_lock);
    xTaskNotifyGive(status_task_h);
}

static void apply_coding(const wu_coding_t *c)
{
    // Mark and space parity are not supported: none.
    static const uart_parity_t parity[] = { UART_PARITY_DISABLE, UART_PARITY_ODD, UART_PARITY_EVEN };
    static const uart_stop_bits_t stop[] = { UART_STOP_BITS_1, UART_STOP_BITS_1_5, UART_STOP_BITS_2 };

    ESP_LOGI(TAG, "line coding %lu baud, %u data bits, parity %u, stop bits %u",
             (unsigned long)c->baud, c->data_bits, c->parity, c->stop_bits);
    uart_set_baudrate(UART_PORT, c->baud);
    uart_set_word_length(UART_PORT, c->data_bits >= 5 && c->data_bits <= 8 ? c->data_bits - 5 : UART_DATA_8_BITS);
    uart_set_parity(UART_PORT, c->parity < 3 ? parity[c->parity] : UART_PARITY_DISABLE);
    uart_set_stop_bits(UART_PORT, c->stop_bits < 3 ? stop[c->stop_bits] : UART_STOP_BITS_1);
}

static void save_coding(const wu_coding_t *c)
{
    nvs_handle_t nvs;
    if (nvs_open("wu", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_blob(nvs, "coding", c, sizeof(*c));
        nvs_commit(nvs);
        nvs_close(nvs);
    }
}

static void load_coding(wu_coding_t *c)
{
    nvs_handle_t nvs;
    size_t len = sizeof(*c);
    if (nvs_open("wu", NVS_READONLY, &nvs) == ESP_OK) {
        nvs_get_blob(nvs, "coding", c, &len);
        nvs_close(nvs);
    }
}

// Host -> machine. A line coding change waits until the data received before it is out.
static void to_uart_task(void *arg)
{
    uint8_t buf[256];
    wu_coding_t c;

    while (true) {
        size_t n = xStreamBufferReceive(to_uart, buf, sizeof(buf), pdMS_TO_TICKS(50));
        if (n > 0) {
            uart_write_bytes(UART_PORT, buf, n);    // blocks while the machine holds CTS off
            taskENTER_CRITICAL(&status_lock);
            status.drained += n;
            taskEXIT_CRITICAL(&status_lock);
            xTaskNotifyGive(status_task_h);
        } else if (xQueueReceive(new_coding, &c, 0)) {
            uart_wait_tx_done(UART_PORT, portMAX_DELAY);
            apply_coding(&c);
            save_coding(&c);
            taskENTER_CRITICAL(&status_lock);
            status.coding = c;
            taskEXIT_CRITICAL(&status_lock);
            xTaskNotifyGive(status_task_h);
        }
    }
}

// Machine -> host, in frames of what arrived within 50 ms.
static void from_uart_task(void *arg)
{
    static uint8_t buf[WU_MAX_PAYLOAD];
    uint32_t pos = 0;

    while (true) {
        int n = uart_read_bytes(UART_PORT, buf, sizeof(buf), pdMS_TO_TICKS(50));
        if (n <= 0) {
            continue;
        }
        if (host_known) {
            taskENTER_CRITICAL(&status_lock);
            const wu_data_hdr_t h = { .session = status.session, .offset = pos };
            taskEXIT_CRITICAL(&status_lock);
            int t = 0;
            while (t < SEND_TRIES && !wu_link_send_data(host_mac, &h, buf, n)) {
                t++;
            }
            if (t == SEND_TRIES) {
                ESP_LOGW(TAG, "to host: %d bytes lost", n);
            }
        }
        pos += n;
    }
}

// Sends the status to the host when it changes, at most every 20 ms. Beacons carry it too.
static void status_task(void *arg)
{
    wu_status_t sent = { 0 }, now;

    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        taskENTER_CRITICAL(&status_lock);
        now = status;
        taskEXIT_CRITICAL(&status_lock);
        wu_link_set_status(&now);
        if (host_known && memcmp(&now, &sent, sizeof(now)) != 0 &&
            wu_link_send(host_mac, WU_MSG_STATUS, &now, sizeof(now))) {
            sent = now;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

void app_main(void)
{
    to_uart = xStreamBufferCreate(WU_CLIENT_TXBUF, 1);
    new_coding = xQueueCreate(1, sizeof(wu_coding_t));
    wu_link_init(WU_ROLE_CLIENT, rx_cb);

    wu_coding_t coding = WU_CODING_DEFAULT;
    load_coding(&coding);
    const uart_config_t cfg = {
        .baud_rate = coding.baud,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_CTS_RTS,
        .rx_flow_ctrl_thresh = 100,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_driver_install(UART_PORT, 2048, 0, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(UART_PORT, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(UART_PORT, PIN_TX, PIN_RX, PIN_RTS, PIN_CTS));
    apply_coding(&coding);

    // Until the session is set, rx_cb takes no data (the host never sends session 0).
    taskENTER_CRITICAL(&status_lock);
    status.coding = coding;
    status.session = esp_random() | 1;
    taskEXIT_CRITICAL(&status_lock);

    xTaskCreate(status_task, "status", 3072, NULL, 4, &status_task_h);
    xTaskCreate(to_uart_task, "to_uart", 3072, NULL, 5, NULL);
    xTaskCreate(from_uart_task, "from_uart", 3072, NULL, 5, NULL);
    xTaskNotifyGive(status_task_h);
}
