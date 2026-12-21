#include <stdint.h>
#include <string.h>
#include <sys/time.h>
#include <math.h>

#include "esp_pm.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_heap_caps.h"

#include "MedianFilter.h"
//#include "TimeFilter.h"
#include "driver/gptimer.h"
#include "player.h"
#include "snapcast.h"

#define SYNC_TASK_PRIORITY 20
#define SYNC_TASK_CORE_ID 1

static const char *TAG = "PLAYER";

#if CONFIG_PM_ENABLE
esp_pm_lock_handle_t player_pm_lock_handle = NULL;
#endif

#define INSERT_SAMPLES 1
const uint32_t SHORT_OFFSET = 128;
const uint32_t MINI_OFFSET = 64;

static SemaphoreHandle_t latencyBufSemaphoreHandle = NULL;
static SemaphoreHandle_t latencyBufFullSemaphoreHandle = NULL;
static gptimer_handle_t gptimer = NULL;

#if USE_TIMEFILTER
static sTimeFilter_t latencyTimeFilter;
static double latencyToServer = 0;
static double latencyDrift = 0;
static int64_t latencyLastUpdate = 0;
#else
static sMedianFilter_t latencyMedianFilter;
static sMedianNode_t latencyMedianLong[LATENCY_MEDIAN_FILTER_LEN];
static int64_t latencyToServer = 0;
#endif

static sMedianFilter_t shortMedianFilter;
static sMedianNode_t shortMedianBuffer[SHORT_BUFFER_LEN];

static sMedianFilter_t miniMedianFilter;
static sMedianNode_t miniMedianBuffer[MINI_BUFFER_LEN];

static QueueHandle_t pcmChkQHdl = NULL;
static TaskHandle_t playerTaskHandle = NULL;
static QueueHandle_t snapcastSettingQueueHandle = NULL;

static const uint32_t VIRTUAL_BUF_CNT = 2;
static const uint32_t VIRTUAL_BUF_MAX_LEN = 1024;

static playerSetting_t *scSet;
static void tg0_timer_init(void);
static void tg0_timer_deinit(void);
static bool gpTimerRunning = false;
static void player_task(void *pvParameters);

bool playerStarted = false;
bool playerPaused = false;
static SemaphoreHandle_t playerStateMux = NULL;

static void (*state_cb)(bool) = NULL;
static void (*audio_set_mute)(bool mute) = NULL;

// Оценка задержки тракта от записи до реального воспроизведения (mixer + transfer + USB).
// Используется только для планирования старта; далее синхронизация идёт по обратной связи.
static int64_t pipeline_latency_us = 180000;

// Масштабирование PCM in-place (16 бит, знаковый) для софт-громкости/мьюта.
static void apply_soft_volume(int16_t *samples, size_t count) {
 if (snapclient_soft_muted()) {
 memset(samples, 0, count * sizeof(int16_t));
 return;
 }
 int32_t gain = (snapclient_soft_volume() * 32768) / 100;
 if (gain >= 32768) {
 return;
 }
 if (gain < 0) {
 gain = 0;
 }
 for (size_t i = 0; i < count; i++) {
 samples[i] = (int16_t)(((int32_t)samples[i] * gain) >> 15);
 }
}

// Возвращает число реально принятых байт.
static size_t write_to_speaker_blocking(const uint8_t *data, size_t len) {
 size_t total_written = 0;
 int stalls = 0;
 while (total_written < len && stalls < 3000) {
 size_t written = speaker_play_pcm(data + total_written, len - total_written);
 if (written > 0) {
 total_written += written;
 stalls = 0;
 } else {
 vTaskDelay(pdMS_TO_TICKS(1));
 stalls++;
 }
 }
 return total_written;
}

static int destroy_pcm_queue(QueueHandle_t *queueHandle) {
  int ret = pdPASS;
  pcm_chunk_message_t *chnk = NULL;

  if (*queueHandle == NULL) {
    ret = pdFAIL;
  } else {
    while (uxQueueMessagesWaiting(*queueHandle)) {
      ret = xQueueReceive(*queueHandle, &chnk, pdMS_TO_TICKS(2000));
      if (ret != pdFAIL && chnk != NULL) {
        free_pcm_chunk(chnk);
      }
    }
    vQueueDelete(*queueHandle);
    *queueHandle = NULL;
    ret = pdPASS;
  }
  return ret;
}

int deinit_player(void) {
  int ret = 0;

  for (int i = 0; i < 100; i++) {
    if (playerStarted) {
      vTaskDelay(pdMS_TO_TICKS(100));
    } else {
      break;
    }
  }

  if (playerTaskHandle != NULL) {
    vTaskDelete(playerTaskHandle);
    playerTaskHandle = NULL;
  }

  if (playerStateMux != NULL) {
    vSemaphoreDelete(playerStateMux);
    playerStateMux = NULL;
  }
  if (snapcastSettingQueueHandle != NULL) {
    vQueueDelete(snapcastSettingQueueHandle);
    snapcastSettingQueueHandle = NULL;
  }
  ret = destroy_pcm_queue(&pcmChkQHdl);

  if (latencyBufSemaphoreHandle != NULL) {
    vSemaphoreDelete(latencyBufSemaphoreHandle);
    latencyBufSemaphoreHandle = NULL;
  }
  if (latencyBufFullSemaphoreHandle != NULL) {
    vSemaphoreDelete(latencyBufFullSemaphoreHandle);
    latencyBufFullSemaphoreHandle = NULL;
  }

  tg0_timer_deinit();

#if CONFIG_PM_ENABLE
  if (player_pm_lock_handle) {
    esp_pm_lock_delete(player_pm_lock_handle);
    player_pm_lock_handle = NULL;
  }
#endif

  ESP_LOGI(TAG, "deinit player done");
  return ret;
}

void call_state_cb(void) {
  if (state_cb != NULL) {
    xSemaphoreTake(playerStateMux, portMAX_DELAY);
    bool paused = playerPaused;
    xSemaphoreGive(playerStateMux);
    state_cb(paused);
  }
}

int init_player(void (*set_mute_cb)(bool), void (*cb)(bool)) {
  if (set_mute_cb == NULL) {
    ESP_LOGE(TAG, "set_mute_cb is NULL");
    return -1;
  }

  audio_set_mute = set_mute_cb;
  state_cb = cb;

  deinit_player();

  snapcastSettingQueueHandle = xQueueCreate(1, sizeof(playerSetting_t));
  if (snapcastSettingQueueHandle == NULL) {
    ESP_LOGE(TAG, "Failed to create snapcast settings queue");
    return -1;
  }

  if (playerStateMux == NULL) {
    playerStateMux = xSemaphoreCreateMutex();
    xSemaphoreGive(playerStateMux);
  }

  if (latencyBufSemaphoreHandle == NULL) {
    latencyBufSemaphoreHandle = xSemaphoreCreateMutex();
  }

  if (latencyBufFullSemaphoreHandle == NULL) {
    latencyBufFullSemaphoreHandle = xSemaphoreCreateBinary();
  }
  xSemaphoreTake(latencyBufFullSemaphoreHandle, 0);

#if USE_TIMEFILTER
  TIMEFILTER_Init(&latencyTimeFilter, 0.01, 0.0, 1.001, 0.75, 100, 2.0);
#else
  latencyMedianFilter.numNodes = LATENCY_MEDIAN_FILTER_LEN;
  latencyMedianFilter.medianBuffer = latencyMedianLong;
  reset_latency_buffer();
#endif
  shortMedianFilter.numNodes = SHORT_BUFFER_LEN;
  shortMedianFilter.medianBuffer = shortMedianBuffer;
  MEDIANFILTER_Init(&shortMedianFilter);

  miniMedianFilter.numNodes = MINI_BUFFER_LEN;
  miniMedianFilter.medianBuffer = miniMedianBuffer;
  MEDIANFILTER_Init(&miniMedianFilter);

#if CONFIG_PM_ENABLE
  esp_pm_lock_create(ESP_PM_APB_FREQ_MAX, 0, "player", &player_pm_lock_handle);
#endif

  ESP_LOGI(TAG, "init player (USB Audio mode) done");
  return 0;
}

int start_player() {
  if (xSemaphoreTake(playerStateMux, 0) != pdTRUE) {
    return -1;
  }
  if (playerStarted || playerPaused) {
    xSemaphoreGive(playerStateMux);
    return -1;
  }
  if (scSet == NULL || !((scSet->buf_ms > 0) && (scSet->chkInFrames > 0))) {
    xSemaphoreGive(playerStateMux);
    return -1;
  }
  playerStarted = true;
  xSemaphoreGive(playerStateMux);

  tg0_timer_init();

#if CONFIG_PM_ENABLE
  while (reset_latency_buffer() < 0) {
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  esp_pm_lock_acquire(player_pm_lock_handle);
#endif

  if (pcmChkQHdl == NULL) {
    int entries = ceil(((float)scSet->sr / (float)scSet->chkInFrames) *
                       ((float)scSet->buf_ms / 1000));
    if (entries < 10) entries = 10;

    pcmChkQHdl = xQueueCreate(entries, sizeof(pcm_chunk_message_t *));
    if (pcmChkQHdl == NULL) {
      ESP_LOGE(TAG, "Failed to create pcm chunk queue (%d entries)", entries);
      tg0_timer_deinit();
#if CONFIG_PM_ENABLE
      esp_pm_lock_release(player_pm_lock_handle);
#endif
      playerStarted = false;
      return -1;
    }
    ESP_LOGI(TAG, "created new queue with %d", entries);
  }

  xTaskCreatePinnedToCore(player_task, "player", 1024 * 4, (void *)scSet,
                          SYNC_TASK_PRIORITY, &playerTaskHandle,
                          SYNC_TASK_CORE_ID);

  call_state_cb();
  return 0;
}

void pause_player(bool pause) {
  xSemaphoreTake(playerStateMux, portMAX_DELAY);
  if (pause != playerPaused) {
    playerPaused = pause;
    xSemaphoreGive(playerStateMux);
    if (pause) {
      stop_player_task();
    } else {
      call_state_cb();
    }
  } else {
    xSemaphoreGive(playerStateMux);
  }
}

void stop_player_task() {
  if (playerTaskHandle != NULL) {
    xTaskNotifyGiveIndexed(playerTaskHandle, 1);
  }
}
#if USE_TIMEFILTER
int32_t player_latency_insert(int64_t newValue, int64_t max_error, int64_t time_added) {
  TIMEFILTER_Insert(&latencyTimeFilter, newValue, max_error, time_added);
  int64_t last_update_ = latencyTimeFilter.last_update_;
  double offset_ = latencyTimeFilter.offset_;
  double drift_ = latencyTimeFilter.use_drift_ ? latencyTimeFilter.drift_ : 0.0;
  if (xSemaphoreTake(latencyBufSemaphoreHandle, pdMS_TO_TICKS(0)) == pdTRUE) {
    if (TIMEFILTER_isFull(&latencyTimeFilter, LATENCY_TIME_FILTER_FULL)) {
      xSemaphoreGive(latencyBufFullSemaphoreHandle);
    }
    latencyToServer = offset_;
    latencyDrift = drift_;
    latencyLastUpdate = last_update_;
    xSemaphoreGive(latencyBufSemaphoreHandle);
  }
  return 0;
}
#else
int32_t player_latency_insert(int64_t newValue) {
  int64_t medianValue = MEDIANFILTER_Insert(&latencyMedianFilter, newValue);
  if (xSemaphoreTake(latencyBufSemaphoreHandle, pdMS_TO_TICKS(0)) == pdTRUE) {
    if (MEDIANFILTER_isFull(&latencyMedianFilter, LATENCY_MEDIAN_FILTER_FULL)) {
      xSemaphoreGive(latencyBufFullSemaphoreHandle);
    }
    latencyToServer = medianValue;
    xSemaphoreGive(latencyBufSemaphoreHandle);
  }
  return 0;
}
#endif

int32_t player_send_snapcast_setting(playerSetting_t *setting) {
  if ((playerTaskHandle != NULL) && (snapcastSettingQueueHandle != NULL)) {
    xQueueOverwrite(snapcastSettingQueueHandle, setting);
  } else if (scSet == NULL) {
    scSet = setting;
  }
  return pdPASS;
}

#if USE_TIMEFILTER
int32_t reset_latency_buffer(void) {
  TIMEFILTER_Reset(&latencyTimeFilter);
  if (latencyBufSemaphoreHandle == NULL) return -2;
  xSemaphoreTake(latencyBufFullSemaphoreHandle, pdMS_TO_TICKS(10));
  if (xSemaphoreTake(latencyBufSemaphoreHandle, pdMS_TO_TICKS(100)) == pdTRUE) {
    latencyToServer = 0;
    latencyDrift = 0;
    latencyLastUpdate = 0;
    xSemaphoreGive(latencyBufSemaphoreHandle);
  } else {
    return -1;
  }
  return 0;
}

int32_t latency_buffer_full(bool *is_full) {
  *is_full = TIMEFILTER_isFull(&latencyTimeFilter, LATENCY_TIME_FILTER_FULL);
  return 0;
}

int32_t get_diff_to_server(int64_t *tDiff, int64_t now) {
  static double lastDiff = 0, lastDrift = 0;
  static int64_t lastLastUpdate = 0;
  if (latencyBufSemaphoreHandle == NULL) return -2;

  if (xSemaphoreTake(latencyBufSemaphoreHandle, 0) == pdFALSE) {
    *tDiff = round(lastDiff + lastDrift * (now - lastLastUpdate));
    return -1;
  }
  *tDiff = round(latencyToServer + latencyDrift * (now - latencyLastUpdate));
  lastLastUpdate = latencyLastUpdate;
  lastDrift = latencyDrift;
  lastDiff = latencyToServer;
  xSemaphoreGive(latencyBufSemaphoreHandle);
  return 0;
}
#else
int32_t reset_latency_buffer(void) {
  xSemaphoreTake(latencyBufFullSemaphoreHandle, pdMS_TO_TICKS(10));
  if (MEDIANFILTER_Init(&latencyMedianFilter) < 0) return -2;
  if (latencyBufSemaphoreHandle == NULL) return -2;
  if (xSemaphoreTake(latencyBufSemaphoreHandle, portMAX_DELAY) == pdTRUE) {
    latencyToServer = 0;
    xSemaphoreGive(latencyBufSemaphoreHandle);
  } else {
    return -1;
  }
  return 0;
}

int32_t latency_buffer_full(bool *is_full, TickType_t ticks_to_wait) {
  *is_full = MEDIANFILTER_isFull(&latencyMedianFilter, LATENCY_MEDIAN_FILTER_FULL);
  return 0;
}


int32_t get_diff_to_server(int64_t *tDiff, int64_t now) {
  static int64_t lastDiff = 0;
  if (latencyBufSemaphoreHandle == NULL) return -2;
  if (xSemaphoreTake(latencyBufSemaphoreHandle, 0) == pdFALSE) {
    *tDiff = lastDiff;
    return -1;
  }
  *tDiff = latencyToServer;
  lastDiff = latencyToServer;
  xSemaphoreGive(latencyBufSemaphoreHandle);
  return 0;
}
#endif

int32_t server_now(int64_t *sNow, int64_t *diff2Server) {
  int64_t diff, now;
  if (sNow == NULL) return -2;
  now = esp_timer_get_time();
  get_diff_to_server(&diff, now);
  if (diff == 0) return -1;
  *sNow = now + diff;
  if (diff2Server) *diff2Server = diff;
  return 0;
}

static bool IRAM_ATTR timer_group0_alarm_cb(
    gptimer_handle_t timer, const gptimer_alarm_event_data_t *edata,
    void *user_data) {
  BaseType_t xHigherPriorityTaskWoken = pdFALSE;
  uint64_t timer_counter_value = edata->count_value;
  xTaskNotifyIndexedFromISR(playerTaskHandle, 0, (uint32_t)timer_counter_value,
                            eSetValueWithOverwrite, &xHigherPriorityTaskWoken);
  return xHigherPriorityTaskWoken == pdTRUE;
}

esp_err_t my_gptimer_stop(gptimer_handle_t timer) {
  if (gpTimerRunning == true) {
    gpTimerRunning = false;
    esp_err_t ret = 0;
    ret |= gptimer_stop(timer);
    ret |= gptimer_disable(timer);
    return ret;
  }
  return ESP_OK;
}

esp_err_t my_gptimer_start(gptimer_handle_t timer) {
  if (gpTimerRunning == false) {
    gpTimerRunning = true;
    return gptimer_start(timer);
  }
  return ESP_OK;
}

static void tg0_timer_deinit(void) {
  if (gptimer) {
    ESP_ERROR_CHECK(my_gptimer_stop(gptimer));
    ESP_ERROR_CHECK(gptimer_del_timer(gptimer));
    gptimer = NULL;
  }
}

static void tg0_timer_init(void) {
  tg0_timer_deinit();
  gptimer_config_t timer_config = {
      .clk_src = GPTIMER_CLK_SRC_DEFAULT,
      .direction = GPTIMER_COUNT_UP,
      .resolution_hz = 1000000,
  };
  ESP_ERROR_CHECK(gptimer_new_timer(&timer_config, &gptimer));
  gptimer_event_callbacks_t cbs = {.on_alarm = timer_group0_alarm_cb};
  ESP_ERROR_CHECK(gptimer_register_event_callbacks(gptimer, &cbs, NULL));
}

static void tg0_timer1_start(uint64_t alarm_value) {
  if (gptimer) {
    my_gptimer_stop(gptimer);
    ESP_ERROR_CHECK(gptimer_enable(gptimer));
    ESP_ERROR_CHECK(gptimer_set_raw_count(gptimer, 0));
    gptimer_alarm_config_t alarm_config1 = {
        .alarm_count = alarm_value,
        .reload_count = 0,
        .flags.auto_reload_on_alarm = false,
    };
    ESP_ERROR_CHECK(gptimer_set_alarm_action(gptimer, &alarm_config1));
    ESP_ERROR_CHECK(my_gptimer_start(gptimer));
  }
}

int8_t free_pcm_chunk_fragments(pcm_chunk_fragment_t *fragment) {
  if (fragment == NULL) return -1;
  if (fragment->nextFragment == NULL) {
    if (fragment->payload != NULL) {
      free(fragment->payload);
      fragment->payload = NULL;
    }
    free(fragment);
  } else {
    free_pcm_chunk_fragments(fragment->nextFragment);
  }
  return 0;
}

int8_t free_pcm_chunk(pcm_chunk_message_t *pcmChunk) {
  if (pcmChunk == NULL) return -1;
  free_pcm_chunk_fragments(pcmChunk->fragment);
  pcmChunk->fragment = NULL;
  free(pcmChunk);
  return 0;
}

int32_t allocate_pcm_chunk_memory_caps(pcm_chunk_message_t *pcmChunk,
                                       size_t bytes, uint32_t caps) {
  size_t largestFreeBlock, freeMem;
  int ret = -3;
  pcmChunk->caps = caps;

  if (caps != 0) {
    freeMem = heap_caps_get_free_size(caps);
    largestFreeBlock = heap_caps_get_largest_free_block(caps);
    if ((freeMem >= bytes) && (largestFreeBlock >= bytes)) {
      pcmChunk->fragment->payload = (char *)heap_caps_malloc(bytes, caps);
      if (pcmChunk->fragment->payload == NULL) {
        ret = -2;
      } else {
        pcmChunk->totalSize = bytes;
        pcmChunk->fragment->nextFragment = NULL;
        pcmChunk->fragment->size = bytes;
        ret = 0;
      }
    }
  } else {
    pcmChunk->fragment->payload = (char *)malloc(bytes);
    if (pcmChunk->fragment->payload == NULL) {
      ret = -2;
    } else {
      pcmChunk->totalSize = bytes;
      pcmChunk->fragment->nextFragment = NULL;
      pcmChunk->fragment->size = bytes;
      ret = 0;
    }
  }
  return ret;
}

int32_t allocate_pcm_chunk_memory(pcm_chunk_message_t **pcmChunk, size_t bytes) {
  *pcmChunk = (pcm_chunk_message_t *) calloc(1, sizeof(pcm_chunk_message_t));
  if (*pcmChunk == NULL) {
    return -2;
  }

  (*pcmChunk)->fragment = (pcm_chunk_fragment_t *) calloc(1, sizeof(pcm_chunk_fragment_t));
  if ((*pcmChunk)->fragment == NULL) {
    free(*pcmChunk);
    *pcmChunk = NULL;
    return -2;
  }

  (*pcmChunk)->fragment->payload =
      (char *) heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if ((*pcmChunk)->fragment->payload == NULL) {
    (*pcmChunk)->fragment->payload = (char *) malloc(bytes);  // fallback на internal
  }
  if ((*pcmChunk)->fragment->payload == NULL) {
    free((*pcmChunk)->fragment);
    free(*pcmChunk);
    *pcmChunk = NULL;
    return -2;
  }

  (*pcmChunk)->totalSize = bytes;
  (*pcmChunk)->fragment->nextFragment = NULL;
  (*pcmChunk)->fragment->size = bytes;
  return 0;
}


int32_t insert_pcm_chunk(pcm_chunk_message_t *pcmChunk) {
  if (pcmChunk == NULL) return -1;
  if (playerPaused) {
    free_pcm_chunk(pcmChunk);
    return 0;
  }
  if (pcmChkQHdl == NULL) {
    free_pcm_chunk(pcmChunk);
    start_player();
    return -2;
  }

  bool isFull = false;
  latency_buffer_full(&isFull, 0);
  if (isFull == false) {
    free_pcm_chunk(pcmChunk);
    return -3;
  }

  if (xQueueSend(pcmChkQHdl, &pcmChunk, pdMS_TO_TICKS(1)) != pdTRUE) {
    free_pcm_chunk(pcmChunk);
  }
  return 0;
}

int32_t pcm_chunk_queue_msg_waiting(void) {
  return pcmChkQHdl ? uxQueueMessagesWaiting(pcmChkQHdl) : 0;
}
static void player_task(void *pvParameters) {
  pcm_chunk_message_t *chnk = NULL;
  int64_t age, serverNow = 0;
  BaseType_t ret;
  int64_t chunkDuration_us = 24000;
  char *p_payload = NULL;
  size_t size = 0;
  uint32_t notifiedValue;
  playerSetting_t scSet;
  int initialSync = 0;
  int dir = 0;
  int32_t dir_insert_sample = 0;
  int64_t insertedSamplesCounter = 0;
  int64_t buf_us = 0;
  pcm_chunk_fragment_t *fragment = NULL;
  int64_t clientDacLatency_us = 0;
  int64_t diff2Server = 0;
  int64_t outputBufferDacTime_us = 0;
  static uint32_t queueCreatedWithChkInFrames = UINT32_MAX;
  int64_t playback_start_time_us = 0;
  uint64_t samples_written = 0;

  memcpy(&scSet, (playerSetting_t *)pvParameters, sizeof(playerSetting_t));
  queueCreatedWithChkInFrames = scSet.chkInFrames;

  audio_set_mute(true);
  buf_us = (int64_t)(scSet.buf_ms) * 1000LL;
  clientDacLatency_us = (int64_t)scSet.cDacLat_ms * 1000LL;
  audio_set_mute(false);

  xSemaphoreTake(latencyBufFullSemaphoreHandle, portMAX_DELAY);
  xSemaphoreGive(latencyBufFullSemaphoreHandle);
  while (1) {
    int64_t tDiff;
    if (get_diff_to_server(&tDiff, esp_timer_get_time()) == 0) break;
    vTaskDelay(pdMS_TO_TICKS(10));
  }

  while (1) {
    playerSetting_t __scSet;
    if (xQueueReceive(snapcastSettingQueueHandle, &__scSet, 0) == pdTRUE) {
      if ((__scSet.buf_ms > 0) && (__scSet.chkInFrames > 0) && (__scSet.sr > 0)) {
        buf_us = (int64_t)(__scSet.buf_ms) * 1000LL;
        clientDacLatency_us = (int64_t)__scSet.cDacLat_ms * 1000LL;

        if ((scSet.sr != __scSet.sr) || (scSet.bits != __scSet.bits) || (scSet.ch != __scSet.ch)) {
          ESP_LOGI(TAG, "Audio format updated: sr=%ld, ch=%d, bits=%d", __scSet.sr, __scSet.ch, __scSet.bits);
          initialSync = 0;
        }

        if ((scSet.buf_ms != __scSet.buf_ms) || (queueCreatedWithChkInFrames > __scSet.chkInFrames)) {
          destroy_pcm_queue(&pcmChkQHdl);
        }

        if (pcmChkQHdl == NULL) {
          int entries = ceil(((float)__scSet.sr / (float)__scSet.chkInFrames) * ((float)__scSet.buf_ms / 1000));
          if (entries < 10) entries = 10;
          pcmChkQHdl = xQueueCreate(entries, sizeof(pcm_chunk_message_t *));
          if (pcmChkQHdl == NULL) return;
          queueCreatedWithChkInFrames = __scSet.chkInFrames;
        }
        audio_set_mute(false);
        scSet = __scSet;
      }
    }

    if (chnk == NULL) {
      if (pcmChkQHdl != NULL) {
        ret = xQueueReceive(pcmChkQHdl, &chnk, pdMS_TO_TICKS(2000));
      } else {
        vTaskDelay(pdMS_TO_TICKS(100));
        continue;
      }
      if (ret != pdFAIL) {
        chunkDuration_us = 1000000LL * (int64_t)(chnk->totalSize / ((scSet.bits >> 3) * scSet.ch)) / (int64_t)scSet.sr;
      }
    } else {
      ret = pdPASS;
    }

    if (ret != pdFAIL) {
      int64_t chunkStart = (int64_t)chnk->timestamp.sec * 1000000LL + (int64_t)chnk->timestamp.usec;

      if (initialSync == 0) {
        if (server_now(&serverNow, &diff2Server) >= 0) {
 age = serverNow - chunkStart - buf_us + clientDacLatency_us + pipeline_latency_us;
        } else {
          if (chnk != NULL) {
            free_pcm_chunk(chnk);
            chnk = NULL;
          }
          vTaskDelay(pdMS_TO_TICKS(1));
          continue;
        }

        if (age < 0) {
          MEDIANFILTER_Init(&shortMedianFilter);
          MEDIANFILTER_Init(&miniMedianFilter);

          tg0_timer1_start(-age);
          xTaskNotifyWaitIndexed(0, pdFALSE, pdFALSE, &notifiedValue, portMAX_DELAY);
          my_gptimer_stop(gptimer);

          playback_start_time_us = esp_timer_get_time();
          samples_written = 0;
 snapclient_reset_playout();
          initialSync = 1;

          audio_set_mute(false);
          
          speaker_set_audio_info(scSet.sr, scSet.bits, scSet.ch);
          audio_set_mute(false);
          ESP_LOGI(TAG, "USB Audio initial sync complete");

          ESP_LOGI(TAG, "USB Audio initial sync complete");
        } else {
          if (chnk != NULL) {
            free_pcm_chunk(chnk);
            chnk = NULL;
          }
          my_gptimer_stop(gptimer);
          uint32_t c = ceil((float)age / (float)chunkDuration_us);
          while (c--) {
            if (xQueueReceive(pcmChkQHdl, &chnk, pdMS_TO_TICKS(1)) == pdPASS) {
              free_pcm_chunk(chnk);
              chnk = NULL;
            } else {
              break;
            }
          }
          dir = 0;
          insertedSamplesCounter = 0;
          audio_set_mute(true);
          continue;
        }
      }

      if (initialSync == 1) {
        if (size == 0) {
          fragment = chnk->fragment;
          p_payload = fragment->payload;
          size = fragment->size;
        }

        size_t framesToBytes = scSet.ch * (scSet.bits >> 3);
        if (framesToBytes == 0) framesToBytes = 4;

        if (p_payload != NULL) {
          do {
            uint32_t sampleSizeInBytes = framesToBytes * INSERT_SAMPLES;

            if ((dir_insert_sample > 0) && (size >= sampleSizeInBytes)) {
              size -= sampleSizeInBytes;
              dir_insert_sample = 0;
            }

 if (scSet.bits == 16) {
 apply_soft_volume((int16_t *)p_payload, size / sizeof(int16_t));
 }
 size_t written = write_to_speaker_blocking((const uint8_t *)p_payload, size);
 uint32_t frames_written = written / framesToBytes;

 samples_written += frames_written;
 chunkStart += (1000000LL * frames_written / scSet.sr);
 p_payload += size;
 size = 0;

            if (dir_insert_sample < 0 && p_payload >= fragment->payload + sampleSizeInBytes) {
 size_t ins_written =
 write_to_speaker_blocking((const uint8_t *)(p_payload - sampleSizeInBytes), sampleSizeInBytes);
 samples_written += ins_written / framesToBytes;
 chunkStart += (1000000LL * (ins_written / framesToBytes) / scSet.sr);
              dir_insert_sample = 0;
            }

            if (fragment->nextFragment != NULL) {
              fragment = fragment->nextFragment;
              p_payload = fragment->payload;
              size = fragment->size;
            } else {
              free_pcm_chunk(chnk);
              chnk = NULL;
              dir = 0;
              break;
            }
          } while (1);

          outputBufferDacTime_us = 1000000ULL * VIRTUAL_BUF_MAX_LEN * VIRTUAL_BUF_CNT / scSet.sr;
        } else {
          uint8_t zeroBuf[64] = {0};
          while (size > 0) {
            size_t toWrite = (size > sizeof(zeroBuf)) ? sizeof(zeroBuf) : size;
 size_t z_written = write_to_speaker_blocking(zeroBuf, toWrite);
 samples_written += (z_written / framesToBytes);
            size -= toWrite;
          }
          free_pcm_chunk(chnk);
          chnk = NULL;
        }

        if (server_now(&serverNow, &diff2Server) >= 0) {
 int64_t target_play_local_us = chunkStart - diff2Server + buf_us - clientDacLatency_us;
 int64_t actual_play_local_us = snapclient_playout_time_us(samples_written, scSet.sr);
 if (actual_play_local_us == 0) {
 // Ещё нет отчёта о реальном воспроизведении — временно считаем по времени записи.
 actual_play_local_us = playback_start_time_us + (int64_t)((samples_written * 1000000LL) / (int64_t)scSet.sr);
 }
          age = actual_play_local_us - target_play_local_us;

          int64_t shortMedian = MEDIANFILTER_Insert(&shortMedianFilter, age);
          int64_t miniMedian = MEDIANFILTER_Insert(&miniMedianFilter, age);

          if (MEDIANFILTER_isFull(&shortMedianFilter, 0) &&
              ((shortMedian > 50000) || (shortMedian < -50000))) {
 // Подстроить оценку задержки тракта, чтобы следующий старт был точнее.
 pipeline_latency_us += shortMedian;
 if (pipeline_latency_us < 0) {
 pipeline_latency_us = 0;
 }
 if (pipeline_latency_us > 500000) {
 pipeline_latency_us = 500000;
 }
 ESP_LOGW(TAG, "USB Audio hard resync: age=%lldus, pipeline_latency=%lldus", age, pipeline_latency_us);
            if (chnk != NULL) {
              free_pcm_chunk(chnk);
              chnk = NULL;
            }
            my_gptimer_stop(gptimer);
            initialSync = 0;
            insertedSamplesCounter = 0;
            continue;
          }

          // Плавная подстройка скорости вставкой/удалением 1 сэмпла
          if (MEDIANFILTER_isFull(&shortMedianFilter, 0)) {
            if ((shortMedian < -500) && (miniMedian < -250) && (age < -250)) {
              dir = -1;
              dir_insert_sample = -1;
              insertedSamplesCounter += INSERT_SAMPLES;
            } else if ((shortMedian > 500) && (miniMedian > 250) && (age > 250)) {
              dir = 1;
              dir_insert_sample = 1;
              insertedSamplesCounter -= INSERT_SAMPLES;
            }
          }
        }

      }
    } else {
      break;
    }

    if (ulTaskNotifyTakeIndexed(1, pdTRUE, 0) == pdTRUE) {
      break;
    }
  }

  audio_set_mute(true);
  xSemaphoreTake(playerStateMux, portMAX_DELAY);
#if CONFIG_PM_ENABLE
  esp_pm_lock_release(player_pm_lock_handle);
#endif
  destroy_pcm_queue(&pcmChkQHdl);
  tg0_timer_deinit();
  playerStarted = false;
  playerTaskHandle = NULL;
  xSemaphoreGive(playerStateMux);
  call_state_cb();
  vTaskDelete(NULL);
}
