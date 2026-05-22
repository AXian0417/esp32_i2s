// SPDX-License-Identifier: MIT
/**
 * @file esp32_i2s.c
 * @author A Xian (axian0417@gmail.com)
 *
 * @brief I2S driver wrapper for ESP32
 * @details Implements functions to initialize, reconfigure, and write PCM data to I2S on ESP32 using ringbuffers.
 *
 * @copyright Copyright (c) 2026 A Xian
 *
 */

#include "esp32_i2s.h"
#include "esp_log.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/ringbuf.h"
#include <stdlib.h>

enum 
{
    PROCESSING,    /* buffer is receiving and releasing */
    PREFETCHING,   /* buffer is prefetching and I2S is waiting */
    DROPPING       /* buffer is full and I2S is consuming */
};

static const char *TAG = "[i2s]";

typedef struct 
{
    i2s_port_t port;
    i2s_role_t role;
    int bck_io;
    int ws_io;
    int data_out_io;
    int data_in_io; 
    uint32_t sample_rate;
    uint32_t ringbuf_size;
    uint32_t ringbuf_prefetch;
} i2s_config_t;

struct i2s_ctx_t 
{
    uint8_t buffer_status;
    i2s_chan_handle_t tx_ch;
    TaskHandle_t task_handle;
    RingbufHandle_t buffer;
    SemaphoreHandle_t write_lock;
    i2s_config_t config;
};

static struct i2s_ctx_t* ctx[I2S_NUM_AUTO] = {0};

/**
 * @brief I2S task
 * 
 * @param arg 
 */
static void task(void *arg)
{
    struct i2s_ctx_t *handle = (struct i2s_ctx_t *)arg;

    uint8_t *item = NULL;
    size_t item_size = 0;
    const size_t item_size_upto = 240 * 6;
    size_t w_bytes = 0;

    while (1) 
    {
        if (handle->buffer_status == PREFETCHING) 
        {
            xSemaphoreTake(handle->write_lock, portMAX_DELAY);
        }

        item = (uint8_t *)xRingbufferReceiveUpTo(handle->buffer, &item_size, (TickType_t)pdMS_TO_TICKS(150), item_size_upto);

        if (item != NULL) 
        {
            i2s_channel_write(handle->tx_ch, item, item_size, &w_bytes, portMAX_DELAY);
            vRingbufferReturnItem(handle->buffer, (void *)item);
        } 
        else 
        {
            ESP_LOGI(TAG, "Ringbuffer I2S%d empty, suspending playback", handle->config.port);
            handle->buffer_status = PREFETCHING;
        }
    }
}

/**
 * @brief Create I2S instance
 * 
 * @param config I2S configuration
 * 
 * @return struct i2s_ctx_t* 
 */
static struct i2s_ctx_t* create_instance(const i2s_config_t *config)
{
    struct i2s_ctx_t *handle = calloc(1, sizeof(struct i2s_ctx_t));

    if (!handle) 
    {
        ESP_LOGE(TAG, "Failed to allocate memory for I2S context");
        return NULL;
    }

    handle->config = *config;
    handle->write_lock = xSemaphoreCreateBinary();
    handle->buffer = xRingbufferCreate(config->ringbuf_size, RINGBUF_TYPE_BYTEBUF);
    handle->buffer_status = PREFETCHING;

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(config->port, config->role);
    chan_cfg.auto_clear = true; 
    chan_cfg.dma_desc_num = 6;
    chan_cfg.dma_frame_num = 1023;
    
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &handle->tx_ch, NULL));

    i2s_std_config_t std_cfg = 
    {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(config->sample_rate > 0 ? config->sample_rate : 44100),
        .slot_cfg = I2S_STD_MSB_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = 
        {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = config->bck_io,
            .ws = config->ws_io,
            .dout = config->data_out_io,
            .din = config->data_in_io,
            .invert_flags = 
            {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };

    if (config->role == I2S_ROLE_MASTER) 
    {
        std_cfg.clk_cfg.clk_src = I2S_CLK_SRC_DEFAULT;
    }

    ESP_ERROR_CHECK(i2s_channel_init_std_mode(handle->tx_ch, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_enable(handle->tx_ch));
    
    char task_name[8];
    snprintf(task_name, sizeof(task_name), "i2s%d", config->port);
    xTaskCreatePinnedToCore(task, task_name, 4096, handle, configMAX_PRIORITIES - 3, &handle->task_handle, 1);

    ESP_LOGI(TAG, "I2S%d Initialized (Role=%s, BCLK=%d, WS=%d, DOUT=%d, Buf:%lu, Prefetch:%lu)", 
             config->port, config->role == I2S_ROLE_MASTER ? "Master" : "Slave", 
             config->bck_io, config->ws_io, config->data_out_io,
             config->ringbuf_size, config->ringbuf_prefetch);
             
    return handle;
}

/**
 * @brief Initialize I2S
 * 
 * @return true if success, false otherwise 
 */
bool i2s_init(void)
{
#ifdef CONFIG_I2S0_ENABLED
    i2s_config_t cfg0 = 
    {
        .port = I2S_NUM_0,
#ifdef CONFIG_I2S0_ROLE_SLAVE
        .role = I2S_ROLE_SLAVE,
#else
        .role = I2S_ROLE_MASTER,
#endif
        .bck_io = CONFIG_I2S0_BCK_IO,
        .ws_io = CONFIG_I2S0_WS_IO,
        .data_out_io = CONFIG_I2S0_DO_IO,
        .data_in_io = CONFIG_I2S0_DI_IO,
        .sample_rate = 44100,
        .ringbuf_size = CONFIG_I2S0_RINGBUF_SIZE_KB * 1024,
        .ringbuf_prefetch = CONFIG_I2S0_RINGBUF_PREFETCH_KB * 1024
    };
    ctx[I2S_NUM_0] = create_instance(&cfg0);
#endif

#ifdef CONFIG_I2S1_ENABLED
    i2s_config_t cfg1 = 
    {
        .port = I2S_NUM_1,
#ifdef CONFIG_I2S1_ROLE_SLAVE
        .role = I2S_ROLE_SLAVE,
#else
        .role = I2S_ROLE_MASTER,
#endif
        .bck_io = CONFIG_I2S1_BCK_IO,
        .ws_io = CONFIG_I2S1_WS_IO,
        .data_out_io = CONFIG_I2S1_DO_IO,
        .data_in_io = CONFIG_I2S1_DI_IO,
        .sample_rate = 44100,
        .ringbuf_size = CONFIG_I2S1_RINGBUF_SIZE_KB * 1024,
        .ringbuf_prefetch = CONFIG_I2S1_RINGBUF_PREFETCH_KB * 1024
    };
    ctx[I2S_NUM_1] = create_instance(&cfg1);
#endif

    return true;
}

/**
 * @brief Set I2S sample rate
 * 
 * @param port I2S port
 * @param sample_rate Sample rate
 */
void i2s_set_sample_rate(i2s_port_t port, uint32_t sample_rate)
{
    if ((port >= I2S_NUM_AUTO) || !ctx[port]) 
    {
        return;
    }

    struct i2s_ctx_t *handle = ctx[port];
    
    ESP_LOGI(TAG, "I2S%d Reconfiguring Sample Rate to: %lu Hz", handle->config.port, sample_rate);
    
    i2s_channel_disable(handle->tx_ch);
    i2s_std_clk_config_t clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate);
    if (handle->config.role == I2S_ROLE_MASTER) 
    {
        clk_cfg.clk_src = I2S_CLK_SRC_DEFAULT; 
    }
    ESP_ERROR_CHECK(i2s_channel_reconfig_std_clock(handle->tx_ch, &clk_cfg));
    i2s_channel_enable(handle->tx_ch);
}

/**
 * @brief Write PCM data to I2S
 * 
 * @param port I2S port
 * @param data PCM data
 * @param len Data length
 */
void i2s_write_pcm(i2s_port_t port, const uint8_t *data, size_t len)
{
    if ((port >= I2S_NUM_AUTO) || !ctx[port]) 
    {
        return;
    }
    
    struct i2s_ctx_t *handle = ctx[port];

    size_t item_size = 0;
    BaseType_t done = pdFALSE;

    if (handle->buffer_status == DROPPING) 
    {
        vRingbufferGetInfo(handle->buffer, NULL, NULL, NULL, NULL, &item_size);
        if (item_size <= handle->config.ringbuf_prefetch) 
        {
            ESP_LOGW(TAG, "Ringbuffer I2S%d back to normal, changed: PROCESSING", handle->config.port);
            handle->buffer_status = PROCESSING;
        }
        return; 
    }

    done = xRingbufferSend(handle->buffer, (void *)data, len, (TickType_t)0);

    if (!done) 
    {
        ESP_LOGE(TAG, "Ringbuffer I2S%d overflowed! Wait for draining (DROPPING)", handle->config.port);
        handle->buffer_status = DROPPING;
    }

    if (handle->buffer_status == PREFETCHING) 
    {
        vRingbufferGetInfo(handle->buffer, NULL, NULL, NULL, NULL, &item_size);

        if (item_size >= handle->config.ringbuf_prefetch) 
        {
            handle->buffer_status = PROCESSING;
            xSemaphoreGive(handle->write_lock);
        }
    }
}
