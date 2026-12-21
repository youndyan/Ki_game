##
# @file CMakeLists.txt
# @brief Ki-board game console + cloud provisioning + voice-to-text.
#

set(APP_PATH ${CMAKE_CURRENT_LIST_DIR})

aux_source_directory(${APP_PATH}/src APP_SRCS)

add_library(${EXAMPLE_LIB})
target_sources(${EXAMPLE_LIB}
    PRIVATE
        ${APP_SRCS}
)
target_include_directories(${EXAMPLE_LIB}
    PRIVATE
        ${APP_PATH}/include
)
target_compile_definitions(${EXAMPLE_LIB}
    PRIVATE
        ENABLE_COMP_AI_PRESENT_MODE=1
        ENABLE_COMP_AI_MODE_HOLD=1
        ENABLE_COMP_AI_AUDIO=1
        TAL_BLE_SERVICE_VERSION=3
        TY_HS_BLE_SM_LEGACY=1
        TY_HS_BLE_SM_BONDING=0
        TY_HS_BLE_SM_MITM=0
        TY_HS_BLE_SM_OUR_KEY_DIST=0
        TY_HS_BLE_SM_THEIR_KEY_DIST=0
)

# AI components (cloud ASR / HOLD mode)
set(AI_AUDIO_USE_REAL_PLAYER 1)
add_subdirectory(${TOP_SOURCE_DIR}/apps/tuya.ai/ai_components ${CMAKE_BINARY_DIR}/ai_components_ki_game)
target_include_directories(${EXAMPLE_LIB} PRIVATE
    ${TOP_SOURCE_DIR}/apps/tuya.ai/ai_components
    ${TOP_SOURCE_DIR}/apps/tuya.ai/ai_components/ai_audio/include
    ${TOP_SOURCE_DIR}/apps/tuya.ai/ai_components/ai_main/include
    ${TOP_SOURCE_DIR}/apps/tuya.ai/ai_components/ai_mode/include
    ${TOP_SOURCE_DIR}/apps/tuya.ai/ai_components/ai_agent/include
    ${TOP_SOURCE_DIR}/apps/tuya.ai/ai_components/utility/include
    ${TOP_SOURCE_DIR}/apps/tuya.ai/ai_components/ai_protocol/include
    ${TOP_SOURCE_DIR}/src/audio_player/include
    ${TOP_SOURCE_DIR}/src/tuya_ai_service/svc_ai_agent/include
    ${TOP_SOURCE_DIR}/src/tal_bluetooth/nimble/include
    ${TOP_SOURCE_DIR}/src/tal_bluetooth/nimble/host
    ${TOP_SOURCE_DIR}/src/tuya_cloud_service/cloud
)
