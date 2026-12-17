#pragma once

#ifdef USE_ESP32

#include "esphome/core/defines.h"
#include "esphome/core/component.h"
#include "esphome/components/speaker/speaker.h"
#include "esphome/core/gpio.h"

namespace esphome {
namespace snapclient {

static const char *const TAG = "snapclient";

class SnapClientComponent : public Component {
 public:
  void set_speaker(speaker::Speaker *speaker) { this->speaker_ = speaker; }
  void set_mute_pin(GPIOPin *mute_pin) { this->mute_pin_ = mute_pin; }
  void setup() override;
  void loop() override;
  float get_setup_priority() const override { return setup_priority::AFTER_WIFI; }
  bool get_mute_state() { return this->mute_state_; }
  void set_config(std::string name, std::string host, int port) {
    this->name_ = std::move(name);
    this->host_ = std::move(host);
    this->port_ = port;
  }

 protected:
  speaker::Speaker *speaker_{nullptr};
  std::string name_;
  std::string host_;
  int port_;
  float volume_{1.0f};
  bool mute_state_{true};
  QueueHandle_t audio_q_hdl_;
  GPIOPin *mute_pin_{nullptr};
};

}  // namespace snapclient
}  // namespace esphome

#endif

