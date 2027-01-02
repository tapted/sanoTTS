#pragma once

#include <cstdint>
#include <esp_err.h>
#include <freertos/FreeRTOS.h>
#include <vector>

namespace sanotts::detail {

// Converts English UTF-8 text into dense en_us_e12nano phoneme IDs (<bos> ... <eos>).
// Implemented by g2p_espeak.cpp or g2p_nano_lex.cpp depending on CONFIG_SANOTTS_G2P_BACKEND.
esp_err_t run_g2p(const char* text, std::vector<int32_t>& ids, UBaseType_t& out_hwm);

}  // namespace sanotts::detail
