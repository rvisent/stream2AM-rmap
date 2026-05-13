idf_component_register(
    SRCS "led_control.c" "decoder_task.c" "icecast_task.c" "process_audio.c" "main.c"
    INCLUDE_DIRS "."
    REQUIRES driver nvs_flash esp_wifi esp_http_client esp_ringbuf esp-tls mbedtls esp_timer espressif__esp_audio_codec led_strip
	PRIV_REQUIRES esp_driver_i2s esp_driver_gpio
)

# Check if credentials.h exists
if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/credentials.h")
    message(FATAL_ERROR
        "\n"
        "========================================\n"
        "ERROR: credentials.h not found!\n"
        "========================================\n"
        "Please copy credentials.h.example to credentials.h and edit with your WiFi credentials:\n"
        "  cp main/credentials.h.example main/credentials.h\n"
        "Then edit main/credentials.h with your network details.\n"
        "========================================\n"
    )
endif()