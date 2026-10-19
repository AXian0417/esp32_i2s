idf_component_register(SRCS "esp32_i2s.c"
                       INCLUDE_DIRS "."
                       REQUIRES "esp_ringbuf" "esp_driver_i2s" "freertos")
