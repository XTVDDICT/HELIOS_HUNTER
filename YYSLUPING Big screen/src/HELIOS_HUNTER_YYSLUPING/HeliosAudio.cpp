// HELIOS_HUNTER - YYSLUPING Big Screen Edition.
//
// The YYSLUPING controller board has no speaker, buzzer, DAC or audio
// amplifier. The original HELIOS_HUNTER block audio used the ESP32 classic DAC
// (GPIO 26), which does not exist on the ESP32-S3 board. The public audio API
// is kept so the web UI and settings code stay compatible, but playback is
// reported as unavailable instead of pretending to play sound.

#include "HeliosAudio.h"

bool heliosAudioPlay(uint8_t) { return false; }

bool heliosAudioPlaying() { return false; }

const char* heliosAudioError() { return "NO AUDIO HARDWARE ON THIS BOARD"; }
