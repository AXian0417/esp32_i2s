idf_component_register(SRCS "esp32_i2s.c"
                       INCLUDE_DIRS "."
                       REQUIRES "esp_ringbuf" "driver" "freertos")
