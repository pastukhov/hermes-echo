file(GLOB app_sources "*.c" "vendor/*.c")
list(REMOVE_ITEM app_sources
     "${CMAKE_CURRENT_SOURCE_DIR}/board_sticks3.c"
     "${CMAKE_CURRENT_SOURCE_DIR}/board_cores3_lite.c"
     "${CMAKE_CURRENT_SOURCE_DIR}/audio_sticks3.c"
     "${CMAKE_CURRENT_SOURCE_DIR}/audio_cores3_lite.c")

if(VOICE_BOARD_CORES3_LITE)
  list(APPEND app_sources board_cores3_lite.c audio_cores3_lite.c)
else()
  list(APPEND app_sources board_sticks3.c audio_sticks3.c)
endif()

idf_component_register(SRCS ${app_sources} REQUIRES espressif__mdns esp_codec_dev esphome__wireguard)

if(VOICE_BOARD_CORES3_LITE)
  target_compile_definitions(${COMPONENT_LIB} PRIVATE VOICE_BOARD_CORES3_LITE)
endif()

# Upstream defaults to one AllowedIPs slot, consumed by its own-address /32.
# Reserve another slot for our configured VPN subnet or full-tunnel route.
idf_component_get_property(wireguard_lib esphome__wireguard COMPONENT_LIB)
target_compile_definitions(${wireguard_lib} PUBLIC CONFIG_WIREGUARD_MAX_SRC_IPS=2)
