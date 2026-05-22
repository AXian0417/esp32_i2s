#ifndef _esp32_i2s_h_
#define _esp32_i2s_h_

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "driver/i2s_std.h"

bool i2s_init(void);
void i2s_set_sample_rate(i2s_port_t port, uint32_t sample_rate);
void i2s_write_pcm(i2s_port_t port, const uint8_t *data, size_t len);

#endif
