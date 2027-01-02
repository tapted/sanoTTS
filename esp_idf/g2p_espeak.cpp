#include "g2p.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_spiffs.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <string>

extern "C" {
#include "espeak-ng/espeak_ng.h"
#include "espeak-ng/speak_lib.h"
#include "nano_q8_meta.h"
}

namespace sanotts::detail {
namespace {

constexpr char TAG[] = "sanotts";

// eSpeak MakePhonemeList uses ~47 KiB of stack; run G2P in a short-lived static task whose
// internal-SRAM stack is freed synchronously before allocating the internal-SRAM synthesis arena.
constexpr size_t kG2pStackBytes = 56 * 1024;
constexpr size_t kG2pFallbackStackBytes = 48 * 1024;

bool g_espeak_ready = false;

// Frozen 62-symbol Kokoro / Trellis-RIFT vocabulary (matches pypkg/sanotts/nano_frontend.py).
// Sorted by Unicode codepoint for binary search.
struct CpEntry {
  uint32_t cp;
  uint8_t id;
};

constexpr std::array<CpEntry, 59> kVocab = {{
    {0x0020, 3},   // ' '
    {0x0021, 4},   // '!'
    {0x0022, 5},   // '"'
    {0x0028, 6},   // '('
    {0x0029, 7},   // ')'
    {0x002C, 8},   // ','
    {0x002E, 9},   // '.'
    {0x003A, 10},  // ':'
    {0x003B, 11},  // ';'
    {0x003F, 12},  // '?'
    {0x0041, 13},  // 'A'
    {0x0049, 14},  // 'I'
    {0x004F, 15},  // 'O'
    {0x0054, 16},  // 'T'
    {0x0057, 17},  // 'W'
    {0x0059, 18},  // 'Y'
    {0x0062, 19},  // 'b'
    {0x0064, 20},  // 'd'
    {0x0066, 21},  // 'f'
    {0x0068, 22},  // 'h'
    {0x0069, 23},  // 'i'
    {0x006A, 24},  // 'j'
    {0x006B, 25},  // 'k'
    {0x006C, 26},  // 'l'
    {0x006D, 27},  // 'm'
    {0x006E, 28},  // 'n'
    {0x0070, 29},  // 'p'
    {0x0073, 30},  // 's'
    {0x0074, 31},  // 't'
    {0x0075, 32},  // 'u'
    {0x0076, 33},  // 'v'
    {0x0077, 34},  // 'w'
    {0x007A, 35},  // 'z'
    {0x00E6, 36},  // 'æ'
    {0x00F0, 37},  // 'ð'
    {0x014B, 38},  // 'ŋ'
    {0x0250, 39},  // 'ɐ'
    {0x0251, 40},  // 'ɑ'
    {0x0254, 41},  // 'ɔ'
    {0x0259, 42},  // 'ə'
    {0x025B, 43},  // 'ɛ'
    {0x025C, 44},  // 'ɜ'
    {0x0261, 45},  // 'ɡ'
    {0x026A, 46},  // 'ɪ'
    {0x0279, 47},  // 'ɹ'
    {0x0283, 48},  // 'ʃ'
    {0x028A, 49},  // 'ʊ'
    {0x028C, 50},  // 'ʌ'
    {0x0292, 51},  // 'ʒ'
    {0x02A4, 52},  // 'ʤ'
    {0x02A7, 53},  // 'ʧ'
    {0x02C8, 54},  // 'ˈ'
    {0x02CC, 55},  // 'ˌ'
    {0x03B8, 56},  // 'θ'
    {0x1D4A, 57},  // 'ᵊ'
    {0x1D7B, 58},  // 'ᵻ'
    {0x2014, 59},  // '—'
    {0x201C, 60},  // '“'
    {0x201D, 61},  // '”'
}};

int lookup_vocab(uint32_t cp) {
  auto it = std::lower_bound(kVocab.begin(), kVocab.end(), cp,
                             [](const CpEntry& e, uint32_t v) { return e.cp < v; });
  return (it != kVocab.end() && it->cp == cp) ? static_cast<int>(it->id) : -1;
}

void replace_all(std::string& s, const char* needle, const char* repl) {
  const size_t nlen = std::strlen(needle);
  const size_t rlen = std::strlen(repl);
  if (nlen == 0) return;
  size_t pos = 0;
  while ((pos = s.find(needle, pos)) != std::string::npos) {
    s.replace(pos, nlen, repl, rlen);
    pos += rlen;
  }
}

// Reproduces misaki EspeakFallback.E2M + apply_e2m() from pypkg/sanotts/nano_frontend.py.
void apply_e2m(std::string& ps) {
  // Normalize espeak default tie (U+0361) to '^' if present.
  replace_all(ps, "\xCD\xA1", "^");
  // Collapse underscores from espeak word/clause markers.
  replace_all(ps, "__", "_");
  replace_all(ps, "_ ", " ");
  replace_all(ps, "_", "");

  struct Rule {
    const char* from;
    const char* to;
  };
  static constexpr Rule kE2m[] = {
      {"\xCA\x94\xCB\x8Cn\xCC\xA9", "\xCA\x94n"},  // ʔˌn̩ -> ʔn
      {"\xCA\x94n\xCC\xA9", "\xCA\x94n"},          // ʔn̩ -> ʔn
      {"a^\xC9\xAA", "I"},                          // a^ɪ -> I
      {"a^\xCA\x8A", "W"},                          // a^ʊ -> W
      {"d^\xCA\x92", "\xCA\xA4"},                   // d^ʒ -> ʤ
      {"e^\xC9\xAA", "A"},                          // e^ɪ -> A
      {"t^\xCA\x83", "\xCA\xA7"},                   // t^ʃ -> ʧ
      {"\xC9\x94^\xC9\xAA", "Y"},                   // ɔ^ɪ -> Y
      {"\xC9\x99^l", "\xE1\xB5\x8Al"},              // ə^l -> ᵊl
      {"\xCA\xB2o", "jo"},                          // ʲo -> jo
      {"\xCA\xB2\xC9\x99", "j\xC9\x99"},            // ʲə -> jə
      {"e", "A"},
      {"\xCA\xB2", ""},                             // ʲ -> ""
      {"\xC9\x9A", "\xC9\x99\xC9\xB9"},             // ɚ -> əɹ
      {"r", "\xC9\xB9"},                            // r -> ɹ
      {"x", "k"},
      {"\xC3\xA7", "k"},                            // ç -> k
      {"\xC9\x90", "\xC9\x99"},                     // ɐ -> ə
      {"\xC9\xAC", "l"},                            // ɬ -> l
      {"\xCC\x83", ""},                             // combining tilde -> ""
  };
  for (const auto& r : kE2m) {
    replace_all(ps, r.from, r.to);
  }

  // (\S) + U+0329 (syllabic, \xCC\xA9) -> ᵊ\1 (U+1D4A, \xE1\xB5\x8A)
  static constexpr const char kSyllabic[] = "\xCC\xA9";
  static constexpr const char kSchwaSup[] = "\xE1\xB5\x8A";
  size_t pos = 0;
  while ((pos = ps.find(kSyllabic, pos)) != std::string::npos) {
    if (pos > 0 && ps[pos - 1] != ' ' && ps[pos - 1] != '\t') {
      // Find start of preceding UTF-8 codepoint.
      size_t prev = pos - 1;
      while (prev > 0 && (static_cast<uint8_t>(ps[prev]) & 0xC0) == 0x80) --prev;
      ps.erase(pos, 2);
      ps.insert(prev, kSchwaSup);
      pos = prev + 3;
    } else {
      ps.erase(pos, 2);
    }
  }

  replace_all(ps, "o^\xCA\x8A", "O");                                // o^ʊ -> O
  replace_all(ps, "\xC9\x9C\xCB\x90\xC9\xB9", "\xC9\x9C\xC9\xB9");   // ɜːɹ -> ɜɹ
  replace_all(ps, "\xC9\x9C\xCB\x90", "\xC9\x9C\xC9\xB9");           // ɜː -> ɜɹ
  replace_all(ps, "\xC9\xAA\xC9\x99", "i\xC9\x99");                  // ɪə -> iə
  replace_all(ps, "\xCB\x90", "");                                   // ː -> ""
  replace_all(ps, "o", "\xC9\x94");                                  // o -> ɔ
  replace_all(ps, "\xC9\xBE", "T");                                  // ɾ -> T
  replace_all(ps, "\xCA\x94", "t");                                  // ʔ -> t
  replace_all(ps, "^", "");
}

esp_err_t ensure_espeak_init() {
  if (g_espeak_ready) return ESP_OK;

  esp_vfs_spiffs_conf_t conf = {
      .base_path = "/espeak",
      .partition_label = "espeak",
      .max_files = 6,
      .format_if_mount_failed = false,
  };
  esp_err_t err = esp_vfs_spiffs_register(&conf);
  if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
    ESP_LOGE(TAG, "Failed to mount espeak SPIFFS partition: %s", esp_err_to_name(err));
    return err;
  }

  espeak_ng_InitializePath("/espeak");
  espeak_ng_ERROR_CONTEXT ctx = nullptr;
  espeak_ng_STATUS st = espeak_ng_Initialize(&ctx);
  if (st != ENS_OK) {
    ESP_LOGE(TAG, "espeak_ng_Initialize failed (0x%x)", static_cast<unsigned>(st));
    return ESP_FAIL;
  }
  st = espeak_ng_SetVoiceByName("en-us");
  if (st != ENS_OK) {
    ESP_LOGE(TAG, "espeak_ng_SetVoiceByName(en-us) failed (0x%x)", static_cast<unsigned>(st));
    return ESP_FAIL;
  }
  g_espeak_ready = true;
  ESP_LOGI(TAG, "eSpeak NG initialized (voice=en-us)");
  return ESP_OK;
}

bool text_to_kokoro_ids(const char* text, std::vector<int32_t>& ids) {
  ids.clear();
  if (!text || !*text) return false;

  std::string ipa;
  ipa.reserve(256);

  const void* tp = text;
  const int phoneme_mode = espeakPHONEMES_IPA | espeakPHONEMES_TIE | (static_cast<int>('^') << 8);
  int guard = 0;
  while (tp && *static_cast<const char*>(tp) && guard++ < 128) {
    const char* p0 = static_cast<const char*>(tp);
    const char* ph = espeak_TextToPhonemes(&tp, espeakCHARS_UTF8, phoneme_mode);
    const char* p1 = tp ? static_cast<const char*>(tp) : p0 + std::strlen(p0);
    if (ph && *ph) {
      // Strip parenthesized language-switch tags like "(en)".
      bool in_paren = false;
      for (const char* c = ph; *c; ++c) {
        if (*c == '(') {
          in_paren = true;
          continue;
        }
        if (*c == ')') {
          in_paren = false;
          continue;
        }
        if (!in_paren) ipa.push_back(*c);
      }
    }
    // Re-attach clause-ending punctuation so prosody/pauses match nano_frontend.
    char tc = 0;
    for (const char* q = p1 - 1; q >= p0; --q) {
      const char c = *q;
      if (c == '.' || c == ',' || c == '?' || c == '!' || c == ':' || c == ';') {
        tc = c;
        break;
      }
      if (c != ' ' && c != '\t' && c != '\n' && c != '\r' && c != '-') break;
    }
    if (tc) {
      ipa.push_back(tc);
    }
    if (tp && *static_cast<const char*>(tp)) {
      ipa.push_back(' ');
    }
  }

  apply_e2m(ipa);

  ids.push_back(1);  // <bos>
  const char* p = ipa.c_str();
  while (*p && ids.size() + 1 < NANO_DUR_MAX_TOKENS) {
    uint32_t cp = 0;
    const uint8_t c = static_cast<uint8_t>(*p);
    if (c < 0x80) {
      cp = c;
      p += 1;
    } else if ((c >> 5) == 6 && p[1]) {
      cp = ((c & 0x1FU) << 6) | (static_cast<uint8_t>(p[1]) & 0x3FU);
      p += 2;
    } else if ((c >> 4) == 14 && p[1] && p[2]) {
      cp = ((c & 0x0FU) << 12) | ((static_cast<uint8_t>(p[1]) & 0x3FU) << 6) |
           (static_cast<uint8_t>(p[2]) & 0x3FU);
      p += 3;
    } else if ((c >> 3) == 30 && p[1] && p[2] && p[3]) {
      cp = ((c & 0x07U) << 18) | ((static_cast<uint8_t>(p[1]) & 0x3FU) << 12) |
           ((static_cast<uint8_t>(p[2]) & 0x3FU) << 6) | (static_cast<uint8_t>(p[3]) & 0x3FU);
      p += 4;
    } else {
      ++p;
      continue;
    }
    const int id = lookup_vocab(cp);
    if (id >= 0) ids.push_back(static_cast<int32_t>(id));
  }
  ids.push_back(2);  // <eos>
  return ids.size() > 2;
}

struct G2pJob {
  const char* text = nullptr;
  std::vector<int32_t>* ids = nullptr;
  SemaphoreHandle_t done_sem = nullptr;
  esp_err_t result = ESP_FAIL;
  UBaseType_t stack_hwm = 0;
};

void g2p_worker(void* arg) {
  auto* job = static_cast<G2pJob*>(arg);
  if (esp_err_t err = ensure_espeak_init(); err != ESP_OK) {
    job->result = err;
  } else if (!text_to_kokoro_ids(job->text, *job->ids)) {
    ESP_LOGW(TAG, "G2P produced no valid tokens for \"%s\"", job->text ? job->text : "");
    job->result = ESP_ERR_INVALID_ARG;
  } else {
    job->result = ESP_OK;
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
