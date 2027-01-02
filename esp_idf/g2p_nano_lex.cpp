#include "g2p.hpp"

#include <esp_log.h>
#include <freertos/task.h>

extern "C" {
#include "nano_lex_g2p.h"
}

namespace sanotts::detail {
namespace {

constexpr char TAG[] = "sanotts";

}  // namespace

esp_err_t run_g2p(const char* text, std::vector<int32_t>& ids, UBaseType_t& out_hwm) {
  ids.resize(NANO_LEX_MAX_TOKENS);
  int n = nano_lex_g2p_text_to_ids(text, ids.data(), NANO_LEX_MAX_TOKENS);
  out_hwm = uxTaskGetStackHighWaterMark(nullptr);
  if (n == NANO_LEX_E_CAP) {
    ESP_LOGW(TAG, "nano_lex_g2p truncated utterance to %d tokens", NANO_LEX_MAX_TOKENS);
    return ESP_OK;
  }
  if (n <= 2) {
    ESP_LOGW(TAG, "nano_lex_g2p failed (%d: %s) for \"%s\"", n, nano_lex_g2p_strerror(n),
             text ? text : "");
    ids.clear();
    return ESP_ERR_INVALID_ARG;
  }
  ids.resize(static_cast<size_t>(n));
  return ESP_OK;
}

}  // namespace sanotts::detail
