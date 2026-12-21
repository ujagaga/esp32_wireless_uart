#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

// ESP-NOW link between the host (USB serial port on the computer) and the clients (RS-232 ports on the
// CNC machines).
//
// Every device broadcasts a beacon every second, authenticated with an HMAC of the shared key
// (wu_key.h). A valid beacon adds its sender as an encrypted ESP-NOW peer (LMK = shared key),
// so everything else goes over encrypted unicast. Payloads up to WU_MAX_DATA need ESP-NOW v2.

#define WU_ROLE_HOST    1
#define WU_ROLE_CLIENT  2

#define WU_MSG_BEACON   1   // data: wu_beacon_data_t
#define WU_MSG_DATA     2   // data: wu_data_hdr_t + serial bytes
#define WU_MSG_CODING   3   // host -> client: wu_coding_t, set by the computer
#define WU_MSG_STATUS   4   // client -> host: wu_status_t, sent when it changes

#define WU_MAX_DATA     1024    // longest message payload

#define WU_WIFI_CHANNEL 1

// Bytes from the host a client can hold while the CNC holds it off with CTS. The host sends no more
// than this beyond what the client reports as drained.
#define WU_CLIENT_TXBUF (32 * 1024)

// Same encoding as USB CDC line coding.
typedef struct __attribute__((packed)) {
    uint32_t baud;
    uint8_t stop_bits;  // 0: 1, 1: 1.5, 2: 2
    uint8_t parity;     // 0 none, 1 odd, 2 even, 3 mark, 4 space
    uint8_t data_bits;
} wu_coding_t;

// Philips CNC 432 (Maho): 2400 baud, 7 data bits, even parity, 2 stop bits.
#define WU_CODING_DEFAULT { .baud = 2400, .stop_bits = 2, .parity = 2, .data_bits = 7 }

// Client state. A session starts when the client boots; positions count bytes since then.
typedef struct __attribute__((packed)) {
    wu_coding_t coding;
    uint32_t session;   // random, never 0
    uint32_t rx_pos;    // end of the data accepted from the host
    uint32_t drained;   // part of rx_pos written to the UART (or lost)
} wu_status_t;

typedef struct __attribute__((packed)) {
    uint8_t role;
    wu_status_t status; // client only; zero from the host
} wu_beacon_data_t;

// Start of every WU_MSG_DATA. Senders retry a frame until it is acknowledged, so the receiver drops
// frames that start before what it already has.
typedef struct __attribute__((packed)) {
    uint32_t session;   // the client's session
    uint32_t offset;    // stream position of the first byte
} wu_data_hdr_t;

#define WU_MAX_PAYLOAD (WU_MAX_DATA - sizeof(wu_data_hdr_t))

// Called from the Wi-Fi task: keep it short, don't call wu_link_send() from it.
typedef void (*wu_link_rx_cb_t)(const uint8_t mac[6], uint8_t type, const uint8_t *data, size_t len);

// Initialises NVS, Wi-Fi (STA, fixed channel) and ESP-NOW, and starts the beacon task.
void wu_link_init(uint8_t role, wu_link_rx_cb_t cb);

// Client: status put in this device's beacons.
void wu_link_set_status(const wu_status_t *status);

// Encrypted unicast to a peer that has sent a valid beacon. len <= WU_MAX_DATA.
// Blocks until the message is acknowledged or lost, so messages arrive in order. True if acknowledged.
bool wu_link_send(const uint8_t mac[6], uint8_t type, const void *data, size_t len);

// Same, with a data header in front of the bytes. len <= WU_MAX_PAYLOAD.
bool wu_link_send_data(const uint8_t mac[6], const wu_data_hdr_t *hdr, const void *data, size_t len);
