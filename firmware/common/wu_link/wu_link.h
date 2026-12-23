#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

// ESP-NOW link between the host (USB-RS485 adapter side) and the dongle (USB serial port on the computer).
//
// Both sides broadcast a beacon every second, authenticated with an HMAC of the shared key
// (wu_key.h). A valid beacon adds its sender as an encrypted ESP-NOW peer (LMK = shared key),
// so serial data only goes over encrypted unicast. Payloads up to WU_MAX_DATA need ESP-NOW v2.

#define WU_ROLE_HOST    1
#define WU_ROLE_DONGLE  2

#define WU_MSG_BEACON   1   // data: wu_beacon_data_t
#define WU_MSG_DATA     2   // data: one serial frame
#define WU_MSG_CODING   3   // dongle -> host: wu_coding_t, set by the computer
#define WU_MSG_WIFI     4   // host -> dongle: wu_wifi_t, the internet WiFi set on the host's config page

#define WU_MAX_DATA     1024    // longest frame forwarded in one piece

#define WU_WIFI_CHANNEL 1

// Same encoding as USB CDC line coding.
typedef struct __attribute__((packed)) {
    uint32_t baud;
    uint8_t stop_bits;  // 0: 1, 1: 1.5, 2: 2
    uint8_t parity;     // 0 none, 1 odd, 2 even, 3 mark, 4 space
    uint8_t data_bits;
} wu_coding_t;

#define WU_CODING_DEFAULT { .baud = 9600, .stop_bits = 0, .parity = 0, .data_bits = 8 }

typedef struct __attribute__((packed)) {
    uint8_t role;
    wu_coding_t coding; // dongle: line coding last sent to the host (the host uses it after a reboot)
} wu_beacon_data_t;

// Internet WiFi credentials, NUL-terminated.
typedef struct __attribute__((packed)) {
    char ssid[33];
    char pass[65];
} wu_wifi_t;

// Called from the Wi-Fi task: keep it short, don't call wu_link_send() from it.
typedef void (*wu_link_rx_cb_t)(const uint8_t mac[6], uint8_t type, const uint8_t *data, size_t len);

// Initialises NVS, Wi-Fi (STA with its default netif, fixed channel) and ESP-NOW, and starts the beacon task.
void wu_link_init(uint8_t role, wu_link_rx_cb_t cb);

// Line coding put in this device's beacons.
void wu_link_set_coding(const wu_coding_t *coding);

// Encrypted unicast to a peer that has sent a valid beacon. len <= WU_MAX_DATA.
// Blocks until the frame is acknowledged or lost, so messages arrive in order.
void wu_link_send(const uint8_t mac[6], uint8_t type, const void *data, size_t len);

// Internet WiFi credentials kept in NVS. Call after wu_link_init(). Load returns false if none are stored.
bool wu_wifi_load(wu_wifi_t *wifi);
void wu_wifi_save(const wu_wifi_t *wifi);   // writes only when they changed

// Joins the internet WiFi. Returns true when it got an IP address within timeout_ms. The radio moves to the
// router's channel, so ESP-NOW is down until wu_wifi_disconnect().
bool wu_wifi_connect(const wu_wifi_t *wifi, uint32_t timeout_ms);

// Leaves the internet WiFi and brings the radio (and an AP, if running) back to WU_WIFI_CHANNEL.
void wu_wifi_disconnect(void);

// Time of one character on the line, in microseconds.
uint32_t wu_char_us(const wu_coding_t *coding);

// Silence that ends a frame (Modbus RTU: 3.5 characters, 1.75 ms above 19200 baud), in ticks, rounded up.
uint32_t wu_gap_ticks(const wu_coding_t *coding);
