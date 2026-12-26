idf_component_register(SRCS "main.c" INCLUDE_DIRS "."
    REQUIRES esp_partition esp_driver_usb_serial_jtag esp_adc esp_driver_gpio esp_driver_i2s esp_driver_spi fatfs sdmmc helix esp_timer)

option(BIRDBOX_USB_DEBUG "Keep USB serial awake for sensor diagnostics" OFF)
option(BIRDBOX_BENCH_PREPOWER_SD "Keep the peripheral rail on in USB bench mode" OFF)
if(BIRDBOX_USB_DEBUG)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE BIRDBOX_USB_DEBUG=1)
    if(BIRDBOX_BENCH_PREPOWER_SD)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE BIRDBOX_BENCH_PREPOWER_SD=1)
    endif()
endif()
