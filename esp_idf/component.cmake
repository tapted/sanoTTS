set(SANOTTS_ROOT "${COMPONENT_DIR}")
set(VOICE_DIR "${SANOTTS_ROOT}/mcu/test/fixtures/en_us_e12nano")
set(VOICE_META_DIR "${SANOTTS_ROOT}/mcu/models/en_us_e12nano")

# Shared C99 synthesis and G2P sources reused directly without duplication.
# TODO(upstream): Promote windowed snt_nano.c into mcu/src/ and nano_lex_g2p + nano_g2p
# into mcu/g2p/ so esp_idf/, esphome/, and arduino/ share one canonical directory layout.
set(SHARED_SYNTH_DIR "${SANOTTS_ROOT}/esphome/components/sanotts")
set(SHARED_NANO_LEX_DIR "${SANOTTS_ROOT}/esphome/components/sanotts")
set(SHARED_ESPEAK_G2P_DIR "${SANOTTS_ROOT}/esphome/g2p/idf/espeak_ng")

# Use the windowed NANO_FRAME_CHUNK snt_nano.c (constant 84,208 B arena for any utterance length).
set(_sanotts_srcs
    "${SHARED_SYNTH_DIR}/snt_nano.c"
    "${SANOTTS_ROOT}/arduino/src/snt_kernels_esp32s3.c"
    "${SANOTTS_ROOT}/arduino/src/snt_matvec_esp32s3.S"
    "${CMAKE_CURRENT_LIST_DIR}/snt_port_esp32s3.c"
    "${CMAKE_CURRENT_LIST_DIR}/sanotts.cpp"
)

set(_sanotts_priv_inc
    "${SANOTTS_ROOT}/mcu/include"
    "${SANOTTS_ROOT}/arduino/src"
    "${VOICE_META_DIR}"
)

if(CONFIG_SANOTTS_G2P_NANO_LEX)
    list(APPEND _sanotts_srcs
        "${CMAKE_CURRENT_LIST_DIR}/g2p_nano_lex.cpp"
        "${SHARED_NANO_LEX_DIR}/nano_lex_g2p.c"
        "${SHARED_NANO_LEX_DIR}/nano_lex_tables.c"
    )
    list(APPEND _sanotts_priv_inc "${SHARED_NANO_LEX_DIR}")
else()
    list(APPEND _sanotts_srcs
        "${CMAKE_CURRENT_LIST_DIR}/g2p_espeak.cpp"
        "${SHARED_ESPEAK_G2P_DIR}/nano_g2p.c"
    )
endif()

set(_sanotts_ldfragments)
if(CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY)
    set(_sanotts_ldfragments LDFRAGMENTS "${CMAKE_CURRENT_LIST_DIR}/linker.lf")
endif()

idf_component_register(
    SRCS ${_sanotts_srcs}
    INCLUDE_DIRS "${CMAKE_CURRENT_LIST_DIR}/include"
    PRIV_INCLUDE_DIRS ${_sanotts_priv_inc}
    REQUIRES esp_hw_support esp_timer spiffs espeak_ng
    ${_sanotts_ldfragments}
)

if(CMAKE_BUILD_EARLY_EXPANSION)
    return()
endif()

if(NOT CONFIG_IDF_TARGET_ESP32S3)
    message(FATAL_ERROR "sanotts ESP-IDF component requires ESP32-S3 (Xtensa LX7 PIE SIMD)")
endif()

if(NOT CONFIG_SANOTTS_G2P_NANO_LEX AND NOT CONFIG_SPIRAM)
    message(FATAL_ERROR "sanotts eSpeak NG G2P backend requires PSRAM (or select CONFIG_SANOTTS_G2P_NANO_LEX)")
endif()

# Append SHARED_ESPEAK_G2P_DIR AFTER REQUIRES so managed_components/espeak_ng's headers
# take precedence over the vendored headers in esphome/g2p/idf/espeak_ng/include/.
if(NOT CONFIG_SANOTTS_G2P_NANO_LEX)
    target_include_directories(${COMPONENT_LIB} AFTER PRIVATE
        "${SHARED_ESPEAK_G2P_DIR}/include"
        "${SHARED_ESPEAK_G2P_DIR}"
    )
endif()

set(GENERATED "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${GENERATED}")

configure_file("${CMAKE_CURRENT_LIST_DIR}/model_blobs.S.in" "${GENERATED}/model_blobs.S" @ONLY)
set_source_files_properties("${GENERATED}/model_blobs.S" PROPERTIES
    OBJECT_DEPENDS "${VOICE_DIR}/front_q8.bin;${VOICE_DIR}/model_q8.bin")
target_sources(${COMPONENT_LIB} PRIVATE "${GENERATED}/model_blobs.S")

target_compile_definitions(${COMPONENT_LIB} PRIVATE SNT_NANO_FAST_MATH)
if(CONFIG_SANOTTS_G2P_NANO_LEX)
    if(CONFIG_SANOTTS_NANO_LEX_WITH_SILVER)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE NANO_LEX_WITH_SILVER=1)
    else()
        target_compile_definitions(${COMPONENT_LIB} PRIVATE NANO_LEX_WITH_SILVER=0)
    endif()
endif()

target_compile_options(${COMPONENT_LIB} PRIVATE
    "$<$<COMPILE_LANGUAGE:C>:-std=gnu11;-O3;-Wno-unused-function;-Wno-unused-variable>")
