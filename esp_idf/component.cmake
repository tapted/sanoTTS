set(SANOTTS_ROOT "${COMPONENT_DIR}")
set(VOICE_DIR "${SANOTTS_ROOT}/mcu/test/fixtures/en_us_e12nano")
set(VOICE_META_DIR "${SANOTTS_ROOT}/mcu/models/en_us_e12nano")

idf_component_register(
    SRCS
        "${SANOTTS_ROOT}/mcu/src/snt_nano.c"
        "${SANOTTS_ROOT}/arduino/src/snt_kernels_esp32s3.c"
        "${SANOTTS_ROOT}/arduino/src/snt_matvec_esp32s3.S"
        "${CMAKE_CURRENT_LIST_DIR}/snt_port_esp32s3.c"
        "${CMAKE_CURRENT_LIST_DIR}/sanotts.cpp"
    INCLUDE_DIRS "${CMAKE_CURRENT_LIST_DIR}/include"
    PRIV_INCLUDE_DIRS
        "${SANOTTS_ROOT}/mcu/include"
        "${SANOTTS_ROOT}/arduino/src"
        "${VOICE_META_DIR}"
    REQUIRES esp_hw_support esp_timer spiffs espeak_ng
)

if(CMAKE_BUILD_EARLY_EXPANSION)
    return()
endif()

if(NOT CONFIG_IDF_TARGET_ESP32S3 OR NOT CONFIG_SPIRAM)
    message(FATAL_ERROR "sanotts ESP-IDF component requires ESP32-S3 with PSRAM")
endif()

set(GENERATED "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${GENERATED}")

configure_file("${CMAKE_CURRENT_LIST_DIR}/model_blobs.S.in" "${GENERATED}/model_blobs.S" @ONLY)
set_source_files_properties("${GENERATED}/model_blobs.S" PROPERTIES
    OBJECT_DEPENDS "${VOICE_DIR}/front_q8.bin;${VOICE_DIR}/model_q8.bin")
target_sources(${COMPONENT_LIB} PRIVATE "${GENERATED}/model_blobs.S")

target_compile_definitions(${COMPONENT_LIB} PRIVATE SNT_NANO_FAST_MATH)
target_compile_options(${COMPONENT_LIB} PRIVATE
    "$<$<COMPILE_LANGUAGE:C>:-std=gnu11;-O3;-Wno-unused-function;-Wno-unused-variable>")
