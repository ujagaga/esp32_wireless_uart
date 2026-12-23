# Notes for Claude

## Future plans

- **G-code from a website, no PC:** a web server where a G-code file is uploaded and the transfer triggered. A single standalone device (no host, no ESP-NOW) downloads it and sends it slowly to the machine. Without ESP-NOW it can stay on the internet WiFi, so the channel-1 conflict of the host/dongle design does not apply, and it can stream the file in chunks while sending. It needs the machine-side interface of the host firmware (USB host for the RS485 adapter, or UART + RS485 transceiver) plus `wu_wifi_*` and `wu_ota`. Prefer reply-based flow control (wait for the machine's answer) over fixed delays.
- **Dropped: traffic logging to a log server.** Protocol analysis is done on the PC instead (usbmon/Wireshark, USBPcap, or a serial proxy), since all traffic passes through it.
