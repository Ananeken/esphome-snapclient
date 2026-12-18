#ifdef USE_ESP32

#include <atomic>

#include "snapclient.h"
#include "decoder.h"
#include "esphome/core/log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#if CONFIG_USE_DSP_PROCESSOR
#include "dsp_processor.h"
#endif

#include "player.h"
#include "snapcast.h"
#ifdef CONFIG_WEB_PORT
#include "ui_http_server.h"
#endif

namespace esphome {
namespace snapclient {

// Глобальная функция-мост для передачи PCM из player.c в ESPHome Speaker
static speaker::Speaker *global_speaker = nullptr;

// Софт-мьют/громкость (применяются в player.c). USB-выход не трогаем, чтобы не
// конфликтовать с media_player за громкость/мьют и не останавливать поток.
static volatile bool g_soft_muted = true;
static volatile int g_soft_volume = 100;

// Обратная связь: реально отыгранные кадры Snapcast (через mixer) с меткой времени.
static std::atomic<uint32_t> g_played_frames{0};
static std::atomic<int64_t> g_played_finish_us{0};

extern "C" bool snapclient_soft_muted(void) { return g_soft_muted; }

extern "C" int snapclient_soft_volume(void) { return g_soft_volume; }

extern "C" void snapclient_reset_playout(void) {
  g_played_frames.store(0, std::memory_order_relaxed);
  g_played_finish_us.store(0, std::memory_order_relaxed);
}

extern "C" int64_t snapclient_playout_time_us(uint64_t written_frames, uint32_t sr) {
  const int64_t finish_us = g_played_finish_us.load(std::memory_order_relaxed);
  const uint32_t reported = g_played_frames.load(std::memory_order_relaxed);
  if (finish_us == 0 || reported == 0 || sr == 0) {
    return 0;  // ещё нет отчёта о реальном воспроизведении
  }
  const uint64_t ahead = written_frames > reported ? written_frames - reported : 0;
  return finish_us + static_cast<int64_t>((ahead * 1000000ULL) / sr);
}

extern "C" size_t speaker_play_pcm(const uint8_t *data, size_t len) {
  if (global_speaker == nullptr) {
    return 0;
  }
  return global_speaker->play(data, len);
}

extern "C" void speaker_set_audio_info(uint32_t sample_rate, uint8_t bits_per_sample, uint8_t channels) {
  if (global_speaker == nullptr) {
    return;
  }
  esphome::audio::AudioStreamInfo info(16, 2, 48000);
  global_speaker->set_audio_stream_info(info);
}

void SnapClientComponent::setup() {
  TaskHandle_t t_http_get_task = NULL;
  ESP_LOGD(TAG, "init player for USB Audio");

  global_speaker = this->speaker_;
  if (this->speaker_ != nullptr) {
    // Формат задаётся один раз; usb_audio всё равно работает в фиксированном формате из YAML.
    this->speaker_->set_audio_stream_info(esphome::audio::AudioStreamInfo(16, 2, 48000));
    this->speaker_->add_audio_output_callback([](uint32_t frames, int64_t finish_us) {
      g_played_frames.fetch_add(frames, std::memory_order_relaxed);
      g_played_finish_us.store(finish_us, std::memory_order_relaxed);
    });
  }
  this->audio_q_hdl_ = xQueueCreate(1, sizeof(audioDACdata_t));

  if (this->mute_pin_ != nullptr) {
    this->mute_pin_->setup();
    this->mute_pin_->digital_write(false);
  }

  init_snapcast(this->audio_q_hdl_, this->name_.c_str(), this->host_.c_str(), this->port_);
  init_player(&audio_set_mute, nullptr);

#ifdef CONFIG_WEB_PORT
#ifdef USE_ETHERNET
  init_http_server_task("ETH_DEF");
#endif
#ifdef USE_WIFI
  init_http_server_task("WIFI_STA_DEF");
#endif
#endif

#if CONFIG_USE_DSP_PROCESSOR
  dsp_processor_init();
#endif
  ESP_LOGD(TAG, "Create Task");
  xTaskCreatePinnedToCore(&http_get_task, "http", 16 * 1024, NULL, HTTP_TASK_PRIORITY, &t_http_get_task,
                          HTTP_TASK_CORE_ID);
}

void SnapClientComponent::loop() {
  audioDACdata_t dac_data;
  if (xQueueReceive(this->audio_q_hdl_, &dac_data, 0) == pdTRUE) {
    if (dac_data.mute != this->mute_state_) {
      if (this->mute_pin_ != nullptr) {
        this->mute_pin_->digital_write(!dac_data.mute);
      }
      this->mute_state_ = dac_data.mute;
      ESP_LOGD(TAG, "%s", dac_data.mute ? "Mute (soft)" : "Unmute (soft)");
    }
    this->volume_ = (float) dac_data.volume / 100.0f;
    g_soft_muted = dac_data.mute;
    g_soft_volume = dac_data.volume;
  }
}

} // namespace snapclient
} // namespace esphome

#endif
