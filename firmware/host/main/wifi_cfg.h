#pragma once

// Open config WiFi (AP) with a web page at http://192.168.4.1 to pick the internet WiFi and type its
// password. The credentials are kept in NVS (wu_wifi_save). At startup the host also checks GitHub for a
// firmware update (wu_ota_run). The AP runs at least WIFI_CFG_AP_S after boot, until the update check is over,
// and longer while a phone or computer is connected to it.
#define WIFI_CFG_AP_S 120

// Call after wu_link_init(). saved_cb is called after new credentials are saved and tried.
void wifi_cfg_init(void (*saved_cb)(void));
