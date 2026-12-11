#include "HeliosAudio.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <driver/dac_continuous.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include "HeliosAudioClip.h"

namespace {

QueueHandle_t requests = nullptr;
TaskHandle_t audioTask = nullptr;
std::atomic<bool> playing{false};
std::atomic<esp_err_t> lastError{ESP_OK};
constexpr size_t DMA_BUFFER_BYTES = 1024;
// Refill ahead of the priority-1 helper, then block on the DMA descriptor queue.
// The hardware miner on core 1 remains at priority 19.
constexpr UBaseType_t AUDIO_TASK_PRIORITY = tskIDLE_PRIORITY + 2;
constexpr uint32_t DMA_DESCRIPTORS = 6;

esp_err_t playClip(uint8_t volume) {
  dac_continuous_config_t config = {};
  config.chan_mask = DAC_CHANNEL_MASK_CH1;  // GPIO26, CYD speaker amplifier.
  config.desc_num = DMA_DESCRIPTORS;
  config.buf_size = DMA_BUFFER_BYTES;
  config.freq_hz = HELIOS_BLOCK_AUDIO_RATE;
  config.clk_src = DAC_DIGI_CLK_SRC_APLL;
  config.chan_mode = DAC_CHANNEL_MODE_SIMUL;
  dac_continuous_handle_t handle = nullptr;
  esp_err_t result = dac_continuous_new_channels(&config, &handle);
  if (result != ESP_OK) return result;
  result = dac_continuous_enable(handle);
  if (result != ESP_OK) {
    dac_continuous_del_channels(handle);
    return result;
  }

  // Scale once per possible sample value, rather than divide every sample.
  uint8_t levels[256];
  for (size_t value = 0; value < sizeof(levels); ++value) {
    levels[value] = uint8_t(128 + (int(value) - 128) * volume / 100);
  }
  uint8_t buffer[1024];
  size_t offset = 0;
  while (offset < sizeof(HELIOS_BLOCK_AUDIO) && result == ESP_OK) {
    const size_t count = std::min(sizeof(buffer), sizeof(HELIOS_BLOCK_AUDIO) - offset);
    for (size_t index = 0; index < count; ++index) {
      buffer[index] = levels[HELIOS_BLOCK_AUDIO[offset + index]];
    }
    size_t loaded = 0;
    result = dac_continuous_write(handle, buffer, count, &loaded, 250);
    if (loaded == 0 && result == ESP_OK) result = ESP_FAIL;
    offset += loaded;
  }

  // Append silence and let queued DMA samples reach the speaker before stopping.
  if (result == ESP_OK) {
    memset(buffer, 128, sizeof(buffer));
    result = dac_continuous_write(handle, buffer, sizeof(buffer), nullptr, 250);
    constexpr uint32_t drainMs =
        DMA_DESCRIPTORS * DMA_BUFFER_BYTES * 1000U / HELIOS_BLOCK_AUDIO_RATE + 5U;
    vTaskDelay(pdMS_TO_TICKS(drainMs));
  }
  dac_continuous_disable(handle);
  dac_continuous_del_channels(handle);
  return result;
}

void audioWorker(void*) {
  uint8_t volume;
  for (;;) {
    if (xQueueReceive(requests, &volume, portMAX_DELAY) != pdTRUE) continue;
    playing.store(true);
    const esp_err_t result = playClip(volume);
    lastError.store(result);
    if (result != ESP_OK) Serial.printf("Block audio: %s\n", esp_err_to_name(result));
    playing.store(false);
  }
}

}  // namespace

bool heliosAudioPlay(uint8_t volumePercent) {
  if (volumePercent < 25 || volumePercent > 100) return false;
  if (!audioTask) {
    // Allocate the worker lazily. Audio disabled at boot consumes no task/DMA heap.
    if (ESP.getFreeHeap() < 28000U || ESP.getMaxAllocHeap() < 4096U) {
      lastError.store(ESP_ERR_NO_MEM);
      return false;
    }
    requests = xQueueCreate(10, sizeof(uint8_t));
    if (!requests) {
      lastError.store(ESP_ERR_NO_MEM);
      return false;
    }
    if (xTaskCreatePinnedToCore(audioWorker, "helios-audio", 4096, nullptr,
                               AUDIO_TASK_PRIORITY, &audioTask, 0) != pdPASS) {
      vQueueDelete(requests);
      requests = nullptr;
      audioTask = nullptr;
      lastError.store(ESP_ERR_NO_MEM);
      return false;
    }
  }
  const bool queued = xQueueSend(requests, &volumePercent, 0) == pdTRUE;
  lastError.store(queued ? ESP_OK : ESP_ERR_TIMEOUT);
  return queued;
}

bool heliosAudioPlaying() {
  return playing.load() || (requests && uxQueueMessagesWaiting(requests) > 0);
}

const char* heliosAudioError() {
  const esp_err_t result = lastError.load();
  return result == ESP_OK ? "" : esp_err_to_name(result);
}
