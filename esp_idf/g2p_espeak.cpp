#include "g2p.hpp"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

extern "C" {
#include "nano_g2p.h"
#include "nano_q8_meta.h"
}

namespace sanotts::detail {
namespace {

constexpr char TAG[] = "sanotts";

// eSpeak MakePhonemeList uses ~47 KiB of stack; run G2P in a short-lived static task whose
// internal-SRAM stack is freed synchronously before allocating the internal-SRAM synthesis arena.
constexpr size_t kG2pStackBytes = 56 * 1024;
constexpr size_t kG2pFallbackStackBytes = 48 * 1024;

struct G2pJob {
  const char* text = nullptr;
  std::vector<int32_t>* ids = nullptr;
  SemaphoreHandle_t done_sem = nullptr;
  esp_err_t result = ESP_FAIL;
  UBaseType_t stack_hwm = 0;
};

void g2p_worker(void* arg) {
  auto* job = static_cast<G2pJob*>(arg);
  if (int rc = nano_g2p_init(); rc != NANO_G2P_OK) {
    ESP_LOGE(TAG, "nano_g2p_init failed (%d: %s)", rc, nano_g2p_strerror(rc));
    job->result = (rc == NANO_G2P_ERR_MOUNT) ? ESP_ERR_NOT_FOUND : ESP_FAIL;
  } else {
    job->ids->resize(NANO_DUR_MAX_TOKENS);
    int n = nano_g2p_text_to_ids(job->text, job->ids->data(), NANO_DUR_MAX_TOKENS);
    if (n <= 2) {
      ESP_LOGW(TAG, "nano_g2p failed (%d: %s) for \"%s\"", n, nano_g2p_strerror(n),
               job->text ? job->text : "");
      job->ids->clear();
      job->result = ESP_ERR_INVALID_ARG;
    } else {
      job->ids->resize(static_cast<size_t>(n));
      job->result = ESP_OK;
    }
  }
  job->stack_hwm = uxTaskGetStackHighWaterMark(nullptr);
  xSemaphoreGive(job->done_sem);
  vTaskSuspend(nullptr);
}

}  // namespace

esp_err_t run_g2p(const char* text, std::vector<int32_t>& ids, UBaseType_t& out_hwm) {
  size_t stack_bytes = kG2pStackBytes;
  auto* stack_buf = static_cast<StackType_t*>(
      heap_caps_malloc(stack_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  if (!stack_buf) {
    stack_bytes = kG2pFallbackStackBytes;
    stack_buf = static_cast<StackType_t*>(
        heap_caps_malloc(stack_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  }
  auto* tcb_buf = static_cast<StaticTask_t*>(
      heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  SemaphoreHandle_t sem = xSemaphoreCreateBinary();
  if (!stack_buf || !tcb_buf || !sem) {
    if (sem) vSemaphoreDelete(sem);
    heap_caps_free(tcb_buf);
    heap_caps_free(stack_buf);
    ESP_LOGE(TAG, "Failed to allocate G2P worker resources");
    return ESP_ERR_NO_MEM;
  }

  G2pJob job{
      .text = text,
      .ids = &ids,
      .done_sem = sem,
      .result = ESP_FAIL,
      .stack_hwm = 0,
  };

  TaskHandle_t task = xTaskCreateStaticPinnedToCore(
      &g2p_worker, "snt_g2p", static_cast<uint32_t>(stack_bytes / sizeof(StackType_t)), &job, 3,
      stack_buf, tcb_buf, 0);
  if (!task) {
    vSemaphoreDelete(sem);
    heap_caps_free(tcb_buf);
    heap_caps_free(stack_buf);
    ESP_LOGE(TAG, "Failed to create static G2P worker task");
    return ESP_FAIL;
  }

  xSemaphoreTake(sem, portMAX_DELAY);
  for (int tries = 0; eTaskGetState(task) != eSuspended; ++tries) {
    if (tries < 20) {
      taskYIELD();
    } else {
      vTaskDelay(1);
    }
  }
  vTaskDelete(task);
  heap_caps_free(stack_buf);
  heap_caps_free(tcb_buf);
  vSemaphoreDelete(sem);

  out_hwm = job.stack_hwm;
  return job.result;
}

}  // namespace sanotts::detail
