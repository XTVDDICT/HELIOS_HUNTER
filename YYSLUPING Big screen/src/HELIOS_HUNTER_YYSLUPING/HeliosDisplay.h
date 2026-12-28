#pragma once

#include <Arduino.h>
#include <LovyanGFX.hpp>

#include "HeliosBalances.h"
#include "HeliosCoins.h"
#include "HeliosHardware.h"
#include "HeliosMiner.h"
#include "HeliosSettings.h"
#include "HunterDisplayPolicy.h"

class HeliosDisplay {
 public:
  void begin(HeliosSettings* settings, HeliosBalances* balances);
  void loop();
  void showHome();
  void requestRedraw();
  bool showTestAlert(uint8_t volume);
  uint8_t page() const;

 private:
  static constexpr uint8_t kScreenCount = 6;
  static constexpr uint8_t kMaxAlerts = 10;

  enum Screen : uint8_t {
    kDashboard = 0,
    kWallets,
    kStatistics,
    kBlocks,
    kNetwork,
    kSettings,
  };

  struct AlertRecord {
    HeliosCoin coin = HeliosCoin::CHTA;
    double amount = 0.0;
    uint32_t sequence = 0;
    uint32_t uptimeSeconds = 0;
  };

  struct ButtonState {
    int8_t pin = -1;
    bool rawDown = false;
    bool stableDown = false;
    bool longSent = false;
    bool suppress = false;
    uint32_t changedAt = 0;
    uint32_t pressedAt = 0;
  };

  void draw(bool force);
  void drawHeader(const char* title, uint16_t accent);
  void drawFooter();
  void drawDashboard(bool full, const HeliosMiningStats& stats);
  void drawWallets(bool full);
  void drawStatistics(bool full, const HeliosMiningStats& stats);
  void drawBlocks(bool full, const HeliosMiningStats& stats);
  void drawNetwork(bool full, const HeliosMiningStats& stats);
  void drawSettings(bool full);

  void card(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t border);
  void label(int16_t x, int16_t y, const char* text, uint16_t fg, uint16_t bg);
  void drawValue(int16_t x, int16_t y, int16_t w, int16_t h, const String& text,
                 uint16_t fg, uint16_t bg, uint8_t font, bool rightAlign);
  void drawScaledAsset(int16_t x, int16_t y, uint8_t scale, const uint16_t* pixels,
                       uint16_t width, uint16_t height);

  void checkBalanceIncreases();
  void drawBlockPopup();
  void animateBlockPopup();
  void clearBlockPopup();
  void addAlert(const HeliosCoin coin, double amount, uint32_t sequence);

  void pollButtons(uint32_t now);
  void onButtonDown(uint8_t index, uint32_t now);
  void onButtonLong(uint8_t index, uint32_t now);
  void onButtonShort(uint8_t index, uint32_t now);
  void wakeScreen();
  void sleepScreen();
  void setBacklight(bool on);
  void nextScreen(bool forward);
  bool nightOptionsChanged() const;

  String rateText(float kh) const;
  String balanceText(const HeliosCoinProfile& profile) const;
  String fiatText(double value) const;
  String fitText(const String& text, uint8_t font, int16_t maxWidth) const;
  String uptimeText(uint32_t seconds) const;
  String totalHashesText(uint64_t value) const;
  String amountText(double value) const;
  String setupApLabel() const;
  bool setupApRunning() const;
  const char* currencySymbol() const;

  HeliosSettings* settings_ = nullptr;
  HeliosBalances* balances_ = nullptr;
  uint8_t page_ = 0;
  uint32_t lastDrawAt_ = 0;
  uint32_t lastCycleAt_ = 0;
  bool appliedAutoCycle_ = false;
  uint16_t appliedCycleSeconds_ = 15;
  uint8_t appliedBrightness_ = 0;
  uint16_t appliedSleepSeconds_ = 0;
  bool appliedFlipped_ = false;
  bool appliedRearLedEnabled_ = true;
  bool appliedAlertAutoClear_ = false;
  bool appliedNightEnabled_ = false;
  uint16_t appliedNightStart_ = 0;
  uint16_t appliedNightEnd_ = 0;
  String appliedNightZone_;

  HunterDisplayPolicy displayPolicy_;
  HunterNightClock nightClock_;
  bool screenSleeping_ = false;
  bool manualSleep_ = false;
  bool backlightOn_ = false;
  bool redrawRequested_ = false;

  bool blockPopupActive_ = false;
  bool testPopupActive_ = false;
  HeliosCoin blockPopupCoin_ = HeliosCoin::CHTA;
  double blockPopupAmount_ = 0.0;
  uint32_t blockPopupSequence_ = 0;
  uint32_t popupAnimAt_ = 0;
  uint8_t popupAnimStep_ = 0;
  uint32_t seenIncreaseSequence_[HELIOS_COIN_COUNT] = {0};

  AlertRecord alerts_[kMaxAlerts];
  uint8_t alertCount_ = 0;

  ButtonState buttons_[2];
  uint32_t lastButtonPollAt_ = 0;
  uint32_t lastInteractionAt_ = 0;
  uint32_t lastBalanceCheckAt_ = 0;
};
