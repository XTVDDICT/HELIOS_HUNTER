#pragma once

// HELIOS_HUNTER - YYSLUPING Big Screen Edition hardware profile.
//
// Values recovered from this controller's own stock firmware and confirmed by
// the user's display diagnostic (see docs/HARDWARE_RESEARCH.md):
//   ESP32-S3 (silicon v0.2), 8 MB PSRAM, 32 MB flash, USB serial/JTAG.
//   480 x 320 ST7789-compatible panel on an 8-bit i80 parallel bus.
//   Two buttons (GPIO 0 top = next, GPIO 14 bottom = back), no touchscreen.
//   Backlight GPIO 38 on/off only. No speaker, no rear RGB LED.

#include <stdint.h>

namespace helios_hw {

constexpr uint8_t kHardwareRevision = 1;

// Display geometry (landscape, after rotation).
constexpr int16_t kScreenWidth = 480;
constexpr int16_t kScreenHeight = 320;

// Panel geometry in its native portrait orientation.
constexpr int16_t kPanelWidth = 320;
constexpr int16_t kPanelHeight = 480;

// 8-bit Intel 8080 (i80) parallel display bus.
constexpr int8_t kPinLcdD0 = 39;
constexpr int8_t kPinLcdD1 = 40;
constexpr int8_t kPinLcdD2 = 41;
constexpr int8_t kPinLcdD3 = 42;
constexpr int8_t kPinLcdD4 = 45;
constexpr int8_t kPinLcdD5 = 46;
constexpr int8_t kPinLcdD6 = 47;
constexpr int8_t kPinLcdD7 = 48;
constexpr int8_t kPinLcdWr = 8;   // write strobe
constexpr int8_t kPinLcdRd = 9;   // read strobe, held high
constexpr int8_t kPinLcdDc = 7;   // data / command
constexpr int8_t kPinLcdCs = 6;
constexpr int8_t kPinLcdRst = 5;  // active low
constexpr int8_t kPinLcdPower = 15;  // display power enable, high = on
constexpr int8_t kPinBacklight = 38; // backlight, high = on

// Requested write clock from the recovered panel profile.
constexpr uint32_t kLcdWriteClockHz = 12288000;

// Buttons, active low with internal pull-up.
constexpr int8_t kPinButtonTop = 0;     // next screen
constexpr int8_t kPinButtonBottom = 14; // back screen

// Board capabilities.
constexpr bool kHasTouchscreen = false;
constexpr bool kHasRearLed = false;
constexpr bool kHasAudioOutput = false;
constexpr bool kBacklightHasVerifiedPwm = false;

// Memory. These are the values reported by the stock ROM diagnostics.
constexpr uint32_t kFlashBytes = 32U * 1024U * 1024U;
constexpr uint32_t kPsramBytes = 8U * 1024U * 1024U;

}  // namespace helios_hw
