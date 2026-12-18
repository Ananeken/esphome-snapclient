# esphome-snapclient
Fork
EspHome_SnapClient_ESP32-S3-NxRx_USB1.0-Audio

It is based on the works from:
 - @CarlosDerSeher [esp snapclient](https://github.com/CarlosDerSeher/snapclient)
 - @luar123 [esphome snapclient](https://github.com/esphome/esphome/pull/8350)
 - @mrtoy-me [tas5805m driver](https://github.com/mrtoy-me/esphome-tas5805m)
 - @anabolyc [esp32 audio hardware](https://github.com/sonocotta/esp32-audio-dock)

```
esphome:
  name: room-streamer
  friendly_name: Room Streamer
  min_version: 2026.11.0

esp32:
  board: esp32-s3-devkitc-1  # Замените на модель вашей платы ESP32-S3, если отличается
  framework:
    type: esp-idf
    advanced:
      flash_chip: mxic
    sdkconfig_options:
      CONFIG_SPIRAM_USE_MALLOC: "y"
      CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY: "y"

# Если на вашей плате ESP32-S3 есть PSRAM (рекомендуется для микшера + Snapcast)
psram:
  mode: octal  # Для модулей N16R8/N8R8 используйте octal; для N8R2 — quad
  speed: 80MHz

logger:
  level: INFO
  
api:
  encryption:
    key: ••••••••

ota:
  - platform: esphome
    password: ••••••••

wifi:
  ssid: !secret wifi_ssid
  password: !secret wifi_password

  ap:
    ssid: "Esphome-Web-5Ca828"
    password: ••••••••

captive_portal:

# 1. Включаем USB Host на ESP32-S3
usb_audio:

# Подключаем ваш модифицированный форк snapclient
external_components:
  - source: github://Ananeken/esphome-snapclient@main
    components: [ snapclient ]
    refresh: 0s

speaker:
  - platform: usb_audio
    id: usb_speaker
    sample_rate: 48000
    bits_per_sample: 16bit
    num_channels: 2

  - platform: mixer
    output_speaker: usb_speaker
    num_channels: 2
    task_stack_in_psram: true
    source_speakers:
      - id: announcement_speaker
        timeout: 500ms
      - id: media_speaker
        timeout: 500ms
      - id: snapcast_speaker
        timeout: 500ms

media_player:
  - platform: speaker
    id: room_player
    name: Room Streamer
    task_stack_in_psram: true
    volume_initial: 0.5
    announcement_pipeline:
      speaker: announcement_speaker
      format: FLAC
      sample_rate: 48000
      num_channels: 2
    media_pipeline:
      speaker: media_speaker
      format: FLAC
      sample_rate: 48000
      num_channels: 2

snapclient:
  hostname: 192.168.х.хх
  port: 1704
  speaker: snapcast_speaker
