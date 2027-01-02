#include "sanotts.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_private/esp_clk.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <sdkconfig.h>
#include <vector>

#include "g2p.hpp"

extern "C" {
#include "snt_nano.h"

bool snt_port_esp32s3_start_worker(void);
void snt_port_esp32s3_stop_worker(void);
}

namespace sanotts {
namespace {

constexpr char TAG[] = "sanotts";

// With windowed NANO_FRAME_CHUNK=128 synthesis, arena peak is a constant 84,208 B for any
// utterance length; 96 KiB gives full PIE SIMD weight staging with headroom.
constexpr uint32_t kSynthStackBytes = 8 * 1024;
constexpr size_t kPreferredArenaBytes = 96 * 1024;
constexpr size_t kMinInternalArenaBytes = 48 * 1024;
constexpr size_t kFallbackPsramArenaBytes = 128 * 1024;
constexpr size_t kInternalReserveBytes = 24 * 1024;
constexpr int kSntErrOom = -2;

extern const uint8_t kFrontBlob[] asm("_binary_front_q8_bin_start");
extern const uint8_t kModelBlob[] asm("_binary_model_q8_bin_start");

struct SynthJob {
  const char* text = nullptr;
  const std::vector<int32_t>* ids = nullptr;
  PcmSink sink = nullptr;
  void* user = nullptr;
  SemaphoreHandle_t done_sem = nullptr;
  int64_t g2p_us = 0;
  UBaseType_t g2p_hwm = 0;
  esp_err_t result = ESP_FAIL;
};

struct PcmBridge {
  PcmSink sink = nullptr;
  void* user = nullptr;
  std::array<int16_t, 512> buf{};
  int64_t sink_wait_us = 0;
};

int float_to_s16_cb(const float* pcm, int count, void* arg) {
  auto* bridge = static_cast<PcmBridge*>(arg);
  if (!bridge || !bridge->sink || count <= 0) return 0;

  int offset = 0;
  while (offset < count) {
    const int chunk = std::min<int>(count - offset, static_cast<int>(bridge->buf.size()));
    for (int i = 0; i < chunk; ++i) {
      const float s = pcm[offset + i];
      if (!std::isfinite(s)) return 1;
      bridge->buf[i] = static_cast<int16_t>(std::clamp(s, -1.0f, 1.0f) * 32767.0f);
    }
    const int64_t t0 = esp_timer_get_time();
    const int rc = bridge->sink(bridge->buf.data(), static_cast<size_t>(chunk), bridge->user);
    bridge->sink_wait_us += esp_timer_get_time() - t0;
    if (rc != 0) {
      return 1;
    }
    offset += chunk;
  }
  return 0;
}

void synth_worker(void* arg) {
  auto* job = static_cast<SynthJob*>(arg);
  const auto& ids = *job->ids;

  // Prefer internal SRAM for the bump arena so ESP32-S3 PIE SIMD runs at ~0.2x RTF;
  // fall back to PSRAM (scalar path) only if internal SRAM is tight or too small for this phrase.
  void* arena = nullptr;
  size_t arena_size = 0;
  const size_t free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  const size_t largest_int = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (free_int > kInternalReserveBytes + kMinInternalArenaBytes) {
    arena_size = std::min({kPreferredArenaBytes, free_int - kInternalReserveBytes,
                           largest_int > 1024 ? largest_int - 1024 : 0}) &
                 ~size_t(15);
    if (arena_size >= kMinInternalArenaBytes) {
      arena = heap_caps_aligned_alloc(16, arena_size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
  }
  bool arena_internal = (arena != nullptr);
#if CONFIG_SPIRAM
  if (!arena) {
    ESP_LOGW(TAG, "Internal SRAM arena unavailable (free=%u B, largest=%u B); using PSRAM",
             static_cast<unsigned>(free_int), static_cast<unsigned>(largest_int));
    arena_size = kFallbackPsramArenaBytes;
    arena = heap_caps_aligned_alloc(16, arena_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  }
#endif
  if (!arena) {
    ESP_LOGE(TAG, "Failed to allocate sanoTTS arena (free=%u B, largest=%u B)",
             static_cast<unsigned>(free_int), static_cast<unsigned>(largest_int));
    job->result = ESP_ERR_NO_MEM;
    xSemaphoreGive(job->done_sem);
    vTaskDelete(nullptr);
    return;
  }

  uint64_t seed = 0x5A17C0FFEEULL;
  snt_nano_sha256_seed(job->text, &seed);

  PcmBridge bridge{.sink = job->sink, .user = job->user};
  snt_nano_config cfg = {
      .front_blob = kFrontBlob,
      .dec_blob = kModelBlob,
      .arena = arena,
      .arena_size = arena_size,
      .dur_override = nullptr,
      .noise_seed = seed,
  };
  const bool dual_core = snt_port_esp32s3_start_worker();
  snt_nano_stats stats = {};
  int rc = snt_nano_synthesize(&cfg, ids.data(), static_cast<int>(ids.size()), &float_to_s16_cb,
                               &bridge, &stats);

  // ERR_OOM happens strictly before the first PCM callback, so retrying in PSRAM is seamless.
#if CONFIG_SPIRAM
  if (rc == kSntErrOom && arena_internal) {
    ESP_LOGW(TAG, "Internal SRAM arena (%u B) OOM for %u tokens; retrying in PSRAM",
             static_cast<unsigned>(arena_size), static_cast<unsigned>(ids.size()));
    heap_caps_free(arena);
    arena_internal = false;
    arena_size = kFallbackPsramArenaBytes;
    arena = heap_caps_aligned_alloc(16, arena_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (arena) {
      cfg.arena = arena;
      cfg.arena_size = arena_size;
      bridge.sink_wait_us = 0;
      stats = {};
      rc = snt_nano_synthesize(&cfg, ids.data(), static_cast<int>(ids.size()), &float_to_s16_cb,
                               &bridge, &stats);
    } else {
      rc = -1;
    }
  }
#endif

  snt_port_esp32s3_stop_worker();
  heap_caps_free(arena);

  if (rc == 1) {
    ESP_LOGD(TAG, "snt_nano_synthesize aborted by sink");
    job->result = ESP_ERR_NOT_FINISHED;
  } else if (rc != 0) {
    ESP_LOGE(TAG, "snt_nano_synthesize failed (rc=%d, tokens=%u, arena=%u B %s)", rc,
             static_cast<unsigned>(ids.size()), static_cast<unsigned>(arena_size),
             arena_internal ? "SRAM" : "PSRAM");
    job->result = ESP_FAIL;
  } else {
    const float audio_s = static_cast<float>(stats.samples) / static_cast<float>(kSampleRateHz);
    const float wall_s = static_cast<float>(stats.elapsed_us) / 1e6f;
    const float cpu_s =
        static_cast<float>(std::max<int64_t>(0, stats.elapsed_us - bridge.sink_wait_us)) / 1e6f;
    ESP_LOGI(TAG,
             "Synthesized %.2fs in %.2fs cpu / %.2fs wall (RTF=%.2f, g2p=%ldms, %d MHz, %d-core, "
             "peak=%u/%u B %s, hwm=%lu/%lu B)",
             audio_s, cpu_s, wall_s, audio_s > 0.0f ? (cpu_s / audio_s) : 0.0f,
             static_cast<long>(job->g2p_us / 1000),
             static_cast<int>(esp_clk_cpu_freq() / 1000000), dual_core ? 2 : 1,
             static_cast<unsigned>(stats.arena_peak), static_cast<unsigned>(arena_size),
             arena_internal ? "SRAM" : "PSRAM", static_cast<unsigned long>(job->g2p_hwm),
             static_cast<unsigned long>(uxTaskGetStackHighWaterMark(nullptr)));
    job->result = ESP_OK;
  }

  xSemaphoreGive(job->done_sem);
  vTaskDelete(nullptr);
}

}  // namespace

esp_err_t synthesize_blocking(const char* text, PcmSink sink, void* user) {
  if (!text || !*text || !sink) return ESP_ERR_INVALID_ARG;

  std::vector<int32_t> ids;
  UBaseType_t g2p_hwm = 0;
  const int64_t g2p_t0 = esp_timer_get_time();
  if (esp_err_t err = detail::run_g2p(text, ids, g2p_hwm); err != ESP_OK) {
    return err;
  }
  const int64_t g2p_us = esp_timer_get_time() - g2p_t0;

  SemaphoreHandle_t sem = xSemaphoreCreateBinary();
  if (!sem) return ESP_ERR_NO_MEM;

  SynthJob job{
      .text = text,
      .ids = &ids,
      .sink = sink,
      .user = user,
      .done_sem = sem,
      .g2p_us = g2p_us,
      .g2p_hwm = g2p_hwm,
      .result = ESP_FAIL,
  };

  // Pin synthesis coordinator to Core 0 so the Core-1 parallel worker uses g_scr[1] exclusively.
  BaseType_t ok =
      xTaskCreatePinnedToCore(&synth_worker, "sanotts", kSynthStackBytes, &job, 3, nullptr, 0);
  if (ok != pdPASS) {
    vSemaphoreDelete(sem);
    ESP_LOGE(TAG, "Failed to spawn sanotts worker task");
    return ESP_ERR_NO_MEM;
  }

  xSemaphoreTake(sem, portMAX_DELAY);
  vSemaphoreDelete(sem);
  return job.result;
}

}  // namespace sanotts
