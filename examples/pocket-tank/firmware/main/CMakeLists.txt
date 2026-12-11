# Fixed MaTouch board: GT911 is read by touch_port_ft3168.c's P4 path.
idf_component_register(
    SRCS main.c director.c brightness.c batlog.c codec_port.c advisor_llm_esp.c
         battery_port_axp2101.c imu_port_qmi8658.c model_trailer.c link_dev.c
         blackbox_p4.c net_port_stub.c link_port_stub.c offline_mode.c
         display_port_jd9365.c touch_port_ft3168.c audio_port_es8311.c
    INCLUDE_DIRS "."
    REQUIRES tankcore llm esp_partition spi_flash esp_timer esp_driver_spi
             esp_driver_i2c esp_driver_i2s esp_driver_gpio esp_driver_usb_serial_jtag
             esp_lcd nvs_flash esp_app_format esp_driver_ppa esp_driver_ledc
             esp_driver_uart esp_mm mbedtls fatfs sdmmc esp_driver_sdspi
    EMBED_FILES "tokenizer.bin" "../../assets/sounds/sounds.bin"
)
target_link_libraries(${COMPONENT_LIB} INTERFACE "-u pt_board_marker")
set_source_files_properties(director.c batlog.c link_dev.c blackbox_p4.c PROPERTIES COMPILE_OPTIONS "-Os")
