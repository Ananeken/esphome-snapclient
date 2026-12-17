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

#include "MedianFilter.h"
#include "TimeFilter.h"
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

// Виртуальный размер буфера для расчетов синхронизации (эквивалент 2x1024 фреймов)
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

// Вспомогательная функция блокирующей записи в ESPHome Speaker
static void write_to_speaker_blocking(const uint8_t *data, size_t len) {
  size_t total_written = 0;
  int retries = 0;
  while (total_written < len && retries < 200) {
    size_t written = speaker_play_pcm(data + total_written, len - total_written);
    if (written > 0) {
      total_written += written;
      retries = 0;
    } else {
      vTaskDelay(pdMS_TO_TICKS(1));
      retries++;
    }
  }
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
