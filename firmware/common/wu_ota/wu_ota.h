#pragma once

// Firmware update from the GitHub repo (branch main), at startup.
//
// Joins the internet WiFi stored by wu_wifi_save(), reads FW_VERSION from firmware/<dir>/main/config.h and,
// if it is higher than `version`, flashes firmware/<dir>/bin/<bin> and restarts. Gives up when the WiFi,
// GitHub or a newer version is not there within WU_OTA_TIMEOUT_S; a download that has started is let finish.
// Returns (only when not updated) with the radio back on WU_WIFI_CHANNEL. ESP-NOW is down meanwhile.
// Blocks: run it in its own task, with about 8 KB of stack (TLS).
#define WU_OTA_TIMEOUT_S 120

void wu_ota_run(const char *dir, const char *bin, int version);
