// Host: USB serial port (CDC-ACM) on the computer for the CNC machine clients. The OLED shows the
// selected client; the BOOT button selects the next one. Bytes the computer writes go to the selected
// client, no faster than its machine takes them (the computer is held off over USB). Bytes from the
// selected client go to the computer; from the others they are dropped. Line coding set by the
// computer is sent to the selected client, which keeps it.
//
// Clients are numbered 1, 2, ... in the order they first appear; the numbers are kept in NVS.
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_ssd1306.h"
#include "nvs.h"
#include "tinyusb.h"
#include "tusb_cdc_acm.h"
#include "wu_link.h"

// ESP32-S3-DevKitC-1, SSD1306 128x64 I2C OLED
#define CDC_PORT    TINYUSB_CDC_ACM_0
#define PIN_BUTTON  0       // BOOT
#define PIN_SDA     8
#define PIN_SCL     9
#define OLED_ADDR   0x3C

#define MAX_CLIENTS 16
#define ONLINE_MS   3000    // a client is offline after this long without a beacon or status
#define SEND_TRIES  20

typedef struct {
    uint8_t mac[6];
    wu_status_t status;     // last reported
    TickType_t last_seen;
    uint32_t sent;          // stream position of the next byte to it, in status.session
    uint32_t from_session;  // last data received from it
    uint32_t from_pos;
} client_t;

typedef struct {
    uint16_t len;
    uint8_t data[WU_MAX_PAYLOAD];
} frame_t;

static const char *TAG = "wu_host";
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static client_t clients[MAX_CLIENTS];   // guarded by lock; client n is clients[n - 1]
static int n_clients;
static int selected = -1;               // index into clients, -1: none
static volatile bool clients_ready;     // loaded from NVS
static volatile bool clients_changed;   // new client: save to NVS
static QueueHandle_t pc_coding;         // latest line coding set by the computer (length 1)
static QueueHandle_t to_pc;             // frames from the selected client
static TaskHandle_t to_clients_h;

static const uint8_t font5x7[][5] = {   // ' ' to 'Z', one byte per column, bit 0 at the top
    {0x00,0x00,0x00,0x00,0x00}, {0x00,0x00,0x5F,0x00,0x00}, {0x00,0x07,0x00,0x07,0x00}, {0x14,0x7F,0x14,0x7F,0x14},
    {0x24,0x2A,0x7F,0x2A,0x12}, {0x23,0x13,0x08,0x64,0x62}, {0x36,0x49,0x55,0x22,0x50}, {0x00,0x05,0x03,0x00,0x00},
    {0x00,0x1C,0x22,0x41,0x00}, {0x00,0x41,0x22,0x1C,0x00}, {0x08,0x2A,0x1C,0x2A,0x08}, {0x08,0x08,0x3E,0x08,0x08},
    {0x00,0x50,0x30,0x00,0x00}, {0x08,0x08,0x08,0x08,0x08}, {0x00,0x60,0x60,0x00,0x00}, {0x20,0x10,0x08,0x04,0x02},
    {0x3E,0x51,0x49,0x45,0x3E}, {0x00,0x42,0x7F,0x40,0x00}, {0x42,0x61,0x51,0x49,0x46}, {0x21,0x41,0x45,0x4B,0x31},
    {0x18,0x14,0x12,0x7F,0x10}, {0x27,0x45,0x45,0x45,0x39}, {0x3C,0x4A,0x49,0x49,0x30}, {0x01,0x71,0x09,0x05,0x03},
    {0x36,0x49,0x49,0x49,0x36}, {0x06,0x49,0x49,0x29,0x1E}, {0x00,0x36,0x36,0x00,0x00}, {0x00,0x56,0x36,0x00,0x00},
    {0x00,0x08,0x14,0x22,0x41}, {0x14,0x14,0x14,0x14,0x14}, {0x41,0x22,0x14,0x08,0x00}, {0x02,0x01,0x51,0x09,0x06},
    {0x32,0x49,0x79,0x41,0x3E}, {0x7E,0x11,0x11,0x11,0x7E}, {0x7F,0x49,0x49,0x49,0x36}, {0x3E,0x41,0x41,0x41,0x22},
    {0x7F,0x41,0x41,0x22,0x1C}, {0x7F,0x49,0x49,0x49,0x41}, {0x7F,0x09,0x09,0x01,0x01}, {0x3E,0x41,0x41,0x51,0x32},
    {0x7F,0x08,0x08,0x08,0x7F}, {0x00,0x41,0x7F,0x41,0x00}, {0x20,0x40,0x41,0x3F,0x01}, {0x7F,0x08,0x14,0x22,0x41},
    {0x7F,0x40,0x40,0x40,0x40}, {0x7F,0x02,0x04,0x02,0x7F}, {0x7F,0x04,0x08,0x10,0x7F}, {0x3E,0x41,0x41,0x41,0x3E},
    {0x7F,0x09,0x09,0x09,0x06}, {0x3E,0x41,0x51,0x21,0x5E}, {0x7F,0x09,0x19,0x29,0x46}, {0x46,0x49,0x49,0x49,0x31},
    {0x01,0x01,0x7F,0x01,0x01}, {0x3F,0x40,0x40,0x40,0x3F}, {0x1F,0x20,0x40,0x20,0x1F}, {0x7F,0x20,0x18,0x20,0x7F},
    {0x63,0x14,0x08,0x14,0x63}, {0x03,0x04,0x78,0x04,0x03}, {0x61,0x51,0x49,0x45,0x43},
};

static uint8_t fb[64 / 8][128];         // SSD1306 layout: 8 pages of 128 columns, bit 0 at the top

static int find_client(const uint8_t mac[6])
{
    for (int i = 0; i < n_clients; i++) {
        if (memcmp(clients[i].mac, mac, 6) == 0) {
            return i;
        }
    }
    return -1;
}

static bool is_online(const client_t *c)
{
    return c->status.session != 0 && xTaskGetTickCount() - c->last_seen < pdMS_TO_TICKS(ONLINE_MS);
}

// Caller holds lock.
static void update_status(client_t *c, const wu_status_t *s)
{
    if (s->session != c->status.session) {
        c->sent = s->rx_pos;    // client rebooted (or this host did)
    }
    c->status = *s;
    c->last_seen = xTaskGetTickCount();
}

static void rx_cb(const uint8_t mac[6], uint8_t type, const uint8_t *data, size_t len)
{
    static frame_t f;   // only the Wi-Fi task calls this
    int added = 0;      // client number, if new
    bool full = false, forward = false;

    if (!clients_ready) {
        return;
    }
    taskENTER_CRITICAL(&lock);
    int i = find_client(mac);
    if (type == WU_MSG_BEACON) {
        const wu_beacon_data_t *b = (const wu_beacon_data_t *)data;
        if (len == sizeof(*b) && b->role == WU_ROLE_CLIENT) {
            if (i < 0 && n_clients < MAX_CLIENTS) {
                i = n_clients++;
                memcpy(clients[i].mac, mac, 6);
                clients_changed = true;
                added = n_clients;
                if (selected < 0) {
                    selected = i;
                }
            }
            full = i < 0;
            if (i >= 0) {
                update_status(&clients[i], &b->status);
            }
        }
    } else if (i >= 0 && type == WU_MSG_STATUS && len == sizeof(wu_status_t)) {
        update_status(&clients[i], (const wu_status_t *)data);
    } else if (i >= 0 && type == WU_MSG_DATA && len > sizeof(wu_data_hdr_t)) {
        client_t *c = &clients[i];
        wu_data_hdr_t h;
        memcpy(&h, data, sizeof(h));
        // Retried frames already received start before from_pos.
        if (h.session != c->from_session || (int32_t)(h.offset - c->from_pos) >= 0) {
            c->from_session = h.session;
            c->from_pos = h.offset + len - sizeof(h);
            forward = i == selected;
        }
    }
    taskEXIT_CRITICAL(&lock);

    if (added) {
        ESP_LOGI(TAG, "new client %d: " MACSTR, added, MAC2STR(mac));
    } else if (full) {
        ESP_LOGW(TAG, "client " MACSTR " ignored: already %d clients", MAC2STR(mac), MAX_CLIENTS);
    }
    if (forward) {
        f.len = len - sizeof(wu_data_hdr_t);
        memcpy(f.data, data + sizeof(wu_data_hdr_t), f.len);
        if (!xQueueSend(to_pc, &f, 0)) {
            ESP_LOGW(TAG, "to computer: queue full, %u bytes dropped", f.len);
        }
    }
}

static void cdc_rx_cb(int itf, cdcacm_event_t *event)
{
    xTaskNotifyGive(to_clients_h);  // the data stays in TinyUSB's buffer until to_clients_task reads it
}

static void cdc_coding_cb(int itf, cdcacm_event_t *event)
{
    const cdc_line_coding_t *lc = event->line_coding_changed_data.p_line_coding;
    const wu_coding_t c = {
        .baud = lc->bit_rate, .stop_bits = lc->stop_bits, .parity = lc->parity, .data_bits = lc->data_bits,
    };
    xQueueOverwrite(pc_coding, &c);
    xTaskNotifyGive(to_clients_h);
}

static bool send_retry(const uint8_t mac[6], uint8_t type, const wu_data_hdr_t *h, const void *data, size_t len)
{
    for (int t = 0; t < SEND_TRIES; t++) {
        if (type == WU_MSG_DATA ? wu_link_send_data(mac, h, data, len) : wu_link_send(mac, type, data, len)) {
            return true;
        }
    }
    return false;
}

// Computer -> selected client. Reads from USB only what the client has room for.
static void to_clients_task(void *arg)
{
    static uint8_t buf[WU_MAX_PAYLOAD];
    wu_coding_t coding;

    while (true) {
        uint8_t mac[6];
        wu_data_hdr_t h = { 0 };
        size_t room = 0;
        bool online = false;

        taskENTER_CRITICAL(&lock);
        int sel = selected;
        if (sel >= 0) {
            const client_t *c = &clients[sel];
            memcpy(mac, c->mac, 6);
            online = is_online(c);
            h.session = c->status.session;
            h.offset = c->sent;
            uint32_t used = c->sent - c->status.drained;
            room = online && used < WU_CLIENT_TXBUF ? WU_CLIENT_TXBUF - used : 0;
        }
        taskEXIT_CRITICAL(&lock);

        if (xQueueReceive(pc_coding, &coding, 0)) {
            if (!online) {
                ESP_LOGW(TAG, "line coding change dropped: no client online");
            } else if (!send_retry(mac, WU_MSG_CODING, NULL, &coding, sizeof(coding))) {
                ESP_LOGW(TAG, "line coding change to client %d lost", sel + 1);
            }
        }
        size_t n = 0;
        if (room > 0) {
            tinyusb_cdcacm_read(CDC_PORT, buf, room < sizeof(buf) ? room : sizeof(buf), &n);
        }
        if (n == 0) {
            // New data, a line coding change, or a poll for room.
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10));
            continue;
        }
        if (!send_retry(mac, WU_MSG_DATA, &h, buf, n)) {
            ESP_LOGW(TAG, "to client %d: %u bytes lost", sel + 1, (unsigned)n);
        }
        // Advanced even when lost: the client counts the gap as drained.
        taskENTER_CRITICAL(&lock);
        if (clients[sel].status.session == h.session) {
            clients[sel].sent = h.offset + n;
        }
        taskEXIT_CRITICAL(&lock);
    }
}

// Selected client -> computer.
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

static void load_clients(void)
{
    nvs_handle_t nvs;
    size_t len = sizeof(clients[0].mac) * MAX_CLIENTS;
    uint8_t macs[sizeof(clients[0].mac) * MAX_CLIENTS];

    if (nvs_open("wu", NVS_READONLY, &nvs) == ESP_OK) {
        if (nvs_get_blob(nvs, "clients", macs, &len) == ESP_OK) {
            n_clients = len / 6;
            for (int i = 0; i < n_clients; i++) {
                memcpy(clients[i].mac, macs + i * 6, 6);
            }
            selected = n_clients ? 0 : -1;
        }
        nvs_close(nvs);
    }
    ESP_LOGI(TAG, "%d clients known", n_clients);
    clients_ready = true;
}

static void save_clients(void)
{
    nvs_handle_t nvs;
    uint8_t macs[sizeof(clients[0].mac) * MAX_CLIENTS];

    taskENTER_CRITICAL(&lock);
    int n = n_clients;
    for (int i = 0; i < n; i++) {
        memcpy(macs + i * 6, clients[i].mac, 6);
    }
    taskEXIT_CRITICAL(&lock);
    if (nvs_open("wu", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_blob(nvs, "clients", macs, n * 6);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
}

static esp_lcd_panel_handle_t oled_init(void)
{
    i2c_master_bus_handle_t bus;
    const i2c_master_bus_config_t bus_cfg = {
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .i2c_port = I2C_NUM_0,
        .sda_io_num = PIN_SDA,
        .scl_io_num = PIN_SCL,
        .flags.enable_internal_pullup = true,
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_cfg, &bus));

    esp_lcd_panel_io_handle_t io;
    const esp_lcd_panel_io_i2c_config_t io_cfg = {
        .dev_addr = OLED_ADDR,
        .scl_speed_hz = 400000,
        .control_phase_bytes = 1,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .dc_bit_offset = 6,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(bus, &io_cfg, &io));

    esp_lcd_panel_handle_t panel;
    esp_lcd_panel_ssd1306_config_t ssd1306_cfg = { .height = 64 };
    const esp_lcd_panel_dev_config_t panel_cfg = {
        .bits_per_pixel = 1,
        .reset_gpio_num = -1,
        .vendor_config = &ssd1306_cfg,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_ssd1306(io, &panel_cfg, &panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel, true));
    return panel;
}

// Text in the 5x7 font, each pixel scale x scale. Characters outside ' '..'Z' are skipped.
static void draw_text(int x, int y, int scale, const char *s)
{
    for (; *s; s++, x += 6 * scale) {
        if (*s < ' ' || *s > 'Z') {
            continue;
        }
        for (int col = 0; col < 5; col++) {
            for (int row = 0; row < 7; row++) {
                if (!(font5x7[*s - ' '][col] & (1 << row))) {
                    continue;
                }
                for (int px = x + col * scale; px < x + (col + 1) * scale && px < 128; px++) {
                    for (int py = y + row * scale; py < y + (row + 1) * scale && py < 64; py++) {
                        fb[py / 8][px] |= 1 << (py % 8);
                    }
                }
            }
        }
    }
}

// Top: online state. Middle: client number. Bottom: its line coding.
static void ui_task(void *arg)
{
    static const char parity[] = "NOEMS";
    static const char *const stop[] = { "1", "1.5", "2" };
    const gpio_config_t button = {
        .pin_bit_mask = 1ULL << PIN_BUTTON, .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&button));
    esp_lcd_panel_handle_t panel = oled_init();
    char shown[64] = "", text[64];
    int last_level = 1;

    while (true) {
        // Polled every 50 ms, which also debounces it.
        int level = gpio_get_level(PIN_BUTTON);
        taskENTER_CRITICAL(&lock);
        if (level == 0 && last_level == 1 && n_clients > 0) {
            selected = (selected + 1) % n_clients;
        }
        int sel = selected;
        client_t c = sel >= 0 ? clients[sel] : (client_t){ 0 };
        taskEXIT_CRITICAL(&lock);
        last_level = level;

        if (clients_changed) {
            clients_changed = false;
            save_clients();
        }

        bool online = sel >= 0 && is_online(&c);
        char top[24], num[12], bottom[24];
        snprintf(top, sizeof(top), "CLIENT %s", sel < 0 ? "" : online ? " ONLINE" : "OFFLINE");
        snprintf(num, sizeof(num), "%d", sel + 1);
        if (sel < 0) {
            snprintf(bottom, sizeof(bottom), "NO CLIENTS");
            snprintf(num, sizeof(num), "-");
        } else if (c.status.coding.baud == 0) {
            snprintf(bottom, sizeof(bottom), "?");
        } else {
            snprintf(bottom, sizeof(bottom), "%lu %u%c%s", (unsigned long)c.status.coding.baud,
                     c.status.coding.data_bits, parity[c.status.coding.parity % 5], stop[c.status.coding.stop_bits % 3]);
        }
        snprintf(text, sizeof(text), "%s|%s|%s", top, num, bottom);
        if (strcmp(text, shown) != 0) {
            strcpy(shown, text);
            memset(fb, 0, sizeof(fb));
            draw_text(0, 0, 1, top);
            draw_text((128 - ((int)strlen(num) * 30 - 5)) / 2, 14, 5, num);
            draw_text(0, 56, 1, bottom);
            esp_lcd_panel_draw_bitmap(panel, 0, 0, 128, 64, fb);
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

void app_main(void)
{
    pc_coding = xQueueCreate(1, sizeof(wu_coding_t));
    to_pc = xQueueCreate(4, sizeof(frame_t));
    xTaskCreate(to_clients_task, "to_clients", 3072, NULL, 5, &to_clients_h);

    const tinyusb_config_t tusb_cfg = { 0 };
    ESP_ERROR_CHECK(tinyusb_driver_install(&tusb_cfg));
    const tinyusb_config_cdcacm_t acm_cfg = {
        .usb_dev = TINYUSB_USBDEV_0,
        .cdc_port = CDC_PORT,
        .callback_rx = cdc_rx_cb,
        .callback_line_coding_changed = cdc_coding_cb,
    };
    ESP_ERROR_CHECK(tusb_cdc_acm_init(&acm_cfg));

    wu_link_init(WU_ROLE_HOST, rx_cb);
    load_clients();
    xTaskCreate(to_pc_task, "to_pc", 3072, NULL, 5, NULL);
    xTaskCreate(ui_task, "ui", 4096, NULL, 2, NULL);
}
