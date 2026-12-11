idf_component_register(
    SRCS "main.c" "board.c" "settings.c" "imu.c" "audio.c" "storage.c" "ui.c" "console.c"
    INCLUDE_DIRS "."
    REQUIRES nvs_flash esp_timer esp_ringbuf fatfs sdmmc vfs wear_levelling driver
             esp_driver_i2s esp_driver_gpio esp_driver_usb_serial_jtag esp_driver_sdspi esp_driver_sdmmc
             mbedtls esp_rom esp_psram esp_hw_support
)
