#pragma once

// Firmware version, a plain integer. To release: raise it, build with `release`, and push this file together
// with the binary in ../bin. Devices read this file from GitHub (main) at startup and update when it is higher.
// Keep this file under 1 KB: devices read only that much.
#define FW_VERSION 1
