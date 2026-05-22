# esp32_i2s

This component is an I2S driver wrapper for the ESP-IDF framework designed specifically to interface with digital audio codecs or DACs on the ESP32 platform. It encapsulates the ESP-IDF standard I2S driver (`driver/i2s_std.h`) configuration, clock management, and a ringbuffer-backed thread-safe writing mechanism. This component is highly dependent on ESP-IDF libraries and FreeRTOS primitives (`task.h`, `semphr.h`, `ringbuf.h`).

## Installation & Integration

To integrate this component into your ESP-IDF project, place the `esp32_i2s` directory inside your project's `components/` directory.

### Directory Structure

```text
my_project/
├── CMakeLists.txt
├── main/
│   ├── CMakeLists.txt
│   └── main.c
└── components/
    └── esp32_i2s/
        ├── CMakeLists.txt
        ├── Kconfig.projbuild
        ├── esp32_i2s.c
        └── esp32_i2s.h
```

### Build Configuration

If you place the component directory outside the root `components/` directory, you must modify your project's root `CMakeLists.txt` to register the path in the `EXTRA_COMPONENT_DIRS` variable before `project()` is called:

```cmake
cmake_minimum_required(VERSION 3.16)
set(EXTRA_COMPONENT_DIRS "path/to/your/components")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(my_project)
```

## Features

- **Asynchronous Audio Buffering**: Implements FreeRTOS Ringbuffers (`RINGBUF_TYPE_BYTEBUF`) to decoupled high-throughput audio writing from hardware DMA timing.
- **Smart Flow Control**: Uses a state-machine with three states (`PREFETCHING`, `PROCESSING`, and `DROPPING`) to handle network/decode jitter. It blocks output when prefetching and discards input when overflowed until memory is drained.
- **Dynamic Clock Reconfiguration**: Supports updating the I2S sample rate (e.g., from 44.1 kHz to 48 kHz or vice versa) dynamically during runtime without tearing down the I2S channel structure.
- **Dual-Interface Management**: Provides individual menuconfig sections to independent configuration of `I2S_NUM_0` and `I2S_NUM_1` interfaces.

## Configuration

The configuration options for this component are managed via `menuconfig` under the **I2S Setup** menu.

### menuconfig Options

#### I2S0 Configuration

| Option | Type | Default Value | Description |
| :--- | :--- | :--- | :--- |
| `CONFIG_I2S0_ENABLED` | bool | `n` | Enables the configuration and initialization of `I2S_NUM_0`. |
| `CONFIG_I2S0_ROLE` | choice | `Master` | Sets the role of `I2S_NUM_0`. Options: `Master` (`CONFIG_I2S0_ROLE_MASTER`), `Slave` (`CONFIG_I2S0_ROLE_SLAVE`). |
| `CONFIG_I2S0_BCK_IO` | int | `12` | GPIO number allocated for `I2S_NUM_0` BCLK (Bit Clock). |
| `CONFIG_I2S0_WS_IO` | int | `15` | GPIO number allocated for `I2S_NUM_0` WS (Word Select / LRCK). |
| `CONFIG_I2S0_DO_IO` | int | `14` | GPIO number allocated for `I2S_NUM_0` DOUT (Data Output). |
| `CONFIG_I2S0_DI_IO` | int | `-1` | GPIO number allocated for `I2S_NUM_0` DIN (Data Input). Set to `-1` if unused. |
| `CONFIG_I2S0_RINGBUF_SIZE_KB` | int | `32` | Size of the internal playback ringbuffer in Kilobytes. |
| `CONFIG_I2S0_RINGBUF_PREFETCH_KB` | int | `20` | Amount of data in Kilobytes required to prefetch before starting playback. |

#### I2S1 Configuration

| Option | Type | Default Value | Description |
| :--- | :--- | :--- | :--- |
| `CONFIG_I2S1_ENABLED` | bool | `n` | Enables the configuration and initialization of `I2S_NUM_1`. |
| `CONFIG_I2S1_ROLE` | choice | `Master` | Sets the role of `I2S_NUM_1`. Options: `Master` (`CONFIG_I2S1_ROLE_MASTER`), `Slave` (`CONFIG_I2S1_ROLE_SLAVE`). |
| `CONFIG_I2S1_BCK_IO` | int | `26` | GPIO number allocated for `I2S_NUM_1` BCLK. |
| `CONFIG_I2S1_WS_IO` | int | `25` | GPIO number allocated for `I2S_NUM_1` WS. |
| `CONFIG_I2S1_DO_IO` | int | `22` | GPIO number allocated for `I2S_NUM_1` DOUT. |
| `CONFIG_I2S1_DI_IO` | int | `-1` | GPIO number allocated for `I2S_NUM_1` DIN. Set to `-1` if unused. |
| `CONFIG_I2S1_RINGBUF_SIZE_KB` | int | `32` | Size of the internal playback ringbuffer in Kilobytes. |
| `CONFIG_I2S1_RINGBUF_PREFETCH_KB` | int | `20` | Amount of data in Kilobytes required to prefetch before starting playback. |

## API Reference

To use the APIs, include the header file:
```c
#include "esp32_i2s.h"
```

### Initialization & Lifecycle

#### `bool i2s_init(void)`
- **Description**: Initializes enabled I2S hardware ports (`I2S_NUM_0` and/or `I2S_NUM_1`) according to Kconfig configurations. Spawns dedicated internal tasks and structures for data buffering and DMA processing.
- **Return**: `true` on success, `false` otherwise.

### Core Functions

#### `void i2s_set_sample_rate(i2s_port_t port, uint32_t sample_rate)`
- **Description**: Safely modifies the audio clock parameters of a specific I2S port at runtime. This avoids destroying and recreating the internal context structure.
- **Parameters**:
  - `port`: The target I2S hardware port (`I2S_NUM_0` or `I2S_NUM_1`).
  - `sample_rate`: Target frequency in Hz (e.g. 44100, 48000).

#### `void i2s_write_pcm(i2s_port_t port, const uint8_t *data, size_t len)`
- **Description**: Copies raw PCM bytes into the internal ringbuffer. The dedicated I2S task drains this buffer into the I2S DMA registers asynchronously. If the buffer is completely filled due to slow consumption, the driver temporarily enters the `DROPPING` state, ignoring incoming data until the buffer content drops below the prefetch watermark to avoid complete heap lockups.
- **Parameters**:
  - `port`: The target I2S hardware port (`I2S_NUM_0` or `I2S_NUM_1`).
  - `data`: Pointer to the buffer containing PCM raw bytes.
  - `len`: Length of the audio data buffer in bytes.

## Usage Example

The following code illustrates a complete application initializing the I2S subsystem, writing raw PCM frames, and dynamically changing the playback sample rate.

```c
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp32_i2s.h"

static const char *TAG = "audio_app";

// Helper function to generate mock sine wave PCM data (16-bit, Mono, 1000 Hz tone)
static size_t generate_sine_wave(int16_t *buf, size_t num_samples, uint32_t sample_rate)
{
    const double PI = 3.14159265358979323846;
    double freq = 1000.0; // 1 kHz tone
    for (size_t i = 0; i < num_samples; i++) {
        // Simple mono PCM amplitude generator
        double angle = 2.0 * PI * freq * ((double)i / sample_rate);
        buf[i] = (int16_t)(32767.0 * sin(angle));
    }
    return num_samples * sizeof(int16_t);
}

void app_main(void)
{
    ESP_LOGI(TAG, "Initializing I2S subsystem...");
    
    // Initialize standard I2S drivers defined in menuconfig
    if (!i2s_init()) {
        ESP_LOGE(TAG, "Failed to initialize I2S interface.");
        return;
    }

    ESP_LOGI(TAG, "I2S initialized successfully.");

    // Allocate memory for mock audio generation
    const size_t num_samples = 480;
    int16_t *pcm_buffer = malloc(num_samples * sizeof(int16_t));
    if (pcm_buffer == NULL) {
        ESP_LOGE(TAG, "Failed to allocate memory for temporary buffer.");
        return;
    }

    // Step 1: Play 1000 Hz tone at 44.1 kHz on I2S_NUM_0
    uint32_t sample_rate_441 = 44100;
    i2s_set_sample_rate(I2S_NUM_0, sample_rate_441);
    size_t bytes_generated = generate_sine_wave(pcm_buffer, num_samples, sample_rate_441);

    ESP_LOGI(TAG, "Playing 1 kHz tone at 44.1 kHz on I2S0 for 3 seconds...");
    for (int i = 0; i < (3000 / 10); i++) { // Approx. 3 seconds (10 ms loops)
        // Cast to uint8_t pointer as required by API
        i2s_write_pcm(I2S_NUM_0, (const uint8_t *)pcm_buffer, bytes_generated);
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    // Step 2: Dynamically reconfigure and play 1000 Hz tone at 48 kHz
    uint32_t sample_rate_48 = 48000;
    ESP_LOGI(TAG, "Reconfiguring clock rate to 48 kHz...");
    i2s_set_sample_rate(I2S_NUM_0, sample_rate_48);
    bytes_generated = generate_sine_wave(pcm_buffer, num_samples, sample_rate_48);

    ESP_LOGI(TAG, "Playing 1 kHz tone at 48 kHz on I2S0 for 3 seconds...");
    for (int i = 0; i < (3000 / 10); i++) {
        i2s_write_pcm(I2S_NUM_0, (const uint8_t *)pcm_buffer, bytes_generated);
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    // Clean up temporary resources (The driver context stays active inside the component context)
    free(pcm_buffer);
    ESP_LOGI(TAG, "Playback completed.");
}
```
