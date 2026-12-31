#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <stdbool.h>

#include "snt_port.h"

static volatile snt_par_fn s_fn = NULL;
static void* volatile s_ctx = NULL;
static volatile int s_lo = 0;
static volatile int s_hi = 0;
static volatile bool s_done = false;
static volatile bool s_stop = false;
static TaskHandle_t s_worker = NULL;
static SemaphoreHandle_t s_exit_sem = NULL;

static void par_worker_task(void* arg) {
  (void)arg;
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    __sync_synchronize();
    if (s_stop) break;
    s_fn(s_lo, s_hi, (void*)s_ctx);
    __sync_synchronize();
    s_done = true;
  }
  s_worker = NULL;
  if (s_exit_sem) xSemaphoreGive(s_exit_sem);
  vTaskDelete(NULL);
}

bool snt_port_esp32s3_start_worker(void) {
  if (s_worker != NULL) return true;
  if (s_exit_sem == NULL) {
    s_exit_sem = xSemaphoreCreateBinary();
    if (s_exit_sem == NULL) return false;
  }
  s_stop = false;
  s_done = false;
  BaseType_t ok = xTaskCreatePinnedToCore(par_worker_task, "sntwork", 6144, NULL,
                                          configMAX_PRIORITIES - 2, &s_worker, 1);
  if (ok != pdPASS) {
    s_worker = NULL;
    return false;
  }
  return true;
}

void snt_port_esp32s3_stop_worker(void) {
  if (s_worker == NULL) return;
  s_stop = true;
  __sync_synchronize();
  xTaskNotifyGive(s_worker);
  if (s_exit_sem) {
    xSemaphoreTake(s_exit_sem, portMAX_DELAY);
  }
}

void snt_par_run(snt_par_fn f, int n, void* ctx) {
  if (s_worker == NULL || n < 2) {
    f(0, n, ctx);
    return;
  }
  const int mid = n / 2;
  s_fn = f;
  s_ctx = ctx;
  s_lo = mid;
  s_hi = n;
  s_done = false;
  __sync_synchronize();
  xTaskNotifyGive(s_worker);
  f(0, mid, ctx);
  while (!s_done) {
  }
  __sync_synchronize();
}

int snt_scratch_id(void) { return xPortGetCoreID(); }

int64_t snt_now_us(void) { return esp_timer_get_time(); }
