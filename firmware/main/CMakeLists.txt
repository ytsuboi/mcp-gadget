# ボードごとのファイル（Kconfig の MGD_BOARD。firmware/README.md）
if(CONFIG_MGD_BOARD_E1001)
  set(BOARD_SRCS "board_e100x.c" "epd_uc8179.c")
elseif(CONFIG_MGD_BOARD_E1002)
  set(BOARD_SRCS "board_e100x.c" "epd_spectra6.c")
else()
  set(BOARD_SRCS "board_sticky.c")
endif()

idf_component_register(
  SRCS "app_main.cpp" "console.c" "link.c" "net.c" "recorder.c" "screen.cpp" "settings.c"
       "ui/ui.cpp" "ui/ui_pages.cpp"
       "fonts/cjk_font.cpp"
       ${BOARD_SRCS}
  INCLUDE_DIRS "."
  PRIV_INCLUDE_DIRS "fonts" "ui"
  EMBED_FILES "fonts/noto_cjk_24.bin"
  REQUIRES freeink-sdk esp_driver_gpio esp_driver_i2c esp_http_client esp_wifi nvs_flash esp_event
           esp_netif esp_timer esp_rom mbedtls esp_websocket_client cjson esp_lcd_touch_gt911 esp_lcd
           esp_pm esp_hw_support esp_driver_uart esp_driver_i2s esp_driver_spi esp_adc esp_driver_ledc)
