#ifndef _esp32_i2s_h_
#define _esp32_i2s_h_

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "driver/i2s_std.h"

esp_err_t i2s_init(void);
esp_err_t i2s_set_format(int port, uint32_t sample_rate, uint8_t channels);
esp_err_t i2s_write_pcm(int port, const uint8_t* data, size_t len);
esp_err_t i2s_set_volume(int port, uint8_t percent);

#endif
