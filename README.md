# ESP32 Wireless UART

Wireless link for a USB-RS485 adapter. An ESP32-S2 is the **USB host** for the adapter and sends its data over **ESP-NOW** to an ESP32-S2 dongle plugged into the computer. The dongle is an ordinary USB serial port (`/dev/ttyACM*`, COM port on Windows, no driver). Baud rate, parity and stop bits set on the computer are applied to the adapter. Meant for Modbus RTU and DLMS/HDLC (smart meters).

## Hardware

- **Host:** nanoUART-W1 (ESP32-S2). Any ESP32-S2/S3 with native USB OTG works (adjust `sdkconfig.defaults`). Its USB port connects through an OTG adapter to the USB-RS485 adapter (CH34x, CP210x, FTDI FT232/FT231, PL2303 HX/HXD/TA/TB, or a standard CDC-ACM chip such as CH343/CH9102). Tested: CP2102 (on an earlier ESP32-S3 host; not yet on the S2). FTDI holds received data up to 16 ms before passing it to USB, so frames from RS485 split more often. The board must supply 5 V on VBUS: power it on the 5V pin; if the adapter gets no power, check for a diode between 5V and VBUS.
- **Dongle:** nanoUART-W1 (ESP32-S2). Any ESP32-S2/S3 with native USB works (adjust `sdkconfig.defaults`); ESP32-C3/C6 cannot be used (no USB OTG). LED (GPIO17): off with no host, short flash every 2 s when connected, fast blink during a transfer.
- Both boards use their USB port for the application, so logs go to UART0 (GPIO43 TX / GPIO44 RX). To flash: hold BOOT, press RST, connect USB.

## Software

ESP-IDF v5.5 (`esp_tinyusb`, `usb_host_ch34x_vcp`, `usb_host_cp210x_vcp` from the component registry). Install as in the [ESP-IDF get-started guide](https://docs.espressif.com/projects/esp-idf/en/stable/esp32s2/get-started/), into `~/esp/esp-idf`.

```sh
tools/build_host.sh [upload]
tools/build_dongle.sh [upload]
PORT=/dev/ttyACM1 tools/build_host.sh upload   # other port (default /dev/ttyACM0)
```

`upload` does not reset the board: put it in download mode first (hold BOOT, press RST), and press RST after flashing.

After changing the chip (`CONFIG_IDF_TARGET`) in a firmware's `sdkconfig.defaults`, run `idf.py set-target <chip>` in that firmware folder (or delete its `sdkconfig`): an existing `sdkconfig` keeps the old target. The build scripts stop if the two differ.

## How it works

- The first build generates `firmware/common/wu_link/wu_key.h`, a random 16-byte key (git-ignored). Build both devices from the same checkout so they share it. Beacons (1 s) carry an HMAC of the key, so only devices with the key pair. Data is ESP-NOW-encrypted unicast (ESP-NOW v2, up to 1 KB per packet). Wi-Fi channel 1 fixed.
- **Frames:** each side collects bytes until the line is silent for 3.5 characters (1.75 ms above 19200 baud, as in Modbus RTU), then sends the frame in one packet. The other side writes it in one piece, so a frame never gets gaps on RS485. Frames longer than 1 KB are forwarded in 1 KB pieces.
- **Line coding:** the computer's baud/parity/stop bits go to the host after the data written before them, and are applied to the adapter. Default until the computer sets one: 9600 8N1. A rebooted host gets the current setting from the dongle's beacon.
- **Latency:** frame-end detection plus radio add about 10–40 ms per direction. Master response timeouts below ~100 ms may need raising.
- **Received gaps are approximate:** CH34x/CP210x pass bytes to USB in batches, so a frame from RS485 may arrive at the computer in two parts, or two quick frames as one. Fine for master/slave polling (one frame in flight).
- If no adapter is connected, or no dongle is around, data is dropped (logged on UART0).

## Internet WiFi setup

The host can store an internet WiFi (for future firmware update checks) and passes it on to the dongle.

- For 5 minutes after power-up the host runs an **open** WiFi `WU-host-XXXXXX` (end of its MAC). It stays on while a phone or computer is connected to it, and for 5 more minutes after each save (`WIFI_CFG_AP_MINUTES` in `firmware/host/main/wifi_cfg.h`).
- Join it and open http://192.168.4.1: pick a scanned network (or type the SSID), enter the password, press Save.
- The host saves the credentials in NVS and briefly connects to the network to test them. The page shows the result. ESP-NOW is fixed to channel 1, so the RS485 link is down during the test (up to 15 s) and briefly during a scan.
- The credentials go to the dongle over the encrypted ESP-NOW link after each save and when the host first sees a dongle. The dongle keeps them in its own NVS.
- The config WiFi is open: anyone nearby can change the saved network while it runs, and the password travels unencrypted from the phone to the host.

## Layout

```
firmware/host            host: USB host for the RS485 adapter (ESP32-S2 nanoUART-W1)
firmware/dongle          dongle: USB serial port on the computer (ESP32-S2 nanoUART-W1)
firmware/common/wu_link  ESP-NOW link shared by both
tools/build_*.sh         build / flash each firmware (via tools/fw_build.sh)
```
