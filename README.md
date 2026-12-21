# esphome-snapclient
Fork
EspHome_SnapClient_ESP32-S3-NxRx_USB1.0-Audio

It is based on the works from:
 - @CarlosDerSeher [esp snapclient](https://github.com/CarlosDerSeher/snapclient)
 - @luar123 [esphome snapclient](https://github.com/esphome/esphome/pull/8350)
 - @mrtoy-me [tas5805m driver](https://github.com/mrtoy-me/esphome-tas5805m)
 - @anabolyc [esp32 audio hardware](https://github.com/sonocotta/esp32-audio-dock)

substitutions:
  name: room-streamer
  friendly_name: Room Streamer

esphome:
  name: ${name}
  friendly_name: ${friendly_name}
  min_version: 2026.12.0

esp32:
  board: esp32-s3-devkitc-1
  variant: ESP32S3
  flash_size: 16MB
  framework:
    type: esp-idf
    sdkconfig_options:
      CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC: "y"
      CONFIG_SPIRAM_USE_MALLOC: "y"      # обычный malloc() может уходить в PSRAM
      CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL: "1024"   # было 16384 по умолчанию
      CONFIG_LWIP_MAX_SOCKETS: "16"      # запас сокетов (см. п.2)
    
    

psram:
  mode: octal
  speed: 80MHz
  ignore_not_found: false

logger:
  level: DEBUG
  logs:
    speaker_media_player: DEBUG
    speaker_media_player.pipeline: DEBUG
    speaker_mixer: DEBUG
    usb_audio.spk: DEBUG
    snapclient: INFO
    
  hardware_uart: UART0

debug:
  update_interval: 30s

sensor:
  - platform: debug
    free:            { name: "Heap Free" }
    block:           { name: "Heap Max Block" }
    fragmentation:   { name: "Heap Fragmentation" }
    loop_time:       { name: "Loop Time" }
  
api:
  encryption:
    key: ••••••••

ota:
  - platform: esphome
    password: ••••••••

wifi:
  ssid: !secret wifi_ssid
  password: !secret wifi_password

network:
  enable_high_performance: false
  enable_ipv6: false
  
usb_audio:
  id: usb_audio_hub

external_components:
  - source: github://Ananeken/esphome-snapclient@fix/usb-audio
    components: [snapclient, speaker]
    refresh: 0s

speaker:
  - platform: usb_audio
    id: usb_speaker
    usb_audio_id: usb_audio_hub
    sample_rate: 48000
    bits_per_sample: 16bit
    num_channels: 2
    buffer_size: 6400
    write_timeout: 20ms

  - platform: mixer
    output_speaker: usb_speaker
    num_channels: 2
    source_speakers:
      - id: announcement_speaker
        timeout: never
      - id: media_speaker
        timeout: never
      - id: snapcast_speaker
        timeout: never

media_player:
  - platform: speaker
    id: room_player
    name: Room Streamer
    volume_initial: 0.5
    task_stack_in_psram: true     # стек декодера (3 КБ) уйдёт в PSRAM; читательские 5 КБ всё равно internal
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
  hostname: 192.168.2.23
  port: 1704
  speaker: snapcast_speaker

snapclient:
  hostname: 192.168.х.хх
  port: 1704
  speaker: snapcast_speaker
