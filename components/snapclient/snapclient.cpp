#ifdef USE_ESP32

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

extern "C" size_t speaker_play_pcm(const uint8_t *data, size_t len, TickType_t ticks_to_wait) {
  if (global_speaker == nullptr) {
    return 0;
  }
  return global_speaker->play(data, len, ticks_to_wait);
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
  static audioDACdata_t dac_data_old = {
      .mute = true,
      .volume = 100,
  };
  if (xQueueReceive(this->audio_q_hdl_, &dac_data, 0) == pdTRUE) {
    if (dac_data.mute != dac_data_old.mute) {
      if (this->mute_pin_ != nullptr) {
        this->mute_pin_->digital_write(!dac_data.mute);
      }
      if (this->speaker_ != nullptr) {
        if (dac_data.mute) {
          this->speaker_->stop();
        } else {
          esphome::audio::AudioStreamInfo info(16, 2, 48000);
          this->speaker_->set_audio_stream_info(info);
          this->speaker_->start();
          this->speaker_->set_volume(this->volume_);
        }
      }
      this->mute_state_ = dac_data.mute;
      ESP_LOGD(TAG, "%s", dac_data.mute ? "Mute (speaker stopped)" : "Unmute (speaker started)");
    }
    if (dac_data.volume != dac_data_old.volume) {
      this->volume_ = (float) dac_data.volume / 100.0f;
      if (this->speaker_ != nullptr && !dac_data.mute) {
        this->speaker_->set_volume(this->volume_);
      }
    }
    dac_data_old = dac_data;
  }
}


}  // namespace snapclient
}  // namespace esphome

#endif

