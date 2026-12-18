#ifndef __PLAYER_H__
#define __PLAYER_H__

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "esp_types.h"
#include "freertos/FreeRTOS.h"
#include "sdkconfig.h"
#include "snapcast.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CHNK_CTRL_CNT 2
#define LATENCY_MEDIAN_AVG_DIVISOR 0
#define LATENCY_MEDIAN_FILTER_LEN 199
#define LATENCY_MEDIAN_FILTER_FULL 19
#define SHORT_BUFFER_LEN 99
#define MINI_BUFFER_LEN 19

typedef struct pcm_chunk_fragment pcm_chunk_fragment_t;
struct pcm_chunk_fragment {
  size_t size;
  char *payload;
  pcm_chunk_fragment_t *nextFragment;
};

typedef struct pcmData {
  tv_t timestamp;
  size_t totalSize;
  pcm_chunk_fragment_t *fragment;
  uint32_t caps;
} pcm_chunk_message_t;

typedef enum codec_type_e { NONE = 0, PCM, FLAC, OGG, OPUS } codec_type_t;

typedef struct playerSetting_s {
  uint16_t buf_ms;
  uint16_t chkInFrames;
  int16_t cDacLat_ms;
  int32_t sr;
  uint8_t ch;
  uint8_t bits;
  codec_type_t codec;
  int32_t volume;
  bool muted;
} playerSetting_t;


// Совместимость со старым именем структуры в decoder.cpp
typedef playerSetting_t snapcastSetting_t;

// Функция-мост в C++ (реализована в snapclient.cpp)
size_t speaker_play_pcm(const uint8_t *data, size_t len);
void speaker_set_audio_info(uint32_t sample_rate, uint8_t bits_per_sample, uint8_t channels);

// Софт-громкость/мьют и обратная связь по реальному воспроизведению (реализованы в snapclient.cpp)
bool snapclient_soft_muted(void);
int snapclient_soft_volume(void);
int64_t snapclient_playout_time_us(uint64_t written_frames, uint32_t sr);
void snapclient_reset_playout(void);

int init_player(void (*set_mute_cb)(bool), void (*cb)(bool));
int deinit_player(void);
int start_player(void);
void pause_player(bool pause);
void stop_player_task(void);

int32_t allocate_pcm_chunk_memory(pcm_chunk_message_t **pcmChunk, size_t bytes);
int32_t insert_pcm_chunk(pcm_chunk_message_t *pcmChunk);
int8_t free_pcm_chunk(pcm_chunk_message_t *pcmChunk);

int32_t player_latency_insert(int64_t newValue);
int32_t get_diff_to_server(int64_t *tDiff, int64_t now);
int32_t latency_buffer_full(bool *is_full, TickType_t ticks_to_wait);
int32_t player_send_snapcast_setting(playerSetting_t *setting);
int32_t reset_latency_buffer(void);
int32_t server_now(int64_t *sNow, int64_t *diff2Server);
int32_t pcm_chunk_queue_msg_waiting(void);

#ifdef __cplusplus
}
#endif
#endif  // __PLAYER_H__
