#pragma once

#include <Arduino.h>

// Queue one clip without waiting for playback. Call from the foreground task.
bool heliosAudioPlay(uint8_t volumePercent);
bool heliosAudioPlaying();
const char* heliosAudioError();
