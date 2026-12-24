# ESP32 Wireless UART

Wireless RS-232 ports for old CNC machines. An ESP32-S3 **host** plugged into the computer is an ordinary USB serial port (`/dev/ttyACM*`, COM port on Windows, no driver). Each machine gets an ESP32-C3 **client** with an RS-232 level shifter on its 25-pin port. Host and clients talk over **ESP-NOW**. The host works with one client at a time: its OLED shows the selected client number (with OFF below it while that client is offline), and a button selects the next one. Made for the Philips CNC 432 (Maho), 2400 baud 7E2 with hardware handshake.

## Hardware

- **Host:** ESP32-S3 SuperMini. Its USB port goes to the computer; logs come out of the TX pin (UART0, GPIO43, 3.3 V). 0.42" SSD1306 72x40 I2C OLED (address 0x3C): SDA GPIO8, SCL GPIO9. Button from GPIO10 to GND: next client.
- **Client:** ESP32-C3 SuperMini + MAX3232 (or similar: 2 drivers, 2 receivers). UART1: TX GPIO4, RX GPIO3, RTS GPIO1 (out), CTS GPIO0 (in). Not GPIO20/21: the ROM prints boot messages on GPIO21. Not GPIO2: strapping pin, must be high at reset. Logs on its USB port.
- **Cable** (client as the "PC" side of the CNC 432 full-handshake cable): DTR/DSR/DCD are not driven, so loop them at the machine end as the CNC 432 sheet shows.

  | MAX3232 (client)   | CNC 25-pin       |
  |--------------------|------------------|
  | TXD (from GPIO4)   | 3 (RxD)          |
  | RXD (to GPIO3)     | 2 (TxD)          |
  | RTS (from GPIO1)   | 5 (CTS)          |
  | CTS (to GPIO0)     | 4 (RTS)          |
  | GND                | 7                |
  |                    | 6 – 8 – 20 looped |

  Check it against your machine's wiring before connecting.

## Software

ESP-IDF v5.5 (`esp_tinyusb` from the component registry). Install as in the [ESP-IDF get-started guide](https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/get-started/), into `~/esp/esp-idf`.

```sh
tools/build_host.sh [upload]
tools/build_client.sh [upload]
PORT=/dev/ttyACM1 tools/build_client.sh upload   # other port (default /dev/ttyACM0)
```

Host `upload` does not reset the board: put it in download mode first (hold BOOT, press RST), and press RST after flashing. Clients reset themselves.

After changing the chip (`CONFIG_IDF_TARGET`) in a firmware's `sdkconfig.defaults`, run `idf.py set-target <chip>` in that firmware folder (or delete its `sdkconfig`): an existing `sdkconfig` keeps the old target. The build scripts stop if the two differ.

## How it works

- The first build generates `firmware/common/wu_link/wu_key.h`, a random 16-byte key (git-ignored). Build all devices from the same checkout so they share it. Beacons (1 s) carry an HMAC of the key, so only devices with the key pair. Everything else is ESP-NOW-encrypted unicast (ESP-NOW v2, up to 1 KB per packet). Wi-Fi channel 1 fixed.
- **Client numbers:** the host numbers clients 1, 2, … in the order it first hears them and keeps the list in NVS (up to 16). To renumber, erase the host's flash (`idf.py erase-flash`) and power the clients on in the wanted order. A client is shown OFF 3 s after its last beacon.
- **To the machine:** the host reads from USB only as much as the selected client has room for (32 KB buffer, reported back as the client writes it out). While the machine holds CTS off, the client's buffer fills and then the computer's writes stall: nothing is dropped, however slowly the machine takes it. With no client online, the computer's writes stall too, and that data goes to the next client that is selected.
- **From the machine:** the client sends what arrives within 50 ms as one packet. Only the selected client's data goes to the computer; the others' is dropped. The client holds the machine off with RTS while its 2 KB receive buffer is full.
- Frames lost on air are retried (20 times); retried copies the receiver already has are dropped.
- **Line coding:** baud, data bits, parity and stop bits set on the computer go to the selected client, which applies them after the data sent before them and keeps them in NVS. Default: 2400 7E2. Mark/space parity is not supported.

## Layout

```
firmware/host            host: USB serial port on the computer, OLED, client selection (ESP32-S3)
firmware/client          client: RS-232 port on the CNC machine (ESP32-C3)
firmware/common/wu_link  ESP-NOW link shared by both
tools/build_*.sh         build / flash each firmware (via tools/fw_build.sh)
```
