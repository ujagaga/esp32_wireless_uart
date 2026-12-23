#pragma once

// Open config WiFi (AP) with a web page at http://192.168.4.1 to pick the internet WiFi and type its
// password. The credentials are kept in NVS (wu_wifi_save). The AP runs for WIFI_CFG_AP_MINUTES after boot,
// and longer while a phone or computer is connected to it.
#define WIFI_CFG_AP_MINUTES 5

// Call after wu_link_init(). saved_cb is called after new credentials are saved and tried.
void wifi_cfg_init(void (*saved_cb)(void));
