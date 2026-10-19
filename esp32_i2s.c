// SPDX-License-Identifier: MIT
/**
 * @file esp32_i2s.c
 * @author A Xian (axian0417@gmail.com)
 *
 * @brief Ringbuffer-backed I2S PCM playback for ESP32 targets
 * @details Starts the I2S ports enabled in menuconfig (I2S0 / I2S1 / I2S2, standard mode with the
 *          Philips, MSB or PCM format, 16-bit, master or slave, optional MCLK) and gives each port a
 *          ringbuffer and a playback task. i2s_write_pcm() copies PCM data into the ringbuffer
 *          without blocking; the task drains it to the channel through a PREFETCHING / PROCESSING /
 *          DROPPING state machine that waits for a prefetch watermark before playing (or for the
 *          writes to stop, for a sound shorter than the watermark), goes back to prefetching when
 *          the buffer stays empty for as long as the DMA buffers last, and discards input after an
 *          overflow until the buffer drains.
 *          i2s_set_format() switches sample rate and mono / stereo at runtime and discards data
 *          buffered in the old format; i2s_set_volume() applies a logarithmic or linear software
 *          gain. Argument errors are returned as esp_err_t and only the first one is logged.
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
#include <math.h>

#if CONFIG_I2S_PORT_COUNT == 0
#error "esp32_i2s: no I2S port enabled in menuconfig (I2S Setup)"
#endif

#define SAMPLE_BYTES    (2)             /* 16-bit samples */
#define GAIN_UNITY      (1UL << 16)     /* Q16 */

_Static_assert(CONFIG_I2S_WRITE_CHUNK_BYTES % (2 * SAMPLE_BYTES) == 0, "I2S_WRITE_CHUNK_BYTES must be a multiple of 4");

enum
{
    PROCESSING,    /* buffer is receiving and releasing */
    PREFETCHING,   /* buffer is prefetching and I2S is waiting */
    DROPPING       /* buffer is full and I2S is consuming */
};

enum
{
    FORMAT_PHILIPS,
    FORMAT_MSB,
    FORMAT_PCM
};

static const char* TAG = "[i2s]";

typedef struct
{
    int port;
    i2s_role_t role;
    uint8_t format;
    int mclk_io;
    uint32_t mclk_multiple;
    int bck_io;
    int ws_io;
    int data_out_io;
    uint32_t sample_rate;
    uint32_t ringbuf_size;
    uint32_t ringbuf_prefetch;
} i2s_config_t;

struct i2s_ctx_t
{
    volatile uint8_t buffer_status;
    i2s_chan_handle_t tx_ch;
    TaskHandle_t task_handle;          /* notified by i2s_write_pcm() while prefetching */
    RingbufHandle_t buffer;
    SemaphoreHandle_t channel_lock;    /* serializes channel writes with format changes */
    _Atomic TickType_t drain_ticks;    /* how long the DMA buffers last at the current sample rate */
    _Atomic uint32_t gain;             /* Q16, written by i2s_set_volume(), read by the task */
    int16_t* scaled;                   /* one write chunk after the gain */
    _Atomic uint8_t frame_bytes;       /* SAMPLE_BYTES x channels of the current format */
    uint8_t channels;                  /* current format, changed under channel_lock */
    uint32_t sample_rate;
    _Atomic uint32_t bytes_in;         /* total bytes accepted by i2s_write_pcm() (wraps) */
    _Atomic uint32_t format_cut;       /* bytes_in when the format last changed: older data is discarded */
    i2s_config_t config;
};

static struct i2s_ctx_t* ctx[CONFIG_I2S_PORT_COUNT] = { 0 };

/**
 * @brief Log an argument error; only the first one is logged so a bad call in the audio path does not flood the log
 *
 * @param port I2S port
 * @param reason Error description
 */
static void report_error(int port, const char* reason)
{
    static bool reported = false;

    if (!reported)
    {
        reported = true;
        ESP_LOGE(TAG, "I2S%d: %s (only the first argument error is logged)", port, reason);
    }
}

/**
 * @brief Look up the context of a port; failures are reported through report_error()
 *
 * @param port I2S port
 * @param handle Output context
 *
 * @return ESP_OK, ESP_ERR_INVALID_ARG if the port number is out of range,
 *         ESP_ERR_INVALID_STATE if the port is not enabled or not initialized
 */
static esp_err_t get_handle(int port, struct i2s_ctx_t** handle)
{
    if ((port < 0) || (port >= CONFIG_I2S_PORT_COUNT))
    {
        report_error(port, "port out of range");
        return ESP_ERR_INVALID_ARG;
    }

    if (!ctx[port])
    {
        report_error(port, "port not enabled or not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    *handle = ctx[port];
    return ESP_OK;
}

/**
 * @brief Convert a volume to a Q16 gain with the configured curve
 *
 * @param percent Volume 0 ~ 100
 *
 * @return uint32_t Gain, GAIN_UNITY at 100%, 0 at 0%
 */
static uint32_t volume_to_gain(uint8_t percent)
{
    if (percent == 0)
    {
        return 0;
    }
    if (percent >= 100)
    {
        return GAIN_UNITY;
    }
#if defined(CONFIG_I2S_VOLUME_CURVE_LINEAR)
    return (uint32_t)percent * GAIN_UNITY / 100;
#else
    float db = -(float)CONFIG_I2S_VOLUME_RANGE_DB * (float)(100 - percent) / 100.0f;
    return (uint32_t)lroundf(powf(10.0f, db / 20.0f) * (float)GAIN_UNITY);
#endif
}

/**
 * @brief Scale 16-bit samples by a gain below unity
 *
 * @param out Scaled samples
 * @param in Samples
 * @param count Number of samples
 * @param gain Q16 gain, less than GAIN_UNITY
 */
static void apply_gain(int16_t* out, const int16_t* in, size_t count, uint32_t gain)
{
    for (size_t i = 0; i < count; i++)
    {
        out[i] = (int16_t)(((int32_t)in[i] * (int32_t)gain) >> 16);
    }
}

/**
 * @brief Time the DMA buffers last at a sample rate, rounded up to whole ticks
 *
 * @param sample_rate Sample rate in Hz
 *
 * @return TickType_t At least one tick
 */
static TickType_t dma_drain_ticks(uint32_t sample_rate)
{
    uint32_t ms = (uint32_t)((uint64_t)CONFIG_I2S_DMA_DESC_NUM * CONFIG_I2S_DMA_FRAME_NUM * 1000 / sample_rate);

    return pdMS_TO_TICKS(ms) + 1;
}

/**
 * @brief Wait until playback may start: the prefetch watermark is reached (i2s_write_pcm() changes
 *        the state), the ringbuffer overflowed, or data stopped arriving before the watermark
 *
 * @param handle I2S context
 */
static void wait_prefetch(struct i2s_ctx_t* handle)
{
    size_t waiting = 0;
    TickType_t wait = portMAX_DELAY;

    /* Writes made before the state became PREFETCHING did not notify: count what they left */
    ulTaskNotifyTake(pdTRUE, 0);
    vRingbufferGetInfo(handle->buffer, NULL, NULL, NULL, NULL, &waiting);
    if (waiting > 0)
    {
        wait = handle->drain_ticks;
    }

    while ((handle->buffer_status == PREFETCHING) && (ulTaskNotifyTake(pdTRUE, wait) > 0))
    {
        wait = handle->drain_ticks;
    }

    if (handle->buffer_status == PREFETCHING)
    {
        /* No write for as long as the DMA buffers last: a sound shorter than the watermark */
        handle->buffer_status = PROCESSING;
    }
}

/**
 * @brief I2S task
 *
 * @param arg
 */
static void task(void* arg)
{
    struct i2s_ctx_t* handle = (struct i2s_ctx_t*)arg;

    uint8_t* item = NULL;
    const uint8_t* data = NULL;
    const void* out = NULL;
    size_t item_size = 0;
    size_t len = 0;
    size_t skip = 0;
    size_t w_bytes = 0;
    uint32_t bytes_out = 0;
    int32_t stale = 0;
    uint32_t gain = GAIN_UNITY;

    while (1)
    {
        if (handle->buffer_status == PREFETCHING)
        {
            wait_prefetch(handle);
        }

        /* Empty for as long as the DMA buffers last: the DAC has run out, so rebuild the prefetch */
        item = (uint8_t*)xRingbufferReceiveUpTo(handle->buffer, &item_size, handle->drain_ticks, CONFIG_I2S_WRITE_CHUNK_BYTES);

        if (item != NULL)
        {
            xSemaphoreTake(handle->channel_lock, portMAX_DELAY);

            /* Data written before the last format change is not played in the new format */
            stale = (int32_t)(handle->format_cut - bytes_out);
            skip = (stale <= 0) ? 0 : (((size_t)stale < item_size) ? (size_t)stale : item_size);
            bytes_out += item_size;
            data = item + skip;
            len = item_size - skip;

            if (len > 0)
            {
                out = data;
                gain = handle->gain;
                if (gain != GAIN_UNITY)
                {
                    apply_gain(handle->scaled, (const int16_t*)data, len / SAMPLE_BYTES, gain);
                    out = handle->scaled;
                }
                i2s_channel_write(handle->tx_ch, out, len, &w_bytes, portMAX_DELAY);
            }

            xSemaphoreGive(handle->channel_lock);
            vRingbufferReturnItem(handle->buffer, (void*)item);
        }
        else
        {
            ESP_LOGI(TAG, "Ringbuffer I2S%d empty, suspending playback", handle->config.port);
            handle->buffer_status = PREFETCHING;
        }
    }
}

/**
 * @brief Release the resources of an I2S instance
 *
 * @param handle I2S context, may be partially created
 */
static void destroy_instance(struct i2s_ctx_t* handle)
{
    if (handle->tx_ch)
    {
        i2s_del_channel(handle->tx_ch);
    }
    if (handle->buffer)
    {
        vRingbufferDelete(handle->buffer);
    }
    if (handle->channel_lock)
    {
        vSemaphoreDelete(handle->channel_lock);
    }
    free(handle->scaled);
    free(handle);
}

/**
 * @brief Build the clock and slot configuration of a format
 */
static void format_config(const struct i2s_ctx_t* handle, uint32_t sample_rate, uint8_t channels,
    i2s_std_clk_config_t* clk_cfg, i2s_std_slot_config_t* slot_cfg)
{
    const i2s_std_clk_config_t clk = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate);
    const i2s_slot_mode_t mode = (channels == 1) ? I2S_SLOT_MODE_MONO : I2S_SLOT_MODE_STEREO;

    *clk_cfg = clk;
    clk_cfg->mclk_multiple = (i2s_mclk_multiple_t)handle->config.mclk_multiple;
    if (handle->config.role == I2S_ROLE_MASTER)
    {
        clk_cfg->clk_src = I2S_CLK_SRC_DEFAULT;
    }

    switch (handle->config.format)
    {
        case FORMAT_MSB:
        {
            const i2s_std_slot_config_t slot = I2S_STD_MSB_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, mode);
            *slot_cfg = slot;
            break;
        }
        case FORMAT_PCM:
        {
            const i2s_std_slot_config_t slot = I2S_STD_PCM_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, mode);
            *slot_cfg = slot;
            break;
        }
        default:
        {
            const i2s_std_slot_config_t slot = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, mode);
            *slot_cfg = slot;
            break;
        }
    }

    /* Mono: send the same sample in both slots (the default mask of some targets, e.g. ESP32, is the left slot only) */
    slot_cfg->slot_mask = I2S_STD_SLOT_BOTH;
}

/**
 * @brief Create I2S instance
 *
 * @param config I2S configuration
 *
 * @return struct i2s_ctx_t*, NULL on failure (the failing step is logged)
 */
static struct i2s_ctx_t* create_instance(const i2s_config_t* config)
{
    struct i2s_ctx_t* handle = calloc(1, sizeof(struct i2s_ctx_t));
    esp_err_t err = ESP_OK;

    if (!handle)
    {
        ESP_LOGE(TAG, "I2S%d failed to allocate context", config->port);
        return NULL;
    }

    handle->config = *config;
    handle->buffer_status = PREFETCHING;
    handle->channel_lock = xSemaphoreCreateMutex();
    handle->buffer = xRingbufferCreate(config->ringbuf_size, RINGBUF_TYPE_BYTEBUF);
    handle->scaled = malloc(CONFIG_I2S_WRITE_CHUNK_BYTES);
    handle->gain = volume_to_gain(CONFIG_I2S_VOLUME_DEFAULT);
    handle->channels = 2;
    handle->sample_rate = config->sample_rate;
    handle->frame_bytes = 2 * SAMPLE_BYTES;
    handle->drain_ticks = dma_drain_ticks(config->sample_rate);

    if (!handle->channel_lock || !handle->buffer || !handle->scaled)
    {
        ESP_LOGE(TAG, "I2S%d failed to allocate ringbuffer (%lu bytes), volume buffer or locks", config->port, config->ringbuf_size);
        destroy_instance(handle);
        return NULL;
    }

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(config->port, config->role);
    chan_cfg.auto_clear = true;
    chan_cfg.dma_desc_num = CONFIG_I2S_DMA_DESC_NUM;
    chan_cfg.dma_frame_num = CONFIG_I2S_DMA_FRAME_NUM;

    err = i2s_new_channel(&chan_cfg, &handle->tx_ch, NULL);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "I2S%d failed to create channel: %s", config->port, esp_err_to_name(err));
        destroy_instance(handle);
        return NULL;
    }

    i2s_std_config_t std_cfg =
    {
        .gpio_cfg =
        {
            .mclk = config->mclk_io,
            .bclk = config->bck_io,
            .ws = config->ws_io,
            .dout = config->data_out_io,
            .din = I2S_GPIO_UNUSED,
            .invert_flags =
            {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };

    format_config(handle, handle->sample_rate, handle->channels, &std_cfg.clk_cfg, &std_cfg.slot_cfg);

    err = i2s_channel_init_std_mode(handle->tx_ch, &std_cfg);

    if (err == ESP_OK)
    {
        err = i2s_channel_enable(handle->tx_ch);
    }

    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "I2S%d failed to start channel: %s", config->port, esp_err_to_name(err));
        destroy_instance(handle);
        return NULL;
    }

    char task_name[8];
    snprintf(task_name, sizeof(task_name), "i2s%d", config->port);
    if (xTaskCreatePinnedToCore(task, task_name, CONFIG_I2S_TASK_STACK_SIZE, handle, CONFIG_I2S_TASK_PRIORITY, &handle->task_handle,
        (CONFIG_I2S_TASK_CORE_ID < 0) ? tskNO_AFFINITY : CONFIG_I2S_TASK_CORE_ID) != pdPASS)
    {
        ESP_LOGE(TAG, "I2S%d failed to create task", config->port);
        i2s_channel_disable(handle->tx_ch);
        destroy_instance(handle);
        return NULL;
    }

    static const char* const format_names[] = { "Philips", "MSB", "PCM" };
    char mclk[24] = "";

    if (config->mclk_io >= 0)
    {
        snprintf(mclk, sizeof(mclk), "MCLK (%d) x%lu, ", config->mclk_io, config->mclk_multiple);
    }
    ESP_LOGI(TAG, "I2S%d %s %s, %sBCLK (%d) WS (%d) DOUT (%d), buffer %lu/%lu KB",
        config->port, config->role == I2S_ROLE_MASTER ? "master" : "slave", format_names[config->format],
        mclk, config->bck_io, config->ws_io, config->data_out_io,
        config->ringbuf_size / 1024, config->ringbuf_prefetch / 1024);

    return handle;
}

/**
 * @brief Initialize the enabled I2S ports
 *
 * @return esp_err_t ESP_OK if every enabled port started, ESP_ERR_INVALID_STATE if already
 *         initialized, ESP_FAIL if a port failed (the failing step is logged; ports that started
 *         keep running)
 */
esp_err_t i2s_init(void)
{
    static bool initialized = false;
    bool ok = true;

    if (initialized)
    {
        ESP_LOGE(TAG, "Already initialized");
        return ESP_ERR_INVALID_STATE;
    }
    initialized = true;

#ifdef CONFIG_I2S0_ENABLED
    i2s_config_t cfg0 =
    {
        .port = I2S_NUM_0,
#ifdef CONFIG_I2S0_ROLE_SLAVE
        .role = I2S_ROLE_SLAVE,
#else
        .role = I2S_ROLE_MASTER,
#endif
#if defined(CONFIG_I2S0_FORMAT_MSB)
        .format = FORMAT_MSB,
#elif defined(CONFIG_I2S0_FORMAT_PCM)
        .format = FORMAT_PCM,
#else
        .format = FORMAT_PHILIPS,
#endif
        .mclk_io = CONFIG_I2S0_MCLK_IO,
        .mclk_multiple = CONFIG_I2S0_MCLK_MULTIPLE,
        .bck_io = CONFIG_I2S0_BCK_IO,
        .ws_io = CONFIG_I2S0_WS_IO,
        .data_out_io = CONFIG_I2S0_DO_IO,
        .sample_rate = 44100,
        .ringbuf_size = CONFIG_I2S0_RINGBUF_SIZE_KB * 1024,
        .ringbuf_prefetch = CONFIG_I2S0_RINGBUF_PREFETCH_KB * 1024
    };
    ctx[I2S_NUM_0] = create_instance(&cfg0);
    ok = ok && ctx[I2S_NUM_0];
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
#if defined(CONFIG_I2S1_FORMAT_MSB)
        .format = FORMAT_MSB,
#elif defined(CONFIG_I2S1_FORMAT_PCM)
        .format = FORMAT_PCM,
#else
        .format = FORMAT_PHILIPS,
#endif
        .mclk_io = CONFIG_I2S1_MCLK_IO,
        .mclk_multiple = CONFIG_I2S1_MCLK_MULTIPLE,
        .bck_io = CONFIG_I2S1_BCK_IO,
        .ws_io = CONFIG_I2S1_WS_IO,
        .data_out_io = CONFIG_I2S1_DO_IO,
        .sample_rate = 44100,
        .ringbuf_size = CONFIG_I2S1_RINGBUF_SIZE_KB * 1024,
        .ringbuf_prefetch = CONFIG_I2S1_RINGBUF_PREFETCH_KB * 1024
    };
    ctx[I2S_NUM_1] = create_instance(&cfg1);
    ok = ok && ctx[I2S_NUM_1];
#endif

#ifdef CONFIG_I2S2_ENABLED
    i2s_config_t cfg2 =
    {
        .port = I2S_NUM_2,
#ifdef CONFIG_I2S2_ROLE_SLAVE
        .role = I2S_ROLE_SLAVE,
#else
        .role = I2S_ROLE_MASTER,
#endif
#if defined(CONFIG_I2S2_FORMAT_MSB)
        .format = FORMAT_MSB,
#elif defined(CONFIG_I2S2_FORMAT_PCM)
        .format = FORMAT_PCM,
#else
        .format = FORMAT_PHILIPS,
#endif
        .mclk_io = CONFIG_I2S2_MCLK_IO,
        .mclk_multiple = CONFIG_I2S2_MCLK_MULTIPLE,
        .bck_io = CONFIG_I2S2_BCK_IO,
        .ws_io = CONFIG_I2S2_WS_IO,
        .data_out_io = CONFIG_I2S2_DO_IO,
        .sample_rate = 44100,
        .ringbuf_size = CONFIG_I2S2_RINGBUF_SIZE_KB * 1024,
        .ringbuf_prefetch = CONFIG_I2S2_RINGBUF_PREFETCH_KB * 1024
    };
    ctx[I2S_NUM_2] = create_instance(&cfg2);
    ok = ok && ctx[I2S_NUM_2];
#endif

    return ok ? ESP_OK : ESP_FAIL;
}

/**
 * @brief Set the format of the PCM data written from now on
 *
 * @param port I2S port
 * @param sample_rate Sample rate in Hz
 * @param channels 1 (mono, played on both slots) or 2 (interleaved stereo); samples are 16-bit
 *
 * @note Data still buffered from before the call is discarded instead of being played in the new
 *       format. Data written while the call runs may be played in either format.
 *
 * @return ESP_OK, ESP_ERR_INVALID_ARG for a bad port, a zero sample rate or channels other than 1 / 2,
 *         ESP_ERR_INVALID_STATE if the port is not enabled or not initialized,
 *         or the error of the channel disable / reconfiguration / enable;
 *         after a reconfiguration error the channel is re-enabled with the previous format
 */
esp_err_t i2s_set_format(int port, uint32_t sample_rate, uint8_t channels)
{
    struct i2s_ctx_t* handle = NULL;
    esp_err_t err = get_handle(port, &handle);

    if (err != ESP_OK)
    {
        return err;
    }

    if ((sample_rate == 0) || ((channels != 1) && (channels != 2)))
    {
        report_error(port, "invalid format");
        return ESP_ERR_INVALID_ARG;
    }

    i2s_std_clk_config_t clk_cfg;
    i2s_std_slot_config_t slot_cfg;
    i2s_std_clk_config_t old_clk_cfg;
    i2s_std_slot_config_t old_slot_cfg;

    xSemaphoreTake(handle->channel_lock, portMAX_DELAY);

    format_config(handle, sample_rate, channels, &clk_cfg, &slot_cfg);
    format_config(handle, handle->sample_rate, handle->channels, &old_clk_cfg, &old_slot_cfg);

    err = i2s_channel_disable(handle->tx_ch);
    if (err == ESP_OK)
    {
        err = i2s_channel_reconfig_std_slot(handle->tx_ch, &slot_cfg);
        if (err == ESP_OK)
        {
            err = i2s_channel_reconfig_std_clock(handle->tx_ch, &clk_cfg);
            if (err != ESP_OK)
            {
                i2s_channel_reconfig_std_slot(handle->tx_ch, &old_slot_cfg);
                i2s_channel_reconfig_std_clock(handle->tx_ch, &old_clk_cfg);
            }
        }

        if (err == ESP_OK)
        {
            handle->sample_rate = sample_rate;
            handle->channels = channels;
            handle->frame_bytes = SAMPLE_BYTES * channels;
            handle->drain_ticks = dma_drain_ticks(sample_rate);
            handle->format_cut = handle->bytes_in;
        }

        esp_err_t enable_err = i2s_channel_enable(handle->tx_ch);
        if (err == ESP_OK)
        {
            err = enable_err;
        }
    }

    xSemaphoreGive(handle->channel_lock);

    if (err == ESP_OK)
    {
        ESP_LOGI(TAG, "I2S%d format %lu Hz, %u ch", handle->config.port, sample_rate, channels);
    }
    else
    {
        ESP_LOGE(TAG, "I2S%d failed to set format %lu Hz, %u ch: %s", handle->config.port, sample_rate, channels,
            esp_err_to_name(err));
    }
    return err;
}

/**
 * @brief Write PCM data to I2S
 *
 * @param port I2S port
 * @param data PCM data
 * @param len Data length
 *
 * @return ESP_OK, ESP_ERR_INVALID_ARG for a bad port or NULL data with a non-zero length,
 *         ESP_ERR_INVALID_STATE if the port is not enabled or not initialized,
 *         ESP_ERR_INVALID_SIZE if len is not whole frames of the current format (i2s_set_format())
 *         or larger than the whole ringbuffer,
 *         ESP_ERR_NO_MEM if the data was dropped because the ringbuffer is full or draining
 */
esp_err_t i2s_write_pcm(int port, const uint8_t* data, size_t len)
{
    struct i2s_ctx_t* handle = NULL;
    esp_err_t err = get_handle(port, &handle);

    if (err != ESP_OK)
    {
        return err;
    }

    if (!data && (len > 0))
    {
        report_error(port, "data is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    if ((len % handle->frame_bytes) != 0)
    {
        report_error(port, "data is not whole frames of the current format");
        return ESP_ERR_INVALID_SIZE;
    }

    if (len > handle->config.ringbuf_size)
    {
        report_error(port, "data is larger than the ringbuffer");
        return ESP_ERR_INVALID_SIZE;
    }

    size_t item_size = 0;
    BaseType_t done = pdFALSE;

    if (handle->buffer_status == DROPPING)
    {
        vRingbufferGetInfo(handle->buffer, NULL, NULL, NULL, NULL, &item_size);
        if (item_size > handle->config.ringbuf_prefetch)
        {
            return ESP_ERR_NO_MEM;
        }
        ESP_LOGW(TAG, "Ringbuffer I2S%d back to normal, changed: PROCESSING", handle->config.port);
        handle->buffer_status = PROCESSING;
    }

    done = xRingbufferSend(handle->buffer, (void*)data, len, (TickType_t)0);
    if (done)
    {
        handle->bytes_in += len;
    }

    if (!done)
    {
        ESP_LOGE(TAG, "Ringbuffer I2S%d overflowed! Wait for draining (DROPPING)", handle->config.port);
        bool prefetching = (handle->buffer_status == PREFETCHING);
        handle->buffer_status = DROPPING;
        if (prefetching)
        {
            /* The buffer filled up before reaching the prefetch watermark: start playback, or nothing will drain it */
            xTaskNotifyGive(handle->task_handle);
        }
        return ESP_ERR_NO_MEM;
    }

    /* Notify after the data is in the ringbuffer, so that the task never misses it (wait_prefetch()) */
    if (handle->buffer_status == PREFETCHING)
    {
        vRingbufferGetInfo(handle->buffer, NULL, NULL, NULL, NULL, &item_size);

        if (item_size >= handle->config.ringbuf_prefetch)
        {
            handle->buffer_status = PROCESSING;
        }
        xTaskNotifyGive(handle->task_handle);
    }

    return ESP_OK;
}

/**
 * @brief Set the playback volume; the curve (logarithmic or linear) is chosen in menuconfig
 *
 * @param port I2S port
 * @param percent Volume 0 ~ 100, 0 mutes
 *
 * @note Never blocks: callable from the Bluetooth stack task. Applied to the next chunk the
 *       playback task writes, so the change is heard after the DMA buffers drain.
 *
 * @return ESP_OK, ESP_ERR_INVALID_ARG for a bad port or a volume above 100,
 *         ESP_ERR_INVALID_STATE if the port is not enabled or not initialized
 */
esp_err_t i2s_set_volume(int port, uint8_t percent)
{
    struct i2s_ctx_t* handle = NULL;
    esp_err_t err = get_handle(port, &handle);

    if (err != ESP_OK)
    {
        return err;
    }

    if (percent > 100)
    {
        report_error(port, "volume above 100%");
        return ESP_ERR_INVALID_ARG;
    }

    handle->gain = volume_to_gain(percent);
    ESP_LOGI(TAG, "I2S%d volume %u%%", handle->config.port, percent);
    return ESP_OK;
}
