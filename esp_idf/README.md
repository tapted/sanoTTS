# sanoTTS ESP-IDF Component

A drop-in **ESP-IDF Managed Component** for offline neural text-to-speech on **ESP32-S3** using `en_us_e12nano` (294k parameters, 24 kHz mono, Kokoro `af_heart` lineage) with Xtensa LX7 PIE SIMD, dual-core execution, and windowed (`NANO_FRAME_CHUNK`) synthesis.

- **One-line dependency** via `idf_component.yml` — works out of the box in any ESP-IDF 5.5+/6.x project.
- **Constant-memory windowed synthesis (`NANO_FRAME_CHUNK = 128`)** — caps the synthesis arena at **84,208 B** for utterances of *any* length (1 s or 30 s+), emitting byte-identical PCM to whole-utterance inference.
- **Selectable G2P backend (Kconfig)** — choose between **eSpeak NG** (512 KiB SPIFFS partition, smaller app flash) or **`nano_lex_g2p`** (in-flash misaki dictionary, 4.1× lower token error rate, 1.3 KiB stack, no SPIFFS partition, Apache-2.0 / no GPL, works even without PSRAM).
- **Automatic PSRAM `.bss` offloading** — ships its own `linker.lf` when `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y`, keeping only the 8.1 KiB PIE SIMD scratchpad (`g_scr`) in internal SRAM and moving ~75 KiB of scalar working buffers (plus `nano_lex_g2p`'s 18.6 KiB workspace) into PSRAM automatically.
- **Audio-backend agnostic** — streams 24 kHz mono signed 16-bit PCM chunks through a `PcmSink` callback with cooperative cancellation. Works with raw I2S, ES8311, MAX98357A, ESP-GMF `esp_audio_render` mixers, or file sinks.

---

## Quick Start

### 1. Add to `main/idf_component.yml`

```yaml
dependencies:
  sanotts:
    git: https://github.com/tapted/sanoTTS.git
    version: esp-idf
```

### 2. Choose G2P backend (and partition if using eSpeak NG)

- **Default (`CONFIG_SANOTTS_G2P_ESPEAK=y`):** add a 512 KiB SPIFFS partition named `espeak` to `partitions.csv`:
  ```csv
  # Name,   Type, SubType, Offset,  Size, Flags
  nvs,      data, nvs,     ,        0x6000,
  factory,  app,  factory, ,        4M,
  espeak,   data, spiffs,  ,        512K,
  ```
  `espeak_ng` automatically builds and flashes `espeak.bin` via `spiffs_create_partition_image`.
- **Optional (`CONFIG_SANOTTS_G2P_NANO_LEX=y`):** select **Component config → sanoTTS → nano_lex_g2p** in `idf.py menuconfig` (no `espeak` partition required; ensure your app partition has ~1.5 MiB headroom for `us_gold`).

### 3. Require `sanotts` in `main/CMakeLists.txt`

```cmake
idf_component_register(
    SRCS "main.cpp"
    REQUIRES sanotts
)
```

### 4. Synthesize speech

```cpp
#include <sanotts.hpp>

static int pcm_sink(const int16_t* samples, size_t count, void* user) {
  // Write `count` mono 16-bit PCM samples at sanotts::kSampleRateHz (24000 Hz)
  // to your I2S channel, codec, or mixer.
  // Return 0 to continue, or non-zero to abort synthesis immediately.
  return write_to_audio(samples, count, user) ? 0 : 1;
}

esp_err_t say_hello(void* audio_ctx) {
  // If CONFIG_PM_ENABLE=y, hold ESP_PM_CPU_FREQ_MAX + ESP_PM_NO_LIGHT_SLEEP here.
  return sanotts::synthesize_blocking("Hello from ESP32-S3.", &pcm_sink, audio_ctx);
}
```

---

## G2P Backend Comparison (`Kconfig`: `SANOTTS_G2P_BACKEND`)

| Metric | `CONFIG_SANOTTS_G2P_ESPEAK` *(default)* | `CONFIG_SANOTTS_G2P_NANO_LEX` (`us_gold`) | `CONFIG_SANOTTS_G2P_NANO_LEX` + `SILVER` |
| --- | ---: | ---: | ---: |
| Token error rate vs. misaki *(330 sentences)* | 6.09 % | ~1.84 % *(0.00% diff on HA announcements)* | **1.47 %** *(4.1× better than eSpeak)* |
| App flash (code + tables) | ~223 KiB | 1.54 MiB | 3.09 MiB |
| SPIFFS partition | **512 KiB** (`espeak`) | **None** | **None** |
| Task stack during G2P | **56 KiB** internal SRAM *(freed before synth)* | **1.3 KiB** *(caller stack)* | **1.3 KiB** *(caller stack)* |
| Static `.bss` | ~68 KiB *(in PSRAM via `espeak_ng` `.lf`)* | 18.6 KiB *(in PSRAM via `sanotts` `.lf`)* | 18.6 KiB *(in PSRAM via `sanotts` `.lf`)* |
| PSRAM required? | **Yes** | **No** *(if 84 KiB internal SRAM free)* | **No** *(if 84 KiB internal SRAM free)* |
| License | **GPL-3.0-or-later** | **Apache-2.0** *(MIT runtime)* | **Apache-2.0** *(MIT runtime)* |

See [`../esphome/g2p/lex/README.md`](../esphome/g2p/lex/README.md) for the full `nano_lex_g2p` parity and stack benchmarks.

---

## Requirements & `sdkconfig`

| Requirement | Setting / Value | Notes |
| --- | --- | --- |
| Target | `CONFIG_IDF_TARGET="esp32s3"` | Enforced at CMake configure time (Xtensa LX7 PIE SIMD). |
| ESP-IDF | `>= 5.5.0` (tested on 5.5.x and 6.1.1) | Uses `esp_timer`, FreeRTOS static tasks, and `esp_spiffs` (eSpeak mode). |
| CPU Frequency | `CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_240=y` | If `CONFIG_PM_ENABLE=y`, hold `ESP_PM_CPU_FREQ_MAX` during synthesis. |
| PSRAM | `CONFIG_SPIRAM=y` | Required for `SANOTTS_G2P_ESPEAK`; optional for `SANOTTS_G2P_NANO_LEX`. |
| External BSS | `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y` | Strongly recommended on PSRAM boards: activates `esp_idf/linker.lf` automatically, freeing **75.4 KiB** (+ 18.6 KiB in `nano_lex` mode) of internal SRAM. |
| Model flash | `~340 KiB` app `.rodata` | `front_q8.bin` (175 KiB) + `model_q8.bin` (164 KiB) embedded in flash. |

### Apps with Wi-Fi, LVGL, or Audio Mixers (`CONFIG_SPIRAM_USE_MALLOC=y`)

If your firmware runs Wi-Fi, LVGL, or an audio mixer concurrently with TTS and uses `CONFIG_SPIRAM_USE_MALLOC=y`, keep internal SRAM unfragmented with:

```ini
CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y
CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y
CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=1024
# CONFIG_ESP_WIFI_IRAM_OPT is not set
# CONFIG_ESP_WIFI_RX_IRAM_OPT is not set
```

---

## Memory Architecture & Measured Performance

### Why internal SRAM matters

ESP32-S3 PIE SIMD vector loads (`ee.vld.128.ip`) silently return garbage on flash-XIP/PSRAM addresses. `snt_kernels_esp32s3.c` guards every kernel call with `snt_weights_resident(w)` (`0x3FC80000`–`0x3FD00000`). Keeping `g_scr` and the synthesis bump arena in internal SRAM enables PIE SIMD across both cores (~8.5× faster than scalar C).

### Static `.bss` breakdown (`esp_idf/linker.lf`)

When `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y`, `esp_idf/component.cmake` automatically registers `esp_idf/linker.lf`:

| Component | Without `extram_bss` | With `esp_idf/linker.lf` | Notes |
| --- | ---: | ---: | --- |
| `snt_nano.c` — `g_scr[2]` | 8,320 B | **8,320 B** | **Pinned in internal SRAM** (PIE SIMD `act` input). |
| `snt_port_esp32s3.c` | 26 B | **26 B** | Core-1 worker handles (internal SRAM). |
| `snt_nano.c` — scalar rings/LUTs | 77,224 B | **0 B** (PSRAM) | `melring`, `fre`/`fim`, `zre`/`zim`, `win`, `ring`, `durs`, LUTs. |
| `nano_g2p.c` / `nano_lex_g2p.c` | ~7–19 KiB | **0 B** (PSRAM) | Shared static G2P workspace (zero `malloc`). |
| `libespeak_ng.a` *(if selected)* | ~68 KiB | **0 B** (PSRAM) | Offloaded by `espeak_ng`'s own `linker.lf`. |

### Runtime internal SRAM (two sequential phases — never concurrent)

1. **Phase 1 — G2P:**
   - **`SANOTTS_G2P_ESPEAK`:** allocates a short-lived **56 KiB** (fallback **48 KiB**) internal-SRAM static task stack (required for safe SPIFFS flash reads in ESP-IDF), runs eSpeak NG + misaki E2M (~3–5 ms), and **frees the entire stack** before Phase 2.
   - **`SANOTTS_G2P_NANO_LEX`:** runs directly on the caller's stack (**1.3 KiB**, zero `malloc`, zero task spawn).
2. **Phase 2 — Windowed Neural Synthesis (`NANO_FRAME_CHUNK = 128`):**
   - Spawns an 8 KiB coordinator task pinned to Core 0 and a Core-1 parallel matvec worker.
   - Allocates one unified bump arena: `min(96 KiB, free_internal - 24 KiB, largest_internal - 1 KiB)` (floor `48 KiB`).
   - Because `snt_nano.c` processes utterances in fixed 128-frame windows, peak arena usage is a **constant 84,208 B** for any utterance length (2 s to 30 s+). If internal SRAM is below 84 KiB, layers gracefully spill to scalar C or (when `CONFIG_SPIRAM=y`) retry in a 128 KiB PSRAM arena.

### On-device measurements

Measured on a Waveshare ESP32-S3-Touch-LCD-1.85C V2 (240 MHz, 8 MB OPI PSRAM) running **Wi-Fi + LVGL 9.6 + 24 kHz ESP-GMF `esp_audio_render` Mixer** concurrently (`~186 KiB free / ~98 KiB largest contiguous internal block`):

| Utterance | Audio | CPU time | RTF | G2P | Core & RAM |
| --- | ---: | ---: | ---: | ---: | --- |
| `"It is 11 25"` *(eSpeak NG)* | 1.90 s | 0.51 s | **0.27×** | 3 ms | 240 MHz, 2-core, SRAM |

---

## Comparison with Other Embedded Ports in This Repo

| Port | Ecosystem | Synthesis | G2P Backend | Audio Output | Packaging |
| --- | --- | --- | --- | --- | --- |
| **`esp_idf/`** *(this component)* | Native ESP-IDF 5.5+/6.x | Windowed `en_us_e12nano`, **2-core** PIE SIMD (`.S`) | **Kconfig**: eSpeak NG (512 KiB SPIFFS) or `nano_lex_g2p` (Apache-2.0) | Agnostic (`PcmSink` callback) | Managed Component (`idf_component.yml`) |
| `esphome/` | ESPHome / Home Assistant | Windowed `en_us_e12nano`, single-core inline-asm `.c` | `nano_lex_g2p` (1.5 MiB flash, Apache-2.0) | Hardcoded MAX98357A I2S | ESPHome external component (flat layout) |
| `mcu/ports/esp32s3/` | Standalone demo / raw kernels | Older 22 kHz `fsd` (`firmware/`) or raw Tier-V kernels | Manual eSpeak NG setup | LEDC-PWM to LM386 (`firmware/`) | Standalone app / manual vendoring |
| `arduino/` | Arduino / PlatformIO | `en_us_e12nano` / `snt_tiny` | Host / precomputed IDs | Arduino I2S / callback | Arduino library |

---

## License

The inference runtime (`snt_nano.c`) and Xtensa PIE SIMD kernels (`arduino/src/snt_*`) are **MIT** (see [`../LICENSE.MIT`](../LICENSE.MIT)). `nano_lex_g2p` and its misaki pronunciation dictionaries are **Apache-2.0**. When `CONFIG_SANOTTS_G2P_ESPEAK=y` (default), firmware linking `espeak_ng` is governed by **GPL-3.0-or-later** (see [`../LICENSE`](../LICENSE)).
