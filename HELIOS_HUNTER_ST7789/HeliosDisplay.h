#pragma once

#include <Arduino.h>
#include <LovyanGFX.hpp>

#include "HeliosBalances.h"
#include "HeliosCoins.h"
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
  void draw(bool force = false);
  void drawHome(const HeliosMiningStats& stats);
  void drawHomeValues(const HeliosMiningStats& stats);
  void drawCoin(const HeliosCoinProfile& profile,
                const HeliosMiningStats& stats);
  void drawCoinValues(const HeliosCoinProfile& profile,
                      const HeliosMiningStats& stats);
  void checkBalanceIncreases();
  void drawBlockPopup();
  void clearBlockPopup();
  void setRearLed(uint16_t color);
  void turnRearLedOff();
  void updateRearLed();
  void sleepScreen();
  void wakeScreen();
  void drawFooter(uint16_t accent);
  void handleTouch();
  bool pageVisible(uint8_t page) const;
  uint8_t nextVisiblePage(bool forward) const;
  String rateText(float kh) const;
  String balanceText(const HeliosCoinProfile& profile) const;
  String fiatText(double value) const;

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
  bool screenSleeping_ = false;
  HunterDisplayPolicy displayPolicy_;
  HunterNightClock nightClock_;
  bool suppressTouchUntilRelease_ = false;
  bool redrawRequested_ = false;
  bool touching_ = false;
  bool blockPopupActive_ = false;
  bool testPopupActive_ = false;
  HeliosCoin blockPopupCoin_ = HeliosCoin::CHTA;
  double blockPopupAmount_ = 0.0;
  uint32_t blockPopupSequence_ = 0;
  uint32_t seenIncreaseSequence_[HELIOS_COIN_COUNT] = {0};
  int32_t touchStartX_ = 0;
  int32_t touchStartY_ = 0;
  int32_t touchLastX_ = 0;
  int32_t touchLastY_ = 0;
  uint32_t lastInteractionAt_ = 0;
  uint32_t lastTouchPollAt_ = 0;
  uint32_t lastSleepingTouchPollAt_ = 0;
  uint32_t lastBalanceCheckAt_ = 0;
};
