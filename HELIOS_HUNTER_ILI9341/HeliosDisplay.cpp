#include "HeliosAudio.h"
#include "HeliosDisplay.h"
#include "HeliosPanel.h"
#include "HeliosNetworkMemory.h"

#include <WiFi.h>

#include "HeliosAssets.h"

namespace {

constexpr uint16_t BLACK = 0x0000;
constexpr uint16_t PANEL = 0x1082;
constexpr uint16_t PANEL_LIGHT = 0x18E3;
constexpr uint16_t WHITE = 0xFFFF;
constexpr uint16_t MUTED = 0xAD55;
constexpr uint16_t HELIOS_GREEN = 0x47E9;
constexpr uint16_t HELIOS_AMBER = 0xFCC0;
constexpr uint16_t HELIOS_YELLOW = 0xFFE0;
constexpr uint16_t SUCCESS = 0x4E89;
constexpr uint16_t DANGER = 0xF2A6;
constexpr uint32_t STATS_REFRESH_MS = 2000;
constexpr uint32_t TOUCH_POLL_MS = 25;
constexpr uint32_t BALANCE_ALERT_POLL_MS = 500;
constexpr int32_t SWIPE_DISTANCE = 45;
constexpr uint8_t LED_RED_PIN = 4;
constexpr uint8_t LED_GREEN_PIN = 16;
constexpr uint8_t LED_BLUE_PIN = 17;

class HeliosLgfx : public lgfx::LGFX_Device {
 public:
  HeliosLgfx() {
    {
      auto cfg = bus_.config();
      cfg.spi_host = HSPI_HOST;
      cfg.spi_mode = 0;
#if defined(HELIOS_PANEL_ST7789)
      cfg.freq_write = 40000000;
#else
      cfg.freq_write = 27000000;
#endif
      cfg.freq_read = 16000000;
      cfg.spi_3wire = false;
      cfg.use_lock = true;
      cfg.dma_channel = 1;
      cfg.pin_sclk = 14;
      cfg.pin_mosi = 13;
      cfg.pin_miso = 12;
      cfg.pin_dc = 2;
      bus_.config(cfg);
      panel_.setBus(&bus_);
    }
    {
      auto cfg = panel_.config();
      cfg.pin_cs = 15;
      cfg.pin_rst = 12;   // CYD 2USB wires panel reset to GPIO12
      cfg.pin_busy = -1;
      cfg.memory_width = 240;
      cfg.memory_height = 320;
      // Declare the panel in the orientation it is physically mounted.
      cfg.panel_width = 320;
      cfg.panel_height = 240;
      cfg.offset_x = 0;
      // Rotations 4..6 make Panel_LCD::setRotation() compute
      // _rowstart = memory_height - (panel_height + offset_y) = 320 - 240 = 80,
      // which shifts the image down and crops the bottom. Cancel it here.
      cfg.offset_y = 80;
      cfg.offset_rotation = 0;
      cfg.dummy_read_pixel = 8;
      cfg.dummy_read_bits = 1;
      cfg.readable = true;
      cfg.invert = false;
      cfg.rgb_order = true;   // this glass is BGR
      cfg.dlen_16bit = false;
      cfg.bus_shared = false;
      panel_.config(cfg);
    }
    {
      auto cfg = light_.config();
      cfg.pin_bl = 21;
      cfg.invert = false;
      cfg.freq = 44100;
      cfg.pwm_channel = 7;
      light_.config(cfg);
      panel_.setLight(&light_);
    }
    {
      auto cfg = touch_.config();
      cfg.x_min = 300;
      cfg.x_max = 3900;
      cfg.y_min = 3700;
      cfg.y_max = 200;
      cfg.pin_int = 36;   // touch IRQ on this board
      cfg.bus_shared = false;
      // XPT2046 X/Y are crossed vs. the panel. Odd offset_rotation swaps the
      // axes in Panel_Device::convertRawXY(); bit 1 flips X. With display
      // rotation 4 this yields r = 3, the same frame LovyanGFX uses for
      // _detector_Sunton_ESP32_2432S028_t.
      cfg.offset_rotation = 7;
      cfg.spi_host = -1;
      cfg.freq = 1000000;
      cfg.pin_sclk = 25;
      cfg.pin_mosi = 32;
      cfg.pin_miso = 39;
      cfg.pin_cs = 33;
      touch_.config(cfg);
      panel_.setTouch(&touch_);
    }
    setPanel(&panel_);
  }

 private:
#if defined(HELIOS_PANEL_ST7789)
  lgfx::Panel_ST7789 panel_;
#else
  lgfx::Panel_ILI9341 panel_;
#endif
  lgfx::Bus_SPI bus_;
  lgfx::Light_PWM light_;
  lgfx::Touch_XPT2046 touch_;
};

HeliosLgfx display;

void drawLabel(int16_t x, int16_t y, const char* label,
               uint16_t background = PANEL) {
  display.setTextDatum(lgfx::top_left);
  display.setTextSize(1);
  display.setTextColor(MUTED, background);
  display.drawString(label, x, y, 2);
}

void drawValue(int16_t x, int16_t y, int16_t width, const String& value,
               uint16_t color = WHITE, uint16_t background = PANEL) {
  display.fillRect(x, y, width, 18, background);
  display.setTextDatum(lgfx::top_left);
  display.setTextSize(1);
  display.setTextColor(color, background);
  display.drawString(value, x, y, 2);
}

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

void drawNativePixels(int16_t x, int16_t y, uint16_t width, uint16_t height,
                      const uint16_t* pixels) {
  const bool previousSwap = display.getSwapBytes();
  display.setSwapBytes(true);
  for (uint16_t row = 0; row < height; ++row) {
    display.pushImage(x, y + row, width, 1,
                      pixels + static_cast<size_t>(row) * width);
    if ((row & 7U) == 7U) vTaskDelay(1);
  }
  display.setSwapBytes(previousSwap);
}

void drawBorder(uint16_t accent) {
  display.drawRect(0, 0, 320, 240, accent);
  display.drawRect(1, 1, 318, 238, accent);
  display.drawRect(2, 2, 316, 236, PANEL_LIGHT);
}

}  // namespace

void HeliosDisplay::begin(HeliosSettings* settings, HeliosBalances* balances) {
  settings_ = settings;
  balances_ = balances;
  display.init();
  display.setColorDepth(16);
  // 4 = landscape mirrored (0..3 normal, 4..7 mirrored); 6 = its flipped counterpart.
  display.setRotation(settings_->data().flipped ? 6 : 4);
  display.setBrightness(settings_->data().brightness);
  appliedFlipped_ = settings_->data().flipped;
  appliedBrightness_ = settings_->data().brightness;
  appliedRearLedEnabled_ = settings_->data().rearLedEnabled;
  appliedSleepSeconds_ = settings_->data().screenSleepSeconds;
  lastInteractionAt_ = millis();
  displayPolicy_.begin(millis());
  pinMode(LED_RED_PIN, OUTPUT);
  pinMode(LED_GREEN_PIN, OUTPUT);
  pinMode(LED_BLUE_PIN, OUTPUT);
  digitalWrite(LED_RED_PIN, HIGH);
  digitalWrite(LED_GREEN_PIN, HIGH);
  digitalWrite(LED_BLUE_PIN, HIGH);
  display.fillScreen(BLACK);
  page_ = 0;
  draw(true);
}

void HeliosDisplay::loop() {
  const HeliosSettingsData& cfg = settings_->data();
  if (appliedAutoCycle_ != cfg.autoCycleEnabled || appliedCycleSeconds_ != cfg.autoCycleSeconds) {
    appliedAutoCycle_ = cfg.autoCycleEnabled;
    appliedCycleSeconds_ = cfg.autoCycleSeconds;
    lastCycleAt_ = millis();
  }
  if (!pageVisible(page_)) {
    page_ = 0;
    touching_ = false;
    redrawRequested_ = true;
  }
  const bool powerChanged = appliedBrightness_ != cfg.brightness ||
                            appliedRearLedEnabled_ != cfg.rearLedEnabled;
  const bool wasNight = displayPolicy_.night;
  appliedBrightness_ = cfg.brightness;
  appliedRearLedEnabled_ = cfg.rearLedEnabled;
  appliedSleepSeconds_ = cfg.screenSleepSeconds;
  if (cfg.flipped != appliedFlipped_) {
    appliedFlipped_ = cfg.flipped;
    display.setRotation(appliedFlipped_ ? 6 : 4);
    redrawRequested_ = true;
  }
  uint32_t now = millis();
  if (now - lastBalanceCheckAt_ >= BALANCE_ALERT_POLL_MS) {
    lastBalanceCheckAt_ = now;
    checkBalanceIncreases();
  }
  bool wasSleeping = screenSleeping_;
  if (displayPolicy_.update(now, nightClock_.active(cfg.displayOptions),
                            cfg.screenSleepSeconds, cfg.displayOptions.autoClear)) {
    clearBlockPopup();
  }
  screenSleeping_ = displayPolicy_.sleeping;
  if (powerChanged || wasSleeping != screenSleeping_) {
    display.setBrightness(screenSleeping_ ? 0 : appliedBrightness_);
  }
  if (powerChanged || wasNight != displayPolicy_.night) updateRearLed();
  if (wasSleeping && !screenSleeping_) redrawRequested_ = true;
  if (screenSleeping_) {
    lastCycleAt_ = now;
    if (now - lastSleepingTouchPollAt_ >= 50) {
      lastSleepingTouchPollAt_ = now;
      handleTouch();
    }
    return;
  }
  handleTouch();
  if (blockPopupActive_) {
    lastCycleAt_ = now;
    if (redrawRequested_) { redrawRequested_ = false; draw(true); drawBlockPopup(); }
    return;
  }
  if (cfg.autoCycleEnabled && !touching_ && !suppressTouchUntilRelease_ &&
      uint32_t(now - lastCycleAt_) >= uint32_t(cfg.autoCycleSeconds) * 1000U) {
    lastCycleAt_ = now;
    const uint8_t next = nextVisiblePage(true);
    if (next != page_) {
      page_ = next;
      redrawRequested_ = true;
    }
  }
  if (redrawRequested_) {
    redrawRequested_ = false;
    draw(true);
  } else if (now - lastDrawAt_ >= STATS_REFRESH_MS) {
    draw(false);
  }
}

void HeliosDisplay::showHome() {
  page_ = 0;
  lastCycleAt_ = millis();
  if (screenSleeping_) {
    wakeScreen();
  } else {
    draw(true);
  }
}

uint8_t HeliosDisplay::page() const { return page_; }

void HeliosDisplay::requestRedraw() { redrawRequested_ = true; }

String HeliosDisplay::rateText(float kh) const {
  return String(kh, 0) + " kH/s";
}

void HeliosDisplay::drawHome(const HeliosMiningStats& stats) {
  const HeliosSettingsData& cfg = settings_->data();
  display.fillScreen(BLACK);
  drawBorder(HELIOS_GREEN);
  drawNativePixels(177, 6, HELIOS_MAIN_WIDTH, HELIOS_MAIN_HEIGHT,
                   HELIOS_MAIN_RGB565);

  display.setTextDatum(lgfx::top_left);
  display.setTextColor(HELIOS_GREEN, BLACK);
  display.drawString("HELIOS_HUNTER", 11, 11, 2);
  display.setTextColor(MUTED, BLACK);
  display.drawString("MINING HASHRATE", 11, 34, 1);
  display.drawString("SHARES A / R", 11, 79, 1);
  display.setTextColor(HELIOS_AMBER, BLACK);
  display.drawString("BLOCKS", 128, 79, 1);

  display.drawFastHLine(4, 109, 312, HELIOS_GREEN);
  display.fillRoundRect(4, 116, 312, 48, 4, PANEL);
  display.setTextColor(MUTED, PANEL);
  display.drawString("MINING POOL", 12, 123, 1);
  display.setTextDatum(lgfx::top_right);
  display.setTextColor(HELIOS_AMBER, PANEL);
  display.drawString("TOTAL BAL", 308, 123, 1);
  display.drawFastVLine(216, 122, 36, PANEL_LIGHT);
  const String& activeHost = stats.poolHost.isEmpty() ? cfg.miningPoolHost : stats.poolHost;
  const uint16_t activePort = stats.poolPort ? stats.poolPort : cfg.miningPoolPort;
  String portSuffix = ":" + String(activePort);
  String poolEndpoint = activeHost + portSuffix;
  uint8_t poolFont = poolEndpoint.length() <= 24 ? 2 : 1;
  if (poolEndpoint.length() > 33) {
    size_t prefixLength = 33 > portSuffix.length() + 3
                              ? 33 - portSuffix.length() - 3
                              : 1;
    poolEndpoint = activeHost.substring(0, prefixLength) + "..." +
                   portSuffix;
  }
  display.setTextDatum(lgfx::top_left);
  display.setTextColor(HELIOS_GREEN, PANEL);
  display.drawString(poolEndpoint, 12, poolFont == 2 ? 140 : 143, poolFont);

  display.fillRoundRect(4, 170, 153, 54, 4, PANEL);
  display.fillRoundRect(163, 170, 153, 54, 4, PANEL);
  drawLabel(12, 176, "BEST DIFFICULTY");
  drawLabel(171, 176, "WEB UI");
  drawHomeValues(stats);
  drawFooter(HELIOS_GREEN);
}

void HeliosDisplay::drawHomeValues(const HeliosMiningStats& stats) {
  display.fillRect(10, 43, 162, 28, BLACK);
  display.setTextDatum(lgfx::top_left);
  display.setTextColor(WHITE, BLACK);
  display.drawString(rateText(stats.hashrateKh), 11, 43, 4);
  display.fillRect(10, 91, 162, 18, BLACK);
  display.setTextDatum(lgfx::top_left);
  display.setTextSize(1);
  display.setTextColor(WHITE, BLACK);
  display.drawString(String(stats.acceptedShares) + " / " +
                         String(stats.rejectedShares),
                     11, 91, 2);
  display.setTextDatum(lgfx::top_right);
  display.setTextColor(HELIOS_AMBER, BLACK);
  display.drawString(String(stats.blocksFound), 169, 91, 2);
  uint8_t currency = settings_->data().fiatCurrency;
  const char* currencySymbol =
      currency == 3 ? "EUR " : currency == 1 ? "C$" : currency == 2 ? "\xC2\xA3" : "$";
  bool totalAvailable = false;
  double total = balances_ ? balances_->fiatTotal(currency, totalAvailable) : 0.0;
  String totalText =
      totalAvailable ? String(currencySymbol) + fiatText(total) : "--";
  display.fillRect(220, 139, 88, 20, PANEL);
  display.setTextColor(HELIOS_YELLOW, PANEL);
  display.drawString(totalText, 308, 140, 2);
  display.drawString(totalText, 307, 140, 2);
  display.setTextDatum(lgfx::top_left);
  drawValue(12, 195, 137, String(stats.bestDifficulty, 4), WHITE, PANEL);
  display.fillRect(171, 195, 137, 18, PANEL);
  display.setTextDatum(lgfx::top_left);
  bool wifiConnected = WiFi.status() == WL_CONNECTED;
  bool setupApRunning = false;
  if (!wifiConnected) {
    wifi_mode_t wifiMode = WiFi.getMode();
    IPAddress setupIp = WiFi.softAPIP();
    setupApRunning =
        (wifiMode == WIFI_MODE_AP || wifiMode == WIFI_MODE_APSTA) &&
        (setupIp[0] != 0 || setupIp[1] != 0 || setupIp[2] != 0 ||
         setupIp[3] != 0) &&
        WiFi.softAPSSID() == "HELIOS_HUNTER_SETUP";
  }
  display.setTextColor(wifiConnected ? SUCCESS : DANGER, PANEL);
  String ip = wifiConnected ? WiFi.localIP().toString()
                            : (setupApRunning ? "SETUP AP" : "WIFI RETRY");
  display.drawString(ip, 171, 195, 2);
}

void HeliosDisplay::drawCoin(const HeliosCoinProfile& profile,
                             const HeliosMiningStats& stats) {
  display.fillScreen(BLACK);
  drawBorder(profile.color);
  RgbAsset logo = coinLogo(profile.id);
  if (logo.data) drawNativePixels(238, 7, 72, 72, logo.data);

  display.setTextDatum(lgfx::top_left);
  display.setTextColor(HELIOS_GREEN, BLACK);
  display.drawString("HELIOS_HUNTER", 11, 10, 2);
  display.setTextColor(MUTED, BLACK);
  display.drawString("MINING HASHRATE", 11, 34, 1);
  display.setTextColor(profile.color, BLACK);
  display.drawString(profile.symbol, 238, 84, 2);

  display.fillRoundRect(4, 106, 312, 72, 4, PANEL);
  display.drawRoundRect(4, 106, 312, 72, 4, profile.color);
  display.setTextColor(MUTED, PANEL);
  display.drawString("ADDRESS BALANCE", 12, 112, 1);

  display.fillRoundRect(4, 184, 153, 40, 4, PANEL);
  display.fillRoundRect(163, 184, 153, 40, 4, PANEL);
  drawLabel(12, 188, "SHARES A / R");
  drawLabel(171, 188, "BEST DIFF");
  drawCoinValues(profile, stats);
  drawFooter(profile.color);
}

void HeliosDisplay::drawCoinValues(const HeliosCoinProfile& profile,
                                   const HeliosMiningStats& stats) {
  bool mining = settings_->data().miningEnabled;
  display.fillRect(10, 43, 215, 28, BLACK);
  display.setTextDatum(lgfx::top_left);
  display.setTextColor(WHITE, BLACK);
  display.drawString(mining ? rateText(stats.hashrateKh) : "--", 11, 43, 4);
  display.fillRect(10, 76, 215, 18, BLACK);

  HeliosBalanceSnapshot snapshot = balances_->get(profile.id);
  display.fillRect(12, 124, 296, 29, PANEL);
  display.setTextColor(profile.color, PANEL);
  String balanceLine = balanceText(profile);
  bool largeChtaBalance =
      profile.id == HeliosCoin::CHTA && snapshot.available;
  balanceLine += " ";
  balanceLine += profile.symbol;
  uint8_t balanceFont =
      largeChtaBalance ? 4 : (balanceLine.length() > 17 ? 2 : 4);
  display.drawString(balanceLine, 12, balanceFont == 2 ? 130 : 124,
                     balanceFont);
  display.fillRect(12, 153, 296, 23, PANEL);
  display.setTextColor(WHITE, PANEL);
  uint8_t currency = settings_->data().fiatCurrency;
  const char* currencySymbol =
      currency == 3 ? "EUR " : currency == 1 ? "C$" : currency == 2 ? "\xC2\xA3" : "$";
  double price = currency == 3 ? snapshot.priceEur
                               : currency == 1 ? snapshot.priceCad
                               : currency == 2 ? snapshot.priceGbp
                                               : snapshot.priceUsd;
  String fiat = snapshot.available && snapshot.pricesAvailable
                    ? fiatText(snapshot.balance * price)
                    : "--";
  display.drawString(String(currencySymbol) + fiat, 12, 156, 2);
  drawValue(12, 202, 137,
            mining ? String(stats.acceptedShares) + " / " +
                         String(stats.rejectedShares)
                   : "--",
            WHITE, PANEL);
  drawValue(171, 202, 137,
            mining ? String(stats.bestDifficulty, 4) : "--", WHITE, PANEL);
}

void HeliosDisplay::checkBalanceIncreases() {
  if (blockPopupActive_ || !balances_) return;
  for (size_t i = 0; i < HELIOS_COIN_COUNT; ++i) {
    HeliosCoin coin = static_cast<HeliosCoin>(i);
    HeliosBalanceSnapshot snapshot = balances_->get(coin);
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
    displayPolicy_.blockFound(millis());
    screenSleeping_ = false;
    display.setBrightness(appliedBrightness_);
    drawBlockPopup();
    if (settings_->data().blockAudioEnabled) {
      heliosAudioPlay(settings_->data().blockAudioVolume);
    }
    return;
  }
}

bool HeliosDisplay::showTestAlert(uint8_t volume) {
  if (blockPopupActive_ || heliosAudioPlaying() || !heliosAudioPlay(volume)) return false;
  // Test alerts never acknowledge a balance increase or change block counters.
  testPopupActive_ = true;
  blockPopupActive_ = true;
  blockPopupSequence_ = 0;
  displayPolicy_.blockFound(millis());
  screenSleeping_ = false;
  display.setBrightness(appliedBrightness_);
  drawBlockPopup();
  return true;
}

void HeliosDisplay::drawBlockPopup() {
  HeliosDisplayWorkGuard displayWork;
  const HeliosCoinProfile& profile = heliosCoinProfile(blockPopupCoin_);
  setRearLed(profile.color);
  constexpr int16_t width = 240;
  constexpr int16_t height = 90;
  constexpr int16_t x = (320 - width) / 2;
  constexpr int16_t y = (240 - height) / 2;
  display.fillRoundRect(x, y, width, height, 8, PANEL);
  display.drawRoundRect(x, y, width, height, 8, profile.color);
  display.drawRoundRect(x + 1, y + 1, width - 2, height - 2, 8,
                        HELIOS_GREEN);
  display.setTextDatum(lgfx::top_center);
  display.setTextColor(WHITE, PANEL);
  display.drawString(testPopupActive_ ? "TEST ALERT" : "BLOCK FOUND", 160, y + 14, 4);
  String amount = String(blockPopupAmount_, 8);
  while (amount.endsWith("0")) amount.remove(amount.length() - 1);
  if (amount.endsWith(".")) amount.remove(amount.length() - 1);
  String reward = testPopupActive_ ? "Block Found Audio" : "+" + amount + " " + profile.symbol;
  display.setTextColor(profile.color, PANEL);
  display.drawString(reward, 160, y + 52, reward.length() > 19 ? 1 : 2);
  display.setTextDatum(lgfx::top_left);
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

void HeliosDisplay::setRearLed(uint16_t color) {
  if (!settings_ || !settings_->data().rearLedEnabled || displayPolicy_.night) {
    turnRearLedOff();
    return;
  }
  uint8_t red = static_cast<uint8_t>(((color >> 11) & 0x1F) * 255 / 31);
  uint8_t green = static_cast<uint8_t>(((color >> 5) & 0x3F) * 255 / 63);
  uint8_t blue = static_cast<uint8_t>((color & 0x1F) * 255 / 31);
  analogWrite(LED_RED_PIN, 255 - red);
  analogWrite(LED_GREEN_PIN, 255 - green);
  analogWrite(LED_BLUE_PIN, 255 - blue);
}

void HeliosDisplay::turnRearLedOff() {
  analogWrite(LED_RED_PIN, 255);
  analogWrite(LED_GREEN_PIN, 255);
  analogWrite(LED_BLUE_PIN, 255);
}

void HeliosDisplay::updateRearLed() {
  if (!settings_ || !settings_->data().rearLedEnabled || displayPolicy_.night) {
    turnRearLedOff();
    return;
  }
  setRearLed(blockPopupActive_ ? heliosCoinProfile(blockPopupCoin_).color
                             : (page_ == 0 ? HELIOS_AMBER
                                          : heliosDisplayCoinProfileAt(page_ - 1).color));
}

void HeliosDisplay::sleepScreen() {
  displayPolicy_.sleeping = true;
  screenSleeping_ = true;
  display.setBrightness(0);
}

void HeliosDisplay::wakeScreen() {
  displayPolicy_.touch(millis());
  lastInteractionAt_ = millis();
  screenSleeping_ = false;
  display.setBrightness(appliedBrightness_);
  redrawRequested_ = false;
  draw(true);
  if (blockPopupActive_) drawBlockPopup();
}

bool HeliosDisplay::pageVisible(uint8_t page) const {
  return page == 0 ||
      (settings_ && page <= HELIOS_COIN_COUNT &&
       settings_->coinVisible(heliosDisplayCoinProfileAt(page - 1).id));
}

uint8_t HeliosDisplay::nextVisiblePage(bool forward) const {
  uint8_t candidate = page_;
  for (size_t i = 0; i <= HELIOS_COIN_COUNT; ++i) {
    candidate = forward ? (candidate < HELIOS_COIN_COUNT ? candidate + 1 : 0)
                        : (candidate > 0 ? candidate - 1 : HELIOS_COIN_COUNT);
    if (pageVisible(candidate)) return candidate;
  }
  return 0;
}

void HeliosDisplay::drawFooter(uint16_t accent) {
  display.fillRect(4, 228, 312, 10, BLACK);
  uint8_t pageCount = 1;
  for (uint8_t i = 1; i <= HELIOS_COIN_COUNT; ++i) {
    if (pageVisible(i)) ++pageCount;
  }
  const int16_t firstX = 160 - ((pageCount - 1) * 13) / 2;
  uint8_t dot = 0;
  for (uint8_t i = 0; i <= HELIOS_COIN_COUNT; ++i) {
    if (!pageVisible(i)) continue;
    const int16_t x = firstX + dot++ * 13;
    display.fillCircle(x, 233, i == page_ ? 3 : 2,
                       i == page_ ? accent : PANEL_LIGHT);
  }
}

String HeliosDisplay::balanceText(const HeliosCoinProfile& profile) const {
  auto snapshot = balances_->get(profile.id);
  if (!snapshot.available) return snapshot.status;
  if (profile.id == HeliosCoin::CHTA) return String(snapshot.balance, 8);
  if (snapshot.balance >= 1000000) return String(snapshot.balance / 1000000, 2) + "M";
  return String(snapshot.balance, snapshot.balance >= 1000 ? 2 : 8);
}

String HeliosDisplay::fiatText(double value) const {
  if (value >= 1000000.0) return String(value / 1000000.0, 2) + "M";
  if (value >= 1000.0) return String(value / 1000.0, 2) + "K";
  if (value >= 1.0) return String(value, 2);
  if (value >= 0.01) return String(value, 4);
  if (value > 0.0) return String(value, 6);
  return "0.00";
}

void HeliosDisplay::draw(bool force) {
  if (!settings_ || screenSleeping_) return;
  if (!force && millis() - lastDrawAt_ < STATS_REFRESH_MS - 100) return;
  HeliosDisplayWorkGuard displayWork;
  if (force) updateRearLed();
  lastDrawAt_ = millis();
  HeliosMiningStats stats = heliosMinerGetStats();
  if (page_ == 0) {
    force ? drawHome(stats) : drawHomeValues(stats);
  } else {
    const HeliosCoinProfile& profile = heliosDisplayCoinProfileAt(page_ - 1);
    force ? drawCoin(profile, stats) : drawCoinValues(profile, stats);
  }
}

void HeliosDisplay::handleTouch() {
  uint32_t now = millis();
  if (now - lastTouchPollAt_ < TOUCH_POLL_MS) return;
  lastTouchPollAt_ = now;
  int32_t x = 0;
  int32_t y = 0;
  bool pressed = display.getTouch(&x, &y);
  if (suppressTouchUntilRelease_) {
    if (!pressed) suppressTouchUntilRelease_ = false;
    return;
  }
  if (pressed && screenSleeping_) {
    wakeScreen();
    suppressTouchUntilRelease_ = true;
    touching_ = false;
    return;
  }
  if (pressed) {
    lastCycleAt_ = now;
    displayPolicy_.touch(now);
  }
  if (pressed && blockPopupActive_) {
    lastInteractionAt_ = millis();
    clearBlockPopup();
    suppressTouchUntilRelease_ = true;
    touching_ = false;
    return;
  }
  if (pressed) {
    lastInteractionAt_ = millis();
    if (!touching_) {
      touching_ = true;
      touchStartX_ = x;
      touchStartY_ = y;
    }
    touchLastX_ = x;
    touchLastY_ = y;
    return;
  }

  if (!touching_) return;
  touching_ = false;
  lastInteractionAt_ = millis();
  int32_t dx = touchLastX_ - touchStartX_;
  int32_t dy = touchLastY_ - touchStartY_;
  if (abs(dx) >= SWIPE_DISTANCE && abs(dx) > abs(dy)) {
    if (dx < 0) {
      page_ = nextVisiblePage(true);
    } else {
      page_ = nextVisiblePage(false);
    }
    draw(true);
    return;
  }

}
