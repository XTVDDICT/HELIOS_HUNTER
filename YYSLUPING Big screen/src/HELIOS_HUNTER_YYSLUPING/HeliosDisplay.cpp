#include "HeliosDisplay.h"

#include <WiFi.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "HeliosAssets.h"
#include "HeliosAudio.h"
#include "HeliosNetworkMemory.h"
#include "HeliosPanel.h"

namespace {

// Dark HELIOS palette, 16-bit RGB565.
constexpr uint16_t C_BLACK = 0x0000;
constexpr uint16_t C_PANEL = 0x1082;
constexpr uint16_t C_PANEL_LIGHT = 0x18E3;
constexpr uint16_t C_LINE = 0x2945;
constexpr uint16_t C_WHITE = 0xFFFF;
constexpr uint16_t C_MUTED = 0xAD55;
constexpr uint16_t C_GREEN = 0x47E9;
constexpr uint16_t C_AMBER = 0xFCC0;
constexpr uint16_t C_YELLOW = 0xFFE0;
constexpr uint16_t C_SUCCESS = 0x4E89;
constexpr uint16_t C_DANGER = 0xF2A6;
constexpr uint16_t C_CYAN = 0x07FF;

constexpr uint32_t STATS_REFRESH_MS = 2000;
constexpr uint32_t BALANCE_ALERT_POLL_MS = 500;
constexpr uint32_t POPUP_ANIM_MS = 220;
constexpr uint32_t BUTTON_DEBOUNCE_MS = 25;
constexpr uint32_t BUTTON_LONG_MS = 900;

// This panel is a 480x320 controller that is ST7789-compatible only for the
// basic commands. The verified stock firmware initialized it with a short
// sequence (sleep out, MADCTL, COLMOD, RAMCTRL, INVON, display on).
// LovyanGFX's default ST7789 table adds gate, power and gamma commands that
// put this panel into a bad scan state (horizontal bands), so use only the
// recovered commands here.
class HeliosPanel : public lgfx::Panel_ST7789 {
 protected:
  const uint8_t* getInitCommands(uint8_t listno) const override {
    if (listno != 0) return nullptr;
    static constexpr uint8_t list0[] = {
        0x11, 0x80, 130,        // SLPOUT, wait 130 ms (0x80 = delay flag)
        0x36, 1, 0x08,          // MADCTL: BGR (setRotation sets the rest)
        0x3A, 1, 0x55,          // COLMOD: 16-bit RGB565
        0xB0, 2, 0x00, 0xF0,    // RAMCTRL: big-endian pixels
        0x21, 0,                // INVON
        0x29, 0,                // DISPON
        0xFF, 0xFF,
    };
    return list0;
  }
};

class HeliosLgfx : public lgfx::LGFX_Device {
 public:
  HeliosLgfx() {
    {
      auto cfg = bus_.config();
      cfg.port = 0;
      cfg.freq_write = helios_hw::kLcdWriteClockHz;
      cfg.freq_read = 8000000;
      cfg.pin_wr = helios_hw::kPinLcdWr;
      cfg.pin_rd = helios_hw::kPinLcdRd;
      cfg.pin_rs = helios_hw::kPinLcdDc;
      cfg.pin_d0 = helios_hw::kPinLcdD0;
      cfg.pin_d1 = helios_hw::kPinLcdD1;
      cfg.pin_d2 = helios_hw::kPinLcdD2;
      cfg.pin_d3 = helios_hw::kPinLcdD3;
      cfg.pin_d4 = helios_hw::kPinLcdD4;
      cfg.pin_d5 = helios_hw::kPinLcdD5;
      cfg.pin_d6 = helios_hw::kPinLcdD6;
      cfg.pin_d7 = helios_hw::kPinLcdD7;
      bus_.config(cfg);
      panel_.setBus(&bus_);
    }
    {
      auto cfg = panel_.config();
      cfg.pin_cs = helios_hw::kPinLcdCs;
      cfg.pin_rst = helios_hw::kPinLcdRst;
      cfg.pin_busy = -1;
      cfg.memory_width = helios_hw::kPanelWidth;
      cfg.memory_height = helios_hw::kPanelHeight;
      cfg.panel_width = helios_hw::kPanelWidth;
      cfg.panel_height = helios_hw::kPanelHeight;
      cfg.offset_x = 0;
      cfg.offset_y = 0;
      // offset_rotation 4 turns rotation 1 into internal rotation 5: MADCTL
      // MV only (swap axes, no mirror), matching the recovered stock profile.
      cfg.offset_rotation = 4;
      cfg.dummy_read_pixel = 8;
      cfg.dummy_read_bits = 1;
      cfg.readable = false;
      cfg.invert = true;       // INVON, as in the recovered profile.
      cfg.rgb_order = false;   // MADCTL BGR (0x08), as in the recovered profile.
      cfg.dlen_16bit = false;
      cfg.bus_shared = false;
      panel_.config(cfg);
    }
    setPanel(&panel_);
  }

 private:
  HeliosPanel panel_;
  lgfx::Bus_Parallel8 bus_;
};

HeliosLgfx display;

struct RgbAsset {
  const uint16_t* data;
};

RgbAsset coinLogo(HeliosCoin coin) {
  switch (coin) {
    case HeliosCoin::CHTA: return {CHTA_LOGO_RGB565};
    case HeliosCoin::WJK: return {WJK_LOGO_RGB565};
    case HeliosCoin::GRLC: return {GRLC_LOGO_RGB565};
    case HeliosCoin::FIX: return {FIX_LOGO_RGB565};
    case HeliosCoin::DGB: return {DGB_LOGO_RGB565};
    case HeliosCoin::XEC: return {XEC_LOGO_RGB565};
    case HeliosCoin::ZEC: return {ZEC_LOGO_RGB565};
    case HeliosCoin::BCH: return {BCH_LOGO_RGB565};
    case HeliosCoin::BTC: return {BTC_LOGO_RGB565};
    default: return {nullptr};
  }
}

uint16_t statusColor(const String& status) {
  if (status == "HASHING" || status == "MINING") return C_SUCCESS;
  if (status == "OFF" || status.isEmpty()) return C_MUTED;
  if (status.indexOf("WIFI") >= 0 || status.indexOf("CONFIG") >= 0) return C_AMBER;
  return C_AMBER;
}

const char* kCurrencySymbols[4] = {"$", "C$", "\xC2\xA3", "EUR "};

}  // namespace

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

void HeliosDisplay::begin(HeliosSettings* settings, HeliosBalances* balances) {
  settings_ = settings;
  balances_ = balances;

  // Power and backlight start off, matching the recovered stock sequence.
  pinMode(helios_hw::kPinLcdPower, OUTPUT);
  digitalWrite(helios_hw::kPinLcdPower, LOW);
  pinMode(helios_hw::kPinBacklight, OUTPUT);
  digitalWrite(helios_hw::kPinBacklight, LOW);

  pinMode(helios_hw::kPinButtonTop, INPUT_PULLUP);
  pinMode(helios_hw::kPinButtonBottom, INPUT_PULLUP);

  buttons_[0].pin = helios_hw::kPinButtonTop;
  buttons_[1].pin = helios_hw::kPinButtonBottom;
  uint32_t now = millis();
  for (uint8_t i = 0; i < 2; ++i) {
    buttons_[i].rawDown = digitalRead(buttons_[i].pin) == LOW;
    buttons_[i].stableDown = buttons_[i].rawDown;
    buttons_[i].changedAt = now;
    buttons_[i].pressedAt = now;
  }

  display.init();
  display.setColorDepth(16);
  display.setTextWrap(false);
  digitalWrite(helios_hw::kPinLcdPower, HIGH);
  display.setRotation(settings_->data().flipped ? 3 : 1);

  appliedFlipped_ = settings_->data().flipped;
  appliedBrightness_ = settings_->data().brightness;
  appliedRearLedEnabled_ = settings_->data().rearLedEnabled;
  appliedSleepSeconds_ = settings_->data().screenSleepSeconds;
  appliedAutoCycle_ = settings_->data().autoCycleEnabled;
  appliedCycleSeconds_ = settings_->data().autoCycleSeconds;
  appliedAlertAutoClear_ = settings_->data().displayOptions.autoClear;
  appliedNightEnabled_ = settings_->data().displayOptions.nightEnabled;
  appliedNightStart_ = settings_->data().displayOptions.nightStart;
  appliedNightEnd_ = settings_->data().displayOptions.nightEnd;
  appliedNightZone_ = settings_->data().displayOptions.timezone;

  screenSleeping_ = false;
  manualSleep_ = false;
  lastInteractionAt_ = now;
  displayPolicy_.begin(now);
  setBacklight(true);
  display.fillScreen(C_BLACK);
  page_ = kDashboard;
  draw(true);
}

void HeliosDisplay::loop() {
  if (!settings_ || !balances_) return;
  const HeliosSettingsData& cfg = settings_->data();
  uint32_t now = millis();
  bool settingsChanged = false;

  if (appliedAutoCycle_ != cfg.autoCycleEnabled ||
      appliedCycleSeconds_ != cfg.autoCycleSeconds) {
    appliedAutoCycle_ = cfg.autoCycleEnabled;
    appliedCycleSeconds_ = cfg.autoCycleSeconds;
    lastCycleAt_ = now;
    settingsChanged = true;
  }
  if (appliedBrightness_ != cfg.brightness) {
    appliedBrightness_ = cfg.brightness;
    settingsChanged = true;
  }
  if (appliedRearLedEnabled_ != cfg.rearLedEnabled) {
    // No rear LED exists on this board; keep the setting value in sync only.
    appliedRearLedEnabled_ = cfg.rearLedEnabled;
    settingsChanged = true;
  }
  if (appliedSleepSeconds_ != cfg.screenSleepSeconds) {
    appliedSleepSeconds_ = cfg.screenSleepSeconds;
    settingsChanged = true;
  }
  if (appliedFlipped_ != cfg.flipped) {
    appliedFlipped_ = cfg.flipped;
    display.setRotation(appliedFlipped_ ? 3 : 1);
    redrawRequested_ = true;
    settingsChanged = true;
  }
  if (nightOptionsChanged()) {
    appliedAlertAutoClear_ = cfg.displayOptions.autoClear;
    appliedNightEnabled_ = cfg.displayOptions.nightEnabled;
    appliedNightStart_ = cfg.displayOptions.nightStart;
    appliedNightEnd_ = cfg.displayOptions.nightEnd;
    appliedNightZone_ = cfg.displayOptions.timezone;
    settingsChanged = true;
  }
  if (settingsChanged) redrawRequested_ = true;

  if (now - lastBalanceCheckAt_ >= BALANCE_ALERT_POLL_MS) {
    lastBalanceCheckAt_ = now;
    checkBalanceIncreases();
  }

  bool wasSleeping = screenSleeping_;
  if (displayPolicy_.update(now, nightClock_.active(cfg.displayOptions),
                            cfg.screenSleepSeconds, cfg.displayOptions.autoClear)) {
    clearBlockPopup();
  }
  screenSleeping_ = displayPolicy_.sleeping || manualSleep_;
  if (screenSleeping_ != wasSleeping) {
    setBacklight(!screenSleeping_);
    if (!screenSleeping_) redrawRequested_ = true;
  }

  pollButtons(now);

  if (screenSleeping_) {
    lastCycleAt_ = now;
    return;
  }

  if (blockPopupActive_) {
    lastCycleAt_ = now;
    if (now - popupAnimAt_ >= POPUP_ANIM_MS) {
      popupAnimAt_ = now;
      animateBlockPopup();
    }
    if (redrawRequested_) {
      redrawRequested_ = false;
      drawBlockPopup();
    }
    return;
  }

  if (cfg.autoCycleEnabled && !buttons_[0].stableDown && !buttons_[1].stableDown &&
      uint32_t(now - lastCycleAt_) >= uint32_t(cfg.autoCycleSeconds) * 1000U) {
    lastCycleAt_ = now;
    nextScreen(true);
    redrawRequested_ = true;
  }

  if (redrawRequested_) {
    redrawRequested_ = false;
    draw(true);
  } else if (now - lastDrawAt_ >= STATS_REFRESH_MS) {
    draw(false);
  }
}

void HeliosDisplay::showHome() {
  page_ = kDashboard;
  lastCycleAt_ = millis();
  if (screenSleeping_) {
    wakeScreen();
  } else if (!blockPopupActive_) {
    draw(true);
  }
}

uint8_t HeliosDisplay::page() const { return page_; }

void HeliosDisplay::requestRedraw() { redrawRequested_ = true; }

// ---------------------------------------------------------------------------
// Backlight, buttons and screen state
// ---------------------------------------------------------------------------

void HeliosDisplay::setBacklight(bool on) {
  backlightOn_ = on;
  digitalWrite(helios_hw::kPinBacklight, on ? HIGH : LOW);
}

void HeliosDisplay::wakeScreen() {
  displayPolicy_.touch(millis());
  manualSleep_ = false;
  lastInteractionAt_ = millis();
  screenSleeping_ = false;
  setBacklight(true);
  redrawRequested_ = false;
  if (blockPopupActive_) {
    drawBlockPopup();
  } else {
    draw(true);
  }
}

void HeliosDisplay::sleepScreen() {
  manualSleep_ = true;
  screenSleeping_ = true;
  setBacklight(false);
}

void HeliosDisplay::pollButtons(uint32_t now) {
  if (now - lastButtonPollAt_ < 10) return;
  lastButtonPollAt_ = now;
  for (uint8_t i = 0; i < 2; ++i) {
    ButtonState& b = buttons_[i];
    if (b.pin < 0) continue;
    const bool raw = digitalRead(b.pin) == LOW;
    if (raw != b.rawDown) {
      b.rawDown = raw;
      b.changedAt = now;
    }
    if (raw != b.stableDown && now - b.changedAt >= BUTTON_DEBOUNCE_MS) {
      b.stableDown = raw;
      if (raw) {
        b.pressedAt = now;
        b.longSent = false;
        b.suppress = false;
        onButtonDown(i, now);
      } else {
        if (!b.longSent && !b.suppress) onButtonShort(i, now);
        b.suppress = false;
      }
    }
    if (b.stableDown && !b.longSent && !b.suppress &&
        now - b.pressedAt >= BUTTON_LONG_MS) {
      b.longSent = true;
      onButtonLong(i, now);
    }
  }
}

void HeliosDisplay::onButtonDown(uint8_t index, uint32_t now) {
  lastInteractionAt_ = now;
  if (screenSleeping_ || manualSleep_) {
    // First press on a sleeping screen only wakes it.
    buttons_[index].suppress = true;
    wakeScreen();
    return;
  }
  if (blockPopupActive_) {
    buttons_[index].suppress = true;
    clearBlockPopup();
    return;
  }
  displayPolicy_.touch(now);
}

void HeliosDisplay::onButtonLong(uint8_t index, uint32_t now) {
  lastInteractionAt_ = now;
  if (screenSleeping_) return;
  if (index == 0) {
    // Long press on the top button toggles the backlight.
    sleepScreen();
  } else {
    // Long press on the bottom button returns to the dashboard.
    page_ = kDashboard;
    draw(true);
  }
}

void HeliosDisplay::onButtonShort(uint8_t index, uint32_t now) {
  lastInteractionAt_ = now;
  if (screenSleeping_ || blockPopupActive_) return;
  displayPolicy_.touch(now);
  lastCycleAt_ = now;
  nextScreen(index == 0);
  draw(true);
}

void HeliosDisplay::nextScreen(bool forward) {
  if (forward) {
    page_ = static_cast<uint8_t>((page_ + 1) % kScreenCount);
  } else {
    page_ = static_cast<uint8_t>((page_ + kScreenCount - 1) % kScreenCount);
  }
}

bool HeliosDisplay::nightOptionsChanged() const {
  if (!settings_) return false;
  const HunterDisplayOptions& o = settings_->data().displayOptions;
  return appliedAlertAutoClear_ != o.autoClear || appliedNightEnabled_ != o.nightEnabled ||
         appliedNightStart_ != o.nightStart || appliedNightEnd_ != o.nightEnd ||
         appliedNightZone_ != o.timezone;
}

// ---------------------------------------------------------------------------
// Drawing helpers
// ---------------------------------------------------------------------------

void HeliosDisplay::card(int16_t x, int16_t y, int16_t w, int16_t h,
                         uint16_t border) {
  display.fillRoundRect(x, y, w, h, 6, C_PANEL);
  display.drawRoundRect(x, y, w, h, 6, border ? border : C_LINE);
}

void HeliosDisplay::label(int16_t x, int16_t y, const char* text, uint16_t fg,
                          uint16_t bg) {
  display.setTextDatum(lgfx::top_left);
  display.setTextColor(fg, bg);
  display.drawString(text, x, y, 1);
}

String HeliosDisplay::fitText(const String& text, uint8_t font,
                              int16_t maxWidth) const {
  display.setTextFont(font);
  if (display.textWidth(text) <= maxWidth) return text;
  String out = text;
  while (out.length() > 1 && display.textWidth(out + "...") > maxWidth) {
    out.remove(out.length() - 1);
  }
  return out + "...";
}

void HeliosDisplay::drawValue(int16_t x, int16_t y, int16_t w, int16_t h,
                              const String& text, uint16_t fg, uint16_t bg,
                              uint8_t font, bool rightAlign) {
  display.fillRect(x, y, w, h, bg);
  const String fitted = fitText(text, font, w);
  display.setTextDatum(rightAlign ? lgfx::top_right : lgfx::top_left);
  display.setTextColor(fg, bg);
  display.drawString(fitted, rightAlign ? x + w : x, y, font);
  display.setTextDatum(lgfx::top_left);
}

void HeliosDisplay::drawScaledAsset(int16_t x, int16_t y, uint8_t scale,
                                    const uint16_t* pixels, uint16_t width,
                                    uint16_t height) {
  if (!pixels || scale == 0) return;
  const int32_t outWidth = static_cast<int32_t>(width) * scale;
  if (outWidth <= 0 || outWidth > 288) {
    for (uint16_t row = 0; row < height; ++row) {
      for (uint16_t col = 0; col < width; ++col) {
        const uint16_t px = pixels[static_cast<size_t>(row) * width + col];
        display.fillRect(x + col * scale, y + row * scale, scale, scale, px);
      }
    }
    return;
  }
  // Push one scaled source row at a time to keep bus transactions large.
  uint16_t line[288];
  const bool previousSwap = display.getSwapBytes();
  display.setSwapBytes(true);
  for (uint16_t row = 0; row < height; ++row) {
    for (uint16_t col = 0; col < width; ++col) {
      const uint16_t px = pixels[static_cast<size_t>(row) * width + col];
      for (uint8_t dx = 0; dx < scale; ++dx) {
        line[static_cast<size_t>(col) * scale + dx] = px;
      }
    }
    for (uint8_t dy = 0; dy < scale; ++dy) {
      display.pushImage(x, y + row * scale + dy, outWidth, 1, line);
    }
  }
  display.setSwapBytes(previousSwap);
}

void HeliosDisplay::drawHeader(const char* title, uint16_t accent) {
  display.fillRect(0, 0, helios_hw::kScreenWidth, 42, C_BLACK);
  display.setTextDatum(lgfx::top_left);
  display.setTextColor(C_GREEN, C_BLACK);
  display.drawString("HELIOS_HUNTER", 10, 4, 2);
  display.setTextColor(C_MUTED, C_BLACK);
  display.drawString("YYSLUPING BIG SCREEN EDITION", 10, 24, 1);
  display.setTextDatum(lgfx::top_right);
  display.setTextColor(accent, C_BLACK);
  display.drawString(title, 470, 10, 2);
  display.setTextDatum(lgfx::top_left);
  display.drawFastHLine(0, 40, helios_hw::kScreenWidth, C_GREEN);
  display.drawFastHLine(0, 41, helios_hw::kScreenWidth, C_PANEL_LIGHT);
}

void HeliosDisplay::drawFooter() {
  display.fillRect(0, 296, helios_hw::kScreenWidth, 24, C_BLACK);
  display.drawFastHLine(0, 295, helios_hw::kScreenWidth, C_PANEL_LIGHT);
  display.setTextDatum(lgfx::top_left);
  display.setTextColor(C_MUTED, C_BLACK);
  display.drawString("GPIO0 TOP: NEXT   GPIO14 BOTTOM: BACK", 10, 304, 1);
  for (uint8_t i = 0; i < kScreenCount; ++i) {
    display.fillCircle(398 + i * 14, 308, i == page_ ? 3 : 2,
                       i == page_ ? C_GREEN : C_PANEL_LIGHT);
  }
  display.setTextDatum(lgfx::top_left);
}

String HeliosDisplay::rateText(float kh) const {
  return String(kh, 0) + " kH/s";
}

String HeliosDisplay::balanceText(const HeliosCoinProfile& profile) const {
  auto snapshot = balances_->get(profile.id);
  if (!snapshot.available) return snapshot.status;
  if (profile.id == HeliosCoin::CHTA) return String(snapshot.balance, 8);
  if (snapshot.balance >= 1000000.0) return String(snapshot.balance / 1000000.0, 2) + "M";
  return String(snapshot.balance, snapshot.balance >= 1000.0 ? 2 : 8);
}

String HeliosDisplay::fiatText(double value) const {
  if (value >= 1000000.0) return String(value / 1000000.0, 2) + "M";
  if (value >= 1000.0) return String(value / 1000.0, 2) + "K";
  if (value >= 1.0) return String(value, 2);
  if (value >= 0.01) return String(value, 4);
  if (value > 0.0) return String(value, 6);
  return "0.00";
}

String HeliosDisplay::uptimeText(uint32_t seconds) const {
  const uint32_t days = seconds / 86400U;
  seconds %= 86400U;
  const uint32_t hours = seconds / 3600U;
  seconds %= 3600U;
  const uint32_t minutes = seconds / 60U;
  const uint32_t secs = seconds % 60U;
  char buffer[24];
  if (days > 0) {
    snprintf(buffer, sizeof(buffer), "%lud %02lu:%02lu", (unsigned long)days,
             (unsigned long)hours, (unsigned long)minutes);
  } else {
    snprintf(buffer, sizeof(buffer), "%02lu:%02lu:%02lu", (unsigned long)hours,
             (unsigned long)minutes, (unsigned long)secs);
  }
  return String(buffer);
}

String HeliosDisplay::totalHashesText(uint64_t value) const {
  char buffer[24];
  snprintf(buffer, sizeof(buffer), "%llu", (unsigned long long)value);
  return String(buffer);
}

String HeliosDisplay::amountText(double value) const {
  String text = String(value, 8);
  while (text.endsWith("0")) text.remove(text.length() - 1);
  if (text.endsWith(".")) text.remove(text.length() - 1);
  if (text.isEmpty()) text = "0";
  return text;
}

const char* HeliosDisplay::currencySymbol() const {
  uint8_t currency = settings_ ? settings_->data().fiatCurrency : 0;
  if (currency > 3) currency = 0;
  return kCurrencySymbols[currency];
}

bool HeliosDisplay::setupApRunning() const {
  if (WiFi.status() == WL_CONNECTED) return false;
  const wifi_mode_t mode = WiFi.getMode();
  const IPAddress ip = WiFi.softAPIP();
  return (mode == WIFI_MODE_AP || mode == WIFI_MODE_APSTA) &&
         (ip[0] != 0 || ip[1] != 0 || ip[2] != 0 || ip[3] != 0) &&
         WiFi.softAPSSID() == "HELIOS_HUNTER_SETUP";
}

String HeliosDisplay::setupApLabel() const {
  return setupApRunning() ? "SETUP AP" : "WIFI RETRY";
}

// ---------------------------------------------------------------------------
// Screens
// ---------------------------------------------------------------------------

void HeliosDisplay::draw(bool force) {
  if (!settings_ || screenSleeping_) return;
  if (!force && millis() - lastDrawAt_ < STATS_REFRESH_MS - 100) return;
  HeliosDisplayWorkGuard displayWork;
  lastDrawAt_ = millis();
  HeliosMiningStats stats = heliosMinerGetStats();
  switch (page_) {
    case kDashboard: drawDashboard(force, stats); break;
    case kWallets: drawWallets(force); break;
    case kStatistics: drawStatistics(force, stats); break;
    case kBlocks: drawBlocks(force, stats); break;
    case kNetwork: drawNetwork(force, stats); break;
    case kSettings: drawSettings(force); break;
    default:
      page_ = kDashboard;
      drawDashboard(force, stats);
      break;
  }
}

void HeliosDisplay::drawDashboard(bool full, const HeliosMiningStats& stats) {
  const HeliosSettingsData& cfg = settings_->data();
  if (full) {
    display.fillScreen(C_BLACK);
    drawHeader("DASHBOARD", C_GREEN);
    card(8, 44, 292, 96, C_GREEN);
    label(18, 50, "MINING HASHRATE", C_MUTED, C_PANEL);
    card(308, 44, 164, 96, C_PANEL_LIGHT);
    label(318, 50, "BEST DIFFICULTY", C_MUTED, C_PANEL);
    label(318, 98, "POOL DIFFICULTY", C_MUTED, C_PANEL);
    card(8, 148, 149, 64, C_PANEL_LIGHT);
    label(16, 154, "SHARES A / R", C_MUTED, C_PANEL);
    card(165, 148, 149, 64, C_PANEL_LIGHT);
    label(173, 154, "BLOCKS", C_MUTED, C_PANEL);
    card(322, 148, 149, 64, C_PANEL_LIGHT);
    label(330, 154, "UPTIME", C_MUTED, C_PANEL);
    card(8, 220, 232, 70, C_PANEL_LIGHT);
    label(16, 226, "ACTIVE POOL", C_MUTED, C_PANEL);
    card(248, 220, 110, 70, C_PANEL_LIGHT);
    label(254, 226, "WI-FI", C_MUTED, C_PANEL);
    card(366, 220, 106, 70, C_PANEL_LIGHT);
    label(372, 226, "WALLET VALUE", C_MUTED, C_PANEL);
    drawFooter();
  }

  // Mining card.
  drawValue(14, 66, 278, 34, rateText(stats.hashrateKh), C_WHITE, C_PANEL, 4,
            false);
  const String status = stats.status.isEmpty() ? String("WAITING") : stats.status;
  drawValue(202, 48, 90, 18, status, statusColor(status), C_PANEL, 2, true);
  const String engine = stats.hardwareSha ? String("ENGINE: HARDWARE SHA")
                                          : String("ENGINE: SOFTWARE SHA (ESP32-S3)");
  drawValue(18, 114, 272, 16, engine, C_MUTED, C_PANEL, 1, false);

  // Best and pool difficulty.
  drawValue(314, 70, 152, 22, String(stats.bestDifficulty, 4), C_WHITE, C_PANEL,
            2, false);
  drawValue(314, 114, 152, 14, String(stats.poolDifficulty, 2), C_AMBER, C_PANEL,
            1, false);

  // Shares, blocks, uptime.
  drawValue(14, 176, 136, 20,
            String(stats.acceptedShares) + " / " + String(stats.rejectedShares),
            C_WHITE, C_PANEL, 2, false);
  drawValue(171, 176, 136, 20, String(stats.blocksFound), C_AMBER, C_PANEL, 2,
            false);
  drawValue(328, 176, 136, 20, uptimeText(stats.uptimeSeconds), C_WHITE, C_PANEL,
            2, false);

  // Active pool and matched coin.
  const String host = stats.poolHost.isEmpty() ? cfg.miningPoolHost : stats.poolHost;
  const uint16_t port = stats.poolPort ? stats.poolPort : cfg.miningPoolPort;
  const String endpoint = host + ":" + String(port);
  drawValue(14, 244, 220, 20, endpoint, C_GREEN, C_PANEL, 2, false);
  String poolSub = "CUSTOM POOL / SHA-256d";
  for (size_t i = 0; i < HELIOS_COIN_COUNT; ++i) {
    const HeliosCoinProfile& p = heliosCoinProfileAt(i);
    if (p.poolHost[0] != '\0' && host == p.poolHost) {
      poolSub = String(p.symbol) + " POOL / SHA-256d";
      break;
    }
  }
  if (stats.usingBackupPool) poolSub += " / BACKUP";
  drawValue(14, 266, 220, 14, poolSub, C_MUTED, C_PANEL, 1, false);

  // Wi-Fi card.
  const bool wifiConnected = WiFi.status() == WL_CONNECTED;
  String wifiText;
  uint16_t wifiColor = C_DANGER;
  if (wifiConnected) {
    const int32_t rssi = WiFi.RSSI();
    wifiText = String(rssi) + " dBm";
    wifiColor = rssi > -70 ? C_SUCCESS : C_AMBER;
  } else {
    wifiText = setupApLabel();
  }
  drawValue(254, 244, 98, 20, wifiText, wifiColor, C_PANEL, 2, false);
  drawValue(254, 266, 98, 14,
            wifiConnected ? WiFi.localIP().toString() : String("NO LINK"),
            C_MUTED, C_PANEL, 1, false);

  // Wallet total.
  bool totalAvailable = false;
  double total = balances_->fiatTotal(cfg.fiatCurrency, totalAvailable);
  const String totalText =
      totalAvailable ? String(currencySymbol()) + fiatText(total) : String("--");
  drawValue(372, 244, 94, 20, totalText, C_YELLOW, C_PANEL, 2, false);
  drawValue(372, 266, 94, 14, "ALL COINS TRACKED", C_MUTED, C_PANEL, 1, false);
}

void HeliosDisplay::drawWallets(bool full) {
  if (full) {
    display.fillScreen(C_BLACK);
    drawHeader("WALLETS", C_GREEN);
    drawFooter();
  }
  const uint8_t currency = settings_->data().fiatCurrency;
  for (size_t i = 0; i < HELIOS_COIN_COUNT; ++i) {
    const HeliosCoinProfile& profile = heliosDisplayCoinProfileAt(i);
    const int16_t y = static_cast<int16_t>(46 + i * 27);
    display.fillRoundRect(8, y, 464, 24, 4, C_PANEL);
    display.fillRect(10, y + 3, 4, 18, profile.color);
    display.setTextDatum(lgfx::top_left);
    display.setTextColor(profile.color, C_PANEL);
    display.drawString(profile.symbol, 20, y + 4, 2);
    display.setTextColor(C_MUTED, C_PANEL);
    display.drawString(fitText(profile.name, 1, 84), 64, y + 8, 1);

    const HeliosBalanceSnapshot snapshot = balances_->get(profile.id);
    String balance = balanceText(profile);
    if (snapshot.available) balance += String(" ") + profile.symbol;
    drawValue(152, y + 2, 188, 20, balance, C_WHITE, C_PANEL, 2, true);

    double price = snapshot.priceUsd;
    if (currency == 1) price = snapshot.priceCad;
    else if (currency == 2) price = snapshot.priceGbp;
    else if (currency == 3) price = snapshot.priceEur;
    const String fiat = snapshot.available && snapshot.pricesAvailable
                            ? String(currencySymbol()) + fiatText(snapshot.balance * price)
                            : String("--");
    drawValue(342, y + 2, 126, 20, fiat, C_YELLOW, C_PANEL, 2, true);
  }
}

void HeliosDisplay::drawStatistics(bool full, const HeliosMiningStats& stats) {
  if (full) {
    display.fillScreen(C_BLACK);
    drawHeader("STATISTICS", C_GREEN);
    drawFooter();
  }
  auto stat = [&](uint8_t index, const char* title, const String& value,
                  uint16_t color) {
    const int16_t x = (index % 2 == 0) ? 8 : 244;
    const int16_t y = static_cast<int16_t>(46 + (index / 2) * 50);
    if (full) {
      card(x, y, 228, 44, C_PANEL_LIGHT);
      label(x + 8, y + 6, title, C_MUTED, C_PANEL);
    }
    drawValue(x + 8, y + 22, 212, 20, value, color, C_PANEL, 2, false);
  };

  stat(0, "HASHRATE", rateText(stats.hashrateKh), C_WHITE);
  stat(1, "SESSION PEAK", String(stats.peakHashrateKh, 1) + " kH/s", C_WHITE);
  stat(2, "SESSION AVERAGE", String(stats.averageHashrateKh, 1) + " kH/s", C_WHITE);
  stat(3, "TOTAL HASHES", totalHashesText(stats.totalHashes), C_WHITE);
  stat(4, "ACCEPTED SHARES", String(stats.acceptedShares), C_SUCCESS);
  stat(5, "REJECTED SHARES", String(stats.rejectedShares),
       stats.rejectedShares ? C_DANGER : C_WHITE);
  stat(6, "PENDING SHARES", String(stats.pendingShares), C_AMBER);
  stat(7, "BLOCK CANDIDATES", String(stats.blocksFound), C_AMBER);
  stat(8, "POOL RECONNECTS", String(stats.poolReconnects), C_WHITE);
  stat(9, "HASH ENGINE",
       stats.hardwareSha ? String("HARDWARE SHA") : String("SOFTWARE SHA"),
       stats.hardwareSha ? C_SUCCESS : C_CYAN);
}

void HeliosDisplay::drawBlocks(bool full, const HeliosMiningStats& stats) {
  if (full) {
    display.fillScreen(C_BLACK);
    drawHeader("BLOCK ALERTS", C_AMBER);
    card(8, 46, 464, 52, C_AMBER);
    label(16, 52, "MINER BLOCK CANDIDATES (SHARE MET NETWORK TARGET)",
          C_MUTED, C_PANEL);
    label(16, 104,
          "Wallet reward increases can be mined rewards or incoming transfers.",
          C_MUTED, C_BLACK);
    drawFooter();
  }
  drawValue(16, 70, 448, 20,
            "CANDIDATES: " + String(stats.blocksFound) +
                "    WALLET ALERTS: " + String(alertCount_),
            C_AMBER, C_PANEL, 2, false);

  const int16_t firstRow = 120;
  const int16_t rowStep = 24;
  const uint8_t visible = alertCount_ < 7 ? alertCount_ : 7;
  if (visible == 0) {
    display.setTextDatum(lgfx::top_left);
    display.setTextColor(C_MUTED, C_BLACK);
    display.drawString("NO WALLET REWARD ALERTS YET", 110, 160, 2);
    return;
  }
  for (uint8_t i = 0; i < visible; ++i) {
    const AlertRecord& a = alerts_[i];
    const HeliosCoinProfile& profile = heliosCoinProfile(a.coin);
    const int16_t y = firstRow + i * rowStep;
    display.fillRoundRect(8, y, 464, 22, 4, C_PANEL);
    display.fillRect(10, y + 3, 4, 16, profile.color);
    display.setTextDatum(lgfx::top_left);
    display.setTextColor(profile.color, C_PANEL);
    display.drawString(profile.symbol, 20, y + 4, 2);
    display.setTextColor(C_WHITE, C_PANEL);
    drawValue(66, y + 3, 280, 18,
              "+" + amountText(a.amount) + " " + profile.symbol, C_WHITE, C_PANEL,
              2, false);
    drawValue(352, y + 3, 112, 18, "T+" + uptimeText(a.uptimeSeconds), C_MUTED,
              C_PANEL, 1, true);
  }
}

void HeliosDisplay::drawNetwork(bool full, const HeliosMiningStats& stats) {
  const HeliosSettingsData& cfg = settings_->data();
  if (full) {
    display.fillScreen(C_BLACK);
    drawHeader("NETWORK & POOL", C_GREEN);
    card(8, 46, 228, 112, C_PANEL_LIGHT);
    label(16, 50, "WI-FI", C_MUTED, C_PANEL);
    label(16, 64, "SSID", C_MUTED, C_PANEL);
    label(16, 86, "IP", C_MUTED, C_PANEL);
    label(16, 108, "SIGNAL", C_MUTED, C_PANEL);
    label(16, 130, "STATUS", C_MUTED, C_PANEL);
    card(244, 46, 228, 112, C_PANEL_LIGHT);
    label(252, 50, "MINING POOL", C_MUTED, C_PANEL);
    label(252, 64, "POOL", C_MUTED, C_PANEL);
    label(252, 86, "ACTIVE", C_MUTED, C_PANEL);
    label(252, 108, "STATE", C_MUTED, C_PANEL);
    label(252, 130, "DIFFICULTY", C_MUTED, C_PANEL);
    card(8, 164, 464, 56, C_PANEL_LIGHT);
    label(16, 168, "NETWORK & SESSION", C_MUTED, C_PANEL);
    card(8, 226, 464, 64, C_PANEL_LIGHT);
    label(16, 230, "HARDWARE", C_MUTED, C_PANEL);
    drawFooter();
  }

  const bool wifiConnected = WiFi.status() == WL_CONNECTED;
  const String wiFiState = wifiConnected ? String("CONNECTED") : setupApLabel();
  const String ssid = wifiConnected ? WiFi.SSID() : String("NOT CONNECTED");
  const String ipText = wifiConnected ? WiFi.localIP().toString()
                                      : (setupApRunning() ? String("192.168.4.1")
                                                          : String("--"));
  const String signal = wifiConnected ? String(WiFi.RSSI()) + " dBm" : String("--");
  drawValue(70, 62, 158, 20, ssid, C_WHITE, C_PANEL, 2, false);
  drawValue(70, 84, 158, 20, ipText, C_GREEN, C_PANEL, 2, false);
  drawValue(70, 106, 158, 20, signal,
            wifiConnected && WiFi.RSSI() > -70 ? C_SUCCESS : C_AMBER, C_PANEL, 2,
            false);
  drawValue(70, 128, 158, 20, wiFiState, wifiConnected ? C_SUCCESS : C_AMBER,
            C_PANEL, 2, false);

  const String host = stats.poolHost.isEmpty() ? cfg.miningPoolHost : stats.poolHost;
  const uint16_t port = stats.poolPort ? stats.poolPort : cfg.miningPoolPort;
  const String status = stats.status.isEmpty() ? String("WAITING") : stats.status;
  drawValue(306, 62, 158, 20, host + ":" + String(port), C_GREEN, C_PANEL, 2,
            false);
  drawValue(306, 84, 158, 20,
            stats.usingBackupPool ? String("BACKUP") : String("PRIMARY"),
            stats.usingBackupPool ? C_AMBER : C_WHITE, C_PANEL, 2, false);
  drawValue(306, 106, 158, 20, status, statusColor(status), C_PANEL, 2, false);
  drawValue(306, 128, 158, 20, String(stats.poolDifficulty, 2), C_AMBER, C_PANEL,
            2, false);

  drawValue(16, 186, 330, 20, "WEB UI: " + ipText, C_GREEN, C_PANEL, 2, false);
  drawValue(350, 186, 114, 20, "RECONN " + String(stats.poolReconnects), C_AMBER,
            C_PANEL, 2, true);
  String failover = "FAILOVER: OFF";
  if (cfg.failoverEnabled) {
    failover = cfg.backupPoolHost.isEmpty()
                   ? String("FAILOVER: ON (NO BACKUP POOL)")
                   : "FAILOVER: ON / " + cfg.backupPoolHost + ":" +
                         String(cfg.backupPoolPort);
  }
  drawValue(16, 204, 448, 14, failover, C_MUTED, C_PANEL, 1, false);

  drawValue(16, 248, 448, 20,
            "ESP32-S3  8 MB PSRAM  32 MB FLASH", C_WHITE, C_PANEL, 2, false);
  drawValue(16, 270, 448, 14,
            "480x320 ST7789-COMPATIBLE / 2 BUTTONS / NO TOUCH / NO AUDIO",
            C_MUTED, C_PANEL, 1, false);
}

void HeliosDisplay::drawSettings(bool full) {
  const HeliosSettingsData& cfg = settings_->data();
  const HunterDisplayOptions& options = cfg.displayOptions;
  if (full) {
    display.fillScreen(C_BLACK);
    drawHeader("SETTINGS", C_GREEN);
    card(8, 46, 228, 112, C_PANEL_LIGHT);
    label(16, 50, "DISPLAY", C_MUTED, C_PANEL);
    label(16, 66, "BACKLIGHT", C_MUTED, C_PANEL);
    label(16, 88, "BRIGHTNESS", C_MUTED, C_PANEL);
    label(16, 110, "SCREEN SLEEP", C_MUTED, C_PANEL);
    label(16, 132, "NIGHT MODE", C_MUTED, C_PANEL);
    card(244, 46, 228, 112, C_PANEL_LIGHT);
    label(252, 50, "CONTROLS & OPTIONS", C_MUTED, C_PANEL);
    label(252, 66, "AUTO-CYCLE", C_MUTED, C_PANEL);
    label(252, 88, "AUTO-CLEAR", C_MUTED, C_PANEL);
    label(252, 110, "ORIENTATION", C_MUTED, C_PANEL);
    label(252, 132, "AUDIO / LED", C_MUTED, C_PANEL);
    card(8, 164, 464, 56, C_PANEL_LIGHT);
    label(16, 168, "WEB CONFIGURATION", C_MUTED, C_PANEL);
    card(8, 226, 464, 64, C_PANEL_LIGHT);
    label(16, 230, "FIRMWARE", C_MUTED, C_PANEL);
    drawFooter();
  }

  drawValue(108, 64, 120, 20, "ON / OFF", C_WHITE, C_PANEL, 2, false);
  drawValue(108, 86, 120, 20, String(cfg.brightness), C_WHITE, C_PANEL, 2, false);
  String sleep;
  if (cfg.screenSleepSeconds == 0) sleep = "NEVER";
  else if (cfg.screenSleepSeconds < 60) sleep = String(cfg.screenSleepSeconds) + " S";
  else sleep = String(cfg.screenSleepSeconds / 60) + " MIN";
  drawValue(108, 108, 120, 20, sleep, C_WHITE, C_PANEL, 2, false);
  String night = "OFF";
  if (options.nightEnabled) {
    night = hunterTimeText(options.nightStart) + "-" + hunterTimeText(options.nightEnd);
  }
  drawValue(108, 130, 120, 20, night, options.nightEnabled ? C_AMBER : C_MUTED,
            C_PANEL, 2, false);

  drawValue(340, 64, 124, 20,
            cfg.autoCycleEnabled ? String(cfg.autoCycleSeconds) + " S" : String("OFF"),
            cfg.autoCycleEnabled ? C_GREEN : C_MUTED, C_PANEL, 2, false);
  drawValue(340, 86, 124, 20, options.autoClear ? String("30 S") : String("OFF"),
            options.autoClear ? C_GREEN : C_MUTED, C_PANEL, 2, false);
  drawValue(340, 108, 124, 20,
            cfg.flipped ? String("180 DEG") : String("NORMAL"), C_WHITE, C_PANEL, 2,
            false);
  drawValue(340, 130, 124, 20, "UNAVAILABLE", C_MUTED, C_PANEL, 2, false);

  const String ip = WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString()
                                                    : String("192.168.4.1");
  drawValue(16, 186, 448, 20, "OPEN http://" + ip + " IN A BROWSER", C_GREEN,
            C_PANEL, 2, false);

  drawValue(16, 248, 448, 20, "HELIOS_HUNTER - YYSLUPING BIG SCREEN EDITION",
            C_WHITE, C_PANEL, 2, false);
  drawValue(16, 270, 448, 14,
            "DEVELOPED BY XTVDDICT LABS / BASED ON V1.0.13 / HARDWARE SHA MINING",
            C_MUTED, C_PANEL, 1, false);
}

// ---------------------------------------------------------------------------
// Balance reward alerts and popup
// ---------------------------------------------------------------------------

void HeliosDisplay::addAlert(const HeliosCoin coin, double amount,
                             uint32_t sequence) {
  const uint8_t keep = alertCount_ < kMaxAlerts ? alertCount_ : kMaxAlerts - 1;
  for (uint8_t i = keep; i > 0; --i) alerts_[i] = alerts_[i - 1];
  AlertRecord record;
  record.coin = coin;
  record.amount = amount;
  record.sequence = sequence;
  record.uptimeSeconds = millis() / 1000U;
  alerts_[0] = record;
  if (alertCount_ < kMaxAlerts) ++alertCount_;
}

void HeliosDisplay::checkBalanceIncreases() {
  if (blockPopupActive_ || !balances_) return;
  for (size_t i = 0; i < HELIOS_COIN_COUNT; ++i) {
    const HeliosCoin coin = static_cast<HeliosCoin>(i);
    const HeliosBalanceSnapshot snapshot = balances_->get(coin);
    if (snapshot.increaseSequence == 0 ||
        snapshot.increaseSequence == seenIncreaseSequence_[i]) {
      continue;
    }
    seenIncreaseSequence_[i] = snapshot.increaseSequence;
    blockPopupCoin_ = coin;
    blockPopupAmount_ = snapshot.increaseAmount;
    blockPopupSequence_ = snapshot.increaseSequence;
    testPopupActive_ = false;
    blockPopupActive_ = true;
    addAlert(coin, snapshot.increaseAmount, snapshot.increaseSequence);
    displayPolicy_.blockFound(millis());
    manualSleep_ = false;
    screenSleeping_ = false;
    setBacklight(true);
    popupAnimStep_ = 0;
    popupAnimAt_ = millis();
    drawBlockPopup();
    // No audio hardware on this board. The visual alert is unchanged.
    return;
  }
}

bool HeliosDisplay::showTestAlert(uint8_t volume) {
  // No audio hardware on this board: the test still shows the visual alert so
  // the BLOCK FOUND screen can be previewed from the web UI.
  if (blockPopupActive_ || heliosAudioPlaying()) return false;
  (void)heliosAudioPlay(volume);
  testPopupActive_ = true;
  blockPopupActive_ = true;
  blockPopupSequence_ = 0;
  displayPolicy_.blockFound(millis());
  manualSleep_ = false;
  screenSleeping_ = false;
  setBacklight(true);
  popupAnimStep_ = 0;
  popupAnimAt_ = millis();
  drawBlockPopup();
  return true;
}

void HeliosDisplay::drawBlockPopup() {
  HeliosDisplayWorkGuard displayWork;
  const HeliosCoinProfile& profile = heliosCoinProfile(blockPopupCoin_);
  const uint16_t accent = profile.color;
  display.fillScreen(C_BLACK);
  display.drawRect(0, 0, helios_hw::kScreenWidth, helios_hw::kScreenHeight, accent);
  display.drawRect(1, 1, helios_hw::kScreenWidth - 2, helios_hw::kScreenHeight - 2,
                   accent);
  display.drawRect(2, 2, helios_hw::kScreenWidth - 4, helios_hw::kScreenHeight - 4,
                   C_PANEL_LIGHT);

  display.setTextDatum(lgfx::top_left);
  display.setTextColor(C_GREEN, C_BLACK);
  display.drawString("HELIOS_HUNTER", 24, 12, 2);
  display.setTextColor(C_MUTED, C_BLACK);
  display.drawString("YYSLUPING BIG SCREEN EDITION", 24, 32, 1);

  RgbAsset logo = coinLogo(blockPopupCoin_);
  if (logo.data) drawScaledAsset(28, 96, 2, logo.data, 72, 72);

  display.setTextDatum(lgfx::top_left);
  display.setTextColor(C_WHITE, C_BLACK);
  display.drawString(testPopupActive_ ? "TEST ALERT" : "BLOCK FOUND", 188, 62, 4);
  display.setTextColor(accent, C_BLACK);
  display.drawString(String(profile.name) + " (" + profile.symbol + ")", 190, 98, 2);

  String reward;
  if (testPopupActive_) {
    reward = "Block Found Audio Test";
  } else {
    reward = "+" + amountText(blockPopupAmount_) + " " + profile.symbol;
  }
  display.setTextColor(C_WHITE, C_BLACK);
  display.drawString(fitText(reward, 4, 278), 190, 126, 4);

  if (!testPopupActive_) {
    const HeliosBalanceSnapshot snapshot = balances_->get(blockPopupCoin_);
    const uint8_t currency = settings_->data().fiatCurrency;
    double price = snapshot.priceUsd;
    if (currency == 1) price = snapshot.priceCad;
    else if (currency == 2) price = snapshot.priceGbp;
    else if (currency == 3) price = snapshot.priceEur;
    const String fiat = snapshot.pricesAvailable
                            ? String(currencySymbol()) + fiatText(blockPopupAmount_ * price)
                            : String("--");
    display.setTextColor(C_YELLOW, C_BLACK);
    display.drawString("EST. VALUE " + fiat, 190, 160, 2);
    display.setTextDatum(lgfx::top_left);
    display.setTextColor(C_AMBER, C_BLACK);
    display.drawString("WALLET BALANCE INCREASE DETECTED", 190, 188, 1);
    display.setTextColor(C_MUTED, C_BLACK);
    display.drawString("MAY BE A MINED REWARD OR AN INCOMING TRANSFER", 190, 202, 1);
  } else {
    display.setTextColor(C_MUTED, C_BLACK);
    display.drawString("NO SPEAKER ON THIS BOARD", 190, 188, 1);
  }

  display.setTextDatum(lgfx::top_left);
  display.setTextColor(C_GREEN, C_BLACK);
  display.drawString("PRESS EITHER BUTTON TO DISMISS", 188, 244, 2);
  display.setTextColor(C_MUTED, C_BLACK);
  display.drawString(settings_->data().displayOptions.autoClear
                         ? "AUTO-CLEAR AFTER 30 SECONDS"
                         : "STAYS ON SCREEN UNTIL DISMISSED",
                     188, 270, 1);
  display.setTextDatum(lgfx::top_left);
}

void HeliosDisplay::animateBlockPopup() {
  if (!blockPopupActive_) return;
  const uint16_t accent = heliosCoinProfile(blockPopupCoin_).color;
  const uint16_t colour = (popupAnimStep_ & 1U) ? accent : C_GREEN;
  ++popupAnimStep_;
  display.drawRect(0, 0, helios_hw::kScreenWidth, helios_hw::kScreenHeight, colour);
  display.drawRect(1, 1, helios_hw::kScreenWidth - 2, helios_hw::kScreenHeight - 2,
                   colour);
  // Reset the top edge, then draw one light sweep along it.
  display.fillRect(0, 0, helios_hw::kScreenWidth, 3, colour);
  const int16_t sweepX = (popupAnimStep_ * 40) % helios_hw::kScreenWidth;
  display.fillRect(sweepX, 0, 24, 3, C_WHITE);
}

void HeliosDisplay::clearBlockPopup() {
  if (balances_ && blockPopupSequence_ != 0) {
    balances_->acknowledgeIncrease(blockPopupCoin_, blockPopupSequence_);
  }
  blockPopupActive_ = false;
  testPopupActive_ = false;
  displayPolicy_.blockCleared();
  blockPopupSequence_ = 0;
  draw(true);
}
