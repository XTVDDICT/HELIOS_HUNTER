#include "HeliosSettings.h"

#include <Preferences.h>

namespace {

constexpr const char* NAMESPACE_NAME = "helioshunter";
constexpr const char* WALLET_KEYS[HELIOS_COIN_COUNT] = {
    "w_chta", "w_wjk", "w_dgb", "w_bch", "w_btc", "w_fix", "w_xec", "w_zec", "w_grlc"};
constexpr const char* LEGACY_POOL_HOST_KEYS[HELIOS_COIN_COUNT] = {
    "ph_chta", "ph_wjk", "ph_dgb", "ph_bch", "ph_btc", "ph_fix", "ph_xec", "ph_zec", "ph_grlc"};
constexpr const char* LEGACY_POOL_PORT_KEYS[HELIOS_COIN_COUNT] = {
    "pp_chta", "pp_wjk", "pp_dgb", "pp_bch", "pp_btc", "pp_fix", "pp_xec", "pp_zec", "pp_grlc"};

String cleaned(String value, size_t maximumLength) {
  value.trim();
  if (value.length() > maximumLength) value.remove(maximumLength);
  return value;
}

uint16_t cleanedSleepSeconds(uint16_t seconds) {
  switch (seconds) {
    case 0:
    case 30:
    case 60:
    case 300:
    case 900:
    case 1800:
      return seconds;
    default:
      return 0;
  }
}

}  // namespace

void HeliosSettings::begin() {
  Preferences prefs;
  prefs.begin(NAMESPACE_NAME, true);
  data_.visibleCoins = prefs.getUShort("viscoins", (1U << HELIOS_COIN_COUNT) - 1U);
  for (size_t i = 0; i < HELIOS_COIN_COUNT; ++i) {
    data_.wallets[i] = prefs.getString(WALLET_KEYS[i], "");
  }
  uint8_t legacyCoin = prefs.getUChar("coin", 0);
  if (legacyCoin >= HELIOS_COIN_COUNT) legacyCoin = 0;
  const HeliosCoinProfile& legacyProfile = heliosCoinProfileAt(legacyCoin);
  String legacyHost = prefs.getString(LEGACY_POOL_HOST_KEYS[legacyCoin],
                                      legacyProfile.poolHost);
  uint16_t legacyPort = prefs.getUShort(LEGACY_POOL_PORT_KEYS[legacyCoin],
                                        legacyProfile.poolPort);
  data_.miningPoolHost = prefs.getString("minehost", legacyHost);
  data_.miningPoolPort = prefs.getUShort("mineport", legacyPort);
  data_.miningUsername = prefs.getString(
      "mineuser", prefs.getString(WALLET_KEYS[legacyCoin], ""));
  if (data_.miningPoolHost.isEmpty()) data_.miningPoolHost = legacyProfile.poolHost;
  if (data_.miningPoolPort == 0) data_.miningPoolPort = legacyProfile.poolPort;
  data_.worker = prefs.getString("worker", "helios-hunter");
  data_.stratumPassword = prefs.getString("pass", "x");
  data_.failoverEnabled = prefs.getBool("failover", false);
  data_.backupPoolHost = prefs.getString("bkhost", "");
  data_.backupPoolPort = prefs.getUShort("bkport", 3333);
  if (data_.backupPoolPort == 0) data_.backupPoolPort = 3333;
  data_.backupUsername = prefs.getString("bkuser", "");
  data_.backupWorker = prefs.getString("bkworker", "");
  data_.backupPassword = prefs.getString("bkpass", "");
  data_.autoCycleEnabled = prefs.getBool("autocycle", false);
  data_.autoCycleSeconds = prefs.getUShort("cyclesecs", 15);
  if (data_.autoCycleSeconds < 5 || data_.autoCycleSeconds > 300) data_.autoCycleSeconds = 15;
  data_.miningEnabled = prefs.getBool("enabled", false);
  data_.flipped = prefs.getBool("flipped", false);
  data_.rearLedEnabled = prefs.getBool("rearled", true);
  data_.blockAudioEnabled = prefs.getBool("blockaudio", false);
  data_.blockAudioVolume = prefs.getUChar("audiovol", 100);
  if (data_.blockAudioVolume < 25 || data_.blockAudioVolume > 100) {
    data_.blockAudioVolume = 100;
  }
  data_.brightness = prefs.getUChar("bright", 220);
  data_.fiatCurrency = prefs.getUChar("currency", 0);
  data_.displayOptions.load(prefs);
  data_.screenSleepSeconds =
      cleanedSleepSeconds(prefs.getUShort("sleeptime", 0));
  if (data_.fiatCurrency > 3) data_.fiatCurrency = 0;
  prefs.end();
}

const HeliosSettingsData& HeliosSettings::data() const { return data_; }

String HeliosSettings::wallet(HeliosCoin coin) const {
  return data_.wallets[heliosCoinIndex(coin)];
}

bool HeliosSettings::coinVisible(HeliosCoin coin) const {
  return (data_.visibleCoins & (1U << heliosCoinIndex(coin))) != 0;
}

bool HeliosSettings::setCoinVisible(HeliosCoin coin, bool visible) {
  const uint16_t bit = 1U << heliosCoinIndex(coin);
  const uint16_t updated = visible ? data_.visibleCoins | bit
                                   : data_.visibleCoins & ~bit;
  if (updated == data_.visibleCoins) return true;
  Preferences prefs;
  if (!prefs.begin(NAMESPACE_NAME, false)) return false;
  const bool saved = prefs.putUShort("viscoins", updated) == sizeof(uint16_t);
  prefs.end();
  if (saved) data_.visibleCoins = updated;
  return saved;
}

void HeliosSettings::saveText(const char* key, const String& value) {
  Preferences prefs;
  prefs.begin(NAMESPACE_NAME, false);
  prefs.putString(key, value);
  prefs.end();
}

void HeliosSettings::setWallet(HeliosCoin coin, String value) {
  size_t index = heliosCoinIndex(coin);
  data_.wallets[index] = cleaned(value, 128);
  saveText(WALLET_KEYS[index], data_.wallets[index]);
}

void HeliosSettings::setMining(String host, uint16_t port, String username,
                               String worker, String password, bool enabled) {
  host = cleaned(host, 96);
  username = cleaned(username, 128);
  worker = cleaned(worker, 32);
  password = cleaned(password, 64);
  if (worker.isEmpty()) worker = "helios-hunter";
  if (password.isEmpty()) password = "x";
  data_.miningPoolHost = host;
  data_.miningPoolPort = port == 0 ? 3333 : port;
  data_.miningUsername = username;
  data_.worker = worker;
  data_.stratumPassword = password;
  data_.miningEnabled = enabled;
  Preferences prefs;
  prefs.begin(NAMESPACE_NAME, false);
  prefs.putString("minehost", data_.miningPoolHost);
  prefs.putUShort("mineport", data_.miningPoolPort);
  prefs.putString("mineuser", data_.miningUsername);
  prefs.putString("worker", data_.worker);
  prefs.putString("pass", data_.stratumPassword);
  prefs.putBool("enabled", data_.miningEnabled);
  prefs.end();
}

void HeliosSettings::setMiningEnabled(bool enabled) {
  data_.miningEnabled = enabled;
  Preferences prefs;
  prefs.begin(NAMESPACE_NAME, false);
  prefs.putBool("enabled", enabled);
  prefs.end();
}

void HeliosSettings::setFlipped(bool flipped) {
  data_.flipped = flipped;
  Preferences prefs;
  prefs.begin(NAMESPACE_NAME, false);
  prefs.putBool("flipped", flipped);
  prefs.end();
}

void HeliosSettings::setRearLedEnabled(bool enabled) {
  data_.rearLedEnabled = enabled;
  Preferences prefs;
  prefs.begin(NAMESPACE_NAME, false);
  prefs.putBool("rearled", enabled);
  prefs.end();
}

void HeliosSettings::setBrightness(uint8_t brightness) {
  data_.brightness = brightness;
  Preferences prefs;
  prefs.begin(NAMESPACE_NAME, false);
  prefs.putUChar("bright", brightness);
  prefs.end();
}

void HeliosSettings::setFiatCurrency(uint8_t currency) {
  data_.fiatCurrency = currency <= 3 ? currency : 0;
  Preferences prefs;
  prefs.begin(NAMESPACE_NAME, false);
  prefs.putUChar("currency", data_.fiatCurrency);
  prefs.end();
}

void HeliosSettings::setDisplayOptions(const HunterDisplayOptions& options) {
  data_.displayOptions = options;
  Preferences prefs;
  prefs.begin(NAMESPACE_NAME, false);
  data_.displayOptions.save(prefs);
  prefs.end();
}

void HeliosSettings::setScreenSleepSeconds(uint16_t seconds) {
  data_.screenSleepSeconds = cleanedSleepSeconds(seconds);
  Preferences prefs;
  prefs.begin(NAMESPACE_NAME, false);
  prefs.putUShort("sleeptime", data_.screenSleepSeconds);
  prefs.end();
}

void HeliosSettings::setBlockAudio(bool enabled, uint8_t volume) {
  data_.blockAudioEnabled = enabled;
  data_.blockAudioVolume = constrain(volume, 25, 100);
  Preferences prefs;
  prefs.begin(NAMESPACE_NAME, false);
  prefs.putBool("blockaudio", data_.blockAudioEnabled);
  prefs.putUChar("audiovol", data_.blockAudioVolume);
  prefs.end();
}

void HeliosSettings::setFailover(bool enabled, String host, uint16_t port,
                                 String username, String worker, String password) {
  data_.failoverEnabled = enabled;
  data_.backupPoolHost = cleaned(host, 96);
  data_.backupPoolPort = port;
  data_.backupUsername = cleaned(username, 128);
  data_.backupWorker = cleaned(worker, 32);
  data_.backupPassword = cleaned(password, 64);
  Preferences prefs;
  prefs.begin(NAMESPACE_NAME, false);
  prefs.putString("bkhost", data_.backupPoolHost);
  prefs.putUShort("bkport", data_.backupPoolPort);
  prefs.putString("bkuser", data_.backupUsername);
  prefs.putString("bkworker", data_.backupWorker);
  prefs.putString("bkpass", data_.backupPassword);
  prefs.putBool("failover", enabled);
  prefs.end();
}

void HeliosSettings::setAutoCycle(bool enabled, uint16_t seconds) {
  data_.autoCycleEnabled = enabled;
  data_.autoCycleSeconds = constrain(seconds, 5, 300);
  Preferences prefs;
  prefs.begin(NAMESPACE_NAME, false);
  prefs.putUShort("cyclesecs", data_.autoCycleSeconds);
  prefs.putBool("autocycle", enabled);
  prefs.end();
}
