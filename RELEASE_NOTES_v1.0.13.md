# HELIOS_HUNTER v1.0.13

- Block Found Audio uses the new 2.48-second clip. Enable it under Device, set volume from 25% to 100%, or use Test alert to preview it on the CYD speaker.
- Optional pool failover switches after three failed pool sessions and keeps a working backup connected.
- Optional page cycling rotates through Home and enabled coin pages every 5–300 seconds. Cycling pauses during sleep, touch input, and alerts.

Choose the firmware matching your ILI9341 or ST7789 screen.

## Fresh install

Connect the CYD with a USB data cable, select its serial port in an ESP32 flasher, and program the matching v1.0.13 merged file at `0x0`. A fresh install clears saved device settings. Restart, join HELIOS_HUNTER_SETUP, and open http://192.168.4.1 if the setup page does not open automatically. Enter your 2.4 GHz Wi-Fi credentials.

## Update and keep settings

On a device already running HELIOS_HUNTER with the Huge APP partition layout, program only the matching v1.0.13 update file at `0x10000` (four zeros after the 1). Disable full-chip erase. Restart normally after programming. This preserves saved Wi-Fi, pool and worker configuration, wallets, and device preferences.
