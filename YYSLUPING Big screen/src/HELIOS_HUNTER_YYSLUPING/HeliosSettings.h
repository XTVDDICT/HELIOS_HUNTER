#pragma once

#include <Arduino.h>

#include "HeliosCoins.h"
#include "HunterNightMode.h"

struct HeliosSettingsData {
  String wallets[HELIOS_COIN_COUNT];
  uint16_t visibleCoins = (1U << HELIOS_COIN_COUNT) - 1U;
  String miningPoolHost = "chta.heliospool.com";
  uint16_t miningPoolPort = 3336;
  String miningUsername;
  String worker = "helios-hunter";
  String stratumPassword = "x";
  bool failoverEnabled = false;
  String backupPoolHost;
  uint16_t backupPoolPort = 3333;
  String backupUsername;
  String backupWorker;
  String backupPassword;
  bool autoCycleEnabled = false;
  uint16_t autoCycleSeconds = 15;
  bool miningEnabled = false;
  bool flipped = false;
  bool rearLedEnabled = true;
  bool blockAudioEnabled = false;
  uint8_t blockAudioVolume = 100;
  uint8_t brightness = 220;
  uint8_t fiatCurrency = 0;
  uint16_t screenSleepSeconds = 0;
  HunterDisplayOptions displayOptions;
};

class HeliosSettings {
 public:
  void begin();
  const HeliosSettingsData& data() const;
  String wallet(HeliosCoin coin) const;
  bool coinVisible(HeliosCoin coin) const;
  bool setCoinVisible(HeliosCoin coin, bool visible);
  void setWallet(HeliosCoin coin, String value);
  void setMining(String host, uint16_t port, String username, String worker,
                 String password, bool enabled);
  void setMiningEnabled(bool enabled);
  void setFailover(bool enabled, String host, uint16_t port, String username,
                   String worker, String password);
  void setAutoCycle(bool enabled, uint16_t seconds);
  void setFlipped(bool flipped);
  void setRearLedEnabled(bool enabled);
  void setBrightness(uint8_t brightness);
  void setFiatCurrency(uint8_t currency);
  void setScreenSleepSeconds(uint16_t seconds);
  void setDisplayOptions(const HunterDisplayOptions& options);
  void setBlockAudio(bool enabled, uint8_t volume);

 private:
  void saveText(const char* key, const String& value);
  HeliosSettingsData data_;
};
