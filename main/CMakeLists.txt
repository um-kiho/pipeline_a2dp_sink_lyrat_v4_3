# Do not use list(APPEND) on an empty COMPONENT_REQUIRES — it would drop bt and break esp_bt.h.
set(COMPONENT_REQUIRES
    audio_flash_tone
    bluetooth_service
    audio_stream
    audio_pipeline
    audio_hal
    audio_board
    esp_peripherals
    input_key_service
    nvs_flash
)

set(COMPONENT_SRCS "play_bt_music_example.c")
set(COMPONENT_ADD_INCLUDEDIRS .)

register_component()
