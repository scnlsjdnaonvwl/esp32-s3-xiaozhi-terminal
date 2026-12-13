idf_component_register(
    SRCS "mail_bridge.c" "baseboard_io.c" "voice_input.c" "voice_upload_guard.c" "dialog_guard.c" "mic_dsp.c" "wake_voice.c" "wake_session.c" "wake_model_guard.c" "wake_afe_guard.c" "wake_listen_gate.c" "crash_diagnostics.c" "voice_gate.c" "speaker_output.c" "speaker_pcm.c" "audio_wire.c" "camera_preview.c" "camera_pixels.c" "camera_snapshot_plan.c" "camera_vision.c" "tft_demo.c" "tft_ui.c" "chat_text.c" "xiaozhi_chat.c" "device_mcp.c" "local_speech.c" "main.c" "rgb_control.c" "rgb_effect.c"
    INCLUDE_DIRS "."
    # Shared native JPEG encoder for vision and email attachments.
    PRIV_REQUIRES esp_driver_gpio esp_driver_rmt esp_driver_spi esp_timer esp_system lwip
        freertos nvs_flash esp_wifi esp_netif esp_event esp_http_server
        cjson esp_websocket_client esp_http_client mbedtls esp_app_format spi_flash
        local_chinese_tts esp_audio_codec esp_partition esp_driver_i2s esp_driver_i2c
        usb usb_host_uvc esp_jpeg esp_new_jpeg esp-sr espcoredump
    EMBED_TXTFILES "index.html" "chat.html"
    EMBED_FILES "wqy12.bin"
)
target_sources(${COMPONENT_LIB} PRIVATE "camera_jpeg.c")
