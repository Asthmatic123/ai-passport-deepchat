idf_component_register(
    SRCS "main.c"
         "demo_navigation.c"
         "ui_pixel.c"
         "ui_pixel_math.c"
         "demo_display.c"
         "demo_pixel.c"
         "pix_img.c"
         "demo_stream.c"
         "deepseek.c"
         "mem.c"
         "news_rss.c"
         "zhihu_hot.c"
         "qwen_rt.c"
         "xz_voice.c"
         "demo_button.c"
         "demo_audio.c"
         "demo_battery.c"
         "demo_radio.c"
         "demo_wifi.c"
         "demo_ble.c"
         "demo_low_power.c"
         "provision.c"
         "lv_font_yumen_bold17_bpp4.c"
         "demo_playback.c"
         "tjpgd/tjpgd.c"
    INCLUDE_DIRS "."
    EMBED_FILES "playback_frames.bin" "idle240.bin"
    REQUIRES bsp bt esp_rom esp_event esp_hw_support esp_netif esp_timer esp_wifi nvs_flash esp_http_client esp_http_server esp_partition esp-tls mqtt json mbedtls esp_app_format espressif__esp_audio_codec
)

target_link_libraries(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=esp_mbedtls_mem_calloc" "-Wl,--wrap=esp_mbedtls_mem_free")
