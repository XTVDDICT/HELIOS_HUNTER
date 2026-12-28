# HELIOS_HUNTER for YYSLUPING 3.5-inch displays

This standalone version runs on the ESP32-S3 controller from a NerdQAxe++ display module. It mines on the display controller itself and does not control an ASIC. The tested board has 32 MB flash, 8 MB OPI PSRAM and a 480 × 320 parallel display. Confirm your hardware before installing.

[Download YYSLUPING v0.1](https://github.com/XTVDDICT/HELIOS_HUNTER/releases/tag/yysluping-v0.1). The ILI9341 and ST7789 CYD downloads are incompatible with this board.

[Open the sketch](src/HELIOS_HUNTER_YYSLUPING/HELIOS_HUNTER_YYSLUPING.ino). The top button advances one page and the bottom button goes back. The tested board has no touch input, rear LED or speaker. Observed mining speed was about 375 kH/s on one unit.

## Installation and updates

Back up the original controller before replacing its firmware. The first install erases existing data. Use only binaries built for this YYSLUPING variant.

| Purpose | Release file | Address | Erase all |
| --- | --- | --- | --- |
| First install | HELIOS_HUNTER_YYSLUPING_v0.1_merged.bin | 0x0 | Yes |
| Update an existing YYSLUPING installation with the same partition layout | HELIOS_HUNTER_YYSLUPING_v0.1_update.bin | 0x10000 | No |

Use ESP32-S3, DIO, 80 MHz and 32 MB flash. For updates, select only the application file and keep erase disabled to preserve settings. Never use the merged image for a settings-preserving update.

After a fresh install, join HELIOS_HUNTER_SETUP and open http://192.168.4.1 to configure 2.4 GHz Wi-Fi. Then open the IP shown on the screen to configure mining and balances.

## Build settings

Use ESP32S3 Dev Module (Espressif core 3.3.12), 240 MHz, OPI PSRAM, Hardware CDC and JTAG, USB CDC On Boot enabled, Huge APP and the included partitions.csv. Libraries used were LovyanGFX 1.3.1, ArduinoJson 7.4.3 and WiFiManager 2.0.17.