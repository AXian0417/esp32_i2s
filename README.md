# esp32_i2s

This component is an I2S driver wrapper for the ESP-IDF framework designed specifically to interface with digital audio codecs or DACs on the ESP32 platform. It outputs the audio (and the master clock when one is configured); a codec that needs register setup over I2C or SPI is configured by the application. It encapsulates the ESP-IDF standard I2S driver (`driver/i2s_std.h`, component `esp_driver_i2s`) configuration, clock management, and a ringbuffer-backed thread-safe writing mechanism. This component is highly dependent on ESP-IDF libraries and FreeRTOS primitives (`task.h`, `semphr.h`, `ringbuf.h`).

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
- **Data Formats**: Philips (standard I2S), MSB (left-justified) or PCM short frame sync per port, chosen in menuconfig to match the DAC; optional MCLK output (256, 384 or 512 x sample rate) for codecs that need a master clock.
- **Smart Flow Control**: Uses a state-machine with three states (`PREFETCHING`, `PROCESSING`, and `DROPPING`) to handle network/decode jitter. It holds output while prefetching (a sound shorter than the watermark starts when the writes stop), prefetches again when the ringbuffer stays empty for as long as the DMA buffers last (the DAC has run out), and discards input when overflowed until memory is drained.
- **Runtime Format Changes**: `i2s_set_format()` changes the sample rate (e.g. 44.1 kHz to 48 kHz) and the channel count (16-bit mono or stereo; mono is sent to both slots by the I2S hardware) at runtime without tearing down the I2S channel. Data buffered in the old format is discarded, not played in the new one.
- **Volume Control**: `i2s_set_volume()` takes 0 ~ 100 %; the conversion to a gain (logarithmic in dB or linear, chosen in menuconfig) is done inside. The gain is applied by the playback task, so a change is heard after the DMA buffers drain instead of after the whole ringbuffer.
- **Multi-Interface Management**: Provides individual menuconfig sections to independent configuration of `I2S_NUM_0`, `I2S_NUM_1` and `I2S_NUM_2` interfaces. Each section is shown only on targets that have that controller (I2S1: ESP32, ESP32-S3, ESP32-S31, ESP32-P4; I2S2: ESP32-P4).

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
| `CONFIG_I2S0_FORMAT` | choice | `Philips` | Data format, must match the DAC: `Philips` (standard I2S: MAX98357A, PCM5102A with FMT low), `MSB` (left-justified: MAX98357B, PCM5102A with FMT high) or `PCM` (short frame sync). With the wrong one between Philips and MSB every sample is shifted by one bit: loud passages distort, or the whole output is noisy. |
| `CONFIG_I2S0_MCLK_IO` | int | `-1` | GPIO number for the master clock of codecs that need one; `-1` does not output it. On ESP32 only GPIO 0, 1 and 3 can output MCLK (another pin makes `i2s_init()` fail). |
| `CONFIG_I2S0_MCLK_FREQ` | choice | `256 x sample rate` | MCLK frequency: 256, 384 or 512 x sample rate (shown when `CONFIG_I2S0_MCLK_IO` is set). |
| `CONFIG_I2S0_RINGBUF_SIZE_KB` | int | `32` | Size of the internal playback ringbuffer in Kilobytes. |
| `CONFIG_I2S0_RINGBUF_PREFETCH_KB` | int | `20` | Amount of data in Kilobytes required to prefetch before starting playback (1 to `CONFIG_I2S0_RINGBUF_SIZE_KB`). If the ringbuffer fills up first, or no more data arrives for one DMA duration (a sound shorter than the watermark), playback starts anyway. |

#### I2S1 Configuration

| Option | Type | Default Value | Description |
| :--- | :--- | :--- | :--- |
| `CONFIG_I2S1_ENABLED` | bool | `n` | Enables the configuration and initialization of `I2S_NUM_1`. |
| `CONFIG_I2S1_ROLE` | choice | `Master` | Sets the role of `I2S_NUM_1`. Options: `Master` (`CONFIG_I2S1_ROLE_MASTER`), `Slave` (`CONFIG_I2S1_ROLE_SLAVE`). |
| `CONFIG_I2S1_BCK_IO` | int | `26` | GPIO number allocated for `I2S_NUM_1` BCLK. |
| `CONFIG_I2S1_WS_IO` | int | `25` | GPIO number allocated for `I2S_NUM_1` WS. |
| `CONFIG_I2S1_DO_IO` | int | `22` | GPIO number allocated for `I2S_NUM_1` DOUT. |
| `CONFIG_I2S1_FORMAT` | choice | `Philips` | Data format, must match the DAC: `Philips` (standard I2S: MAX98357A, PCM5102A with FMT low), `MSB` (left-justified: MAX98357B, PCM5102A with FMT high) or `PCM` (short frame sync). With the wrong one between Philips and MSB every sample is shifted by one bit: loud passages distort, or the whole output is noisy. |
| `CONFIG_I2S1_MCLK_IO` | int | `-1` | GPIO number for the master clock of codecs that need one; `-1` does not output it. On ESP32 only GPIO 0, 1 and 3 can output MCLK (another pin makes `i2s_init()` fail). |
| `CONFIG_I2S1_MCLK_FREQ` | choice | `256 x sample rate` | MCLK frequency: 256, 384 or 512 x sample rate (shown when `CONFIG_I2S1_MCLK_IO` is set). |
| `CONFIG_I2S1_RINGBUF_SIZE_KB` | int | `32` | Size of the internal playback ringbuffer in Kilobytes. |
| `CONFIG_I2S1_RINGBUF_PREFETCH_KB` | int | `20` | Amount of data in Kilobytes required to prefetch before starting playback (1 to `CONFIG_I2S1_RINGBUF_SIZE_KB`). If the ringbuffer fills up first, or no more data arrives for one DMA duration (a sound shorter than the watermark), playback starts anyway. |

#### I2S2 Configuration (ESP32-P4 only)

| Option | Type | Default Value | Description |
| :--- | :--- | :--- | :--- |
| `CONFIG_I2S2_ENABLED` | bool | `n` | Enables the configuration and initialization of `I2S_NUM_2`. |
| `CONFIG_I2S2_ROLE` | choice | `Master` | Sets the role of `I2S_NUM_2`. Options: `Master` (`CONFIG_I2S2_ROLE_MASTER`), `Slave` (`CONFIG_I2S2_ROLE_SLAVE`). |
| `CONFIG_I2S2_BCK_IO` | int | `20` | GPIO number allocated for `I2S_NUM_2` BCLK. |
| `CONFIG_I2S2_WS_IO` | int | `21` | GPIO number allocated for `I2S_NUM_2` WS. |
| `CONFIG_I2S2_DO_IO` | int | `22` | GPIO number allocated for `I2S_NUM_2` DOUT. |
| `CONFIG_I2S2_FORMAT` | choice | `Philips` | Data format, must match the DAC: `Philips` (standard I2S: MAX98357A, PCM5102A with FMT low), `MSB` (left-justified: MAX98357B, PCM5102A with FMT high) or `PCM` (short frame sync). With the wrong one between Philips and MSB every sample is shifted by one bit: loud passages distort, or the whole output is noisy. |
| `CONFIG_I2S2_MCLK_IO` | int | `-1` | GPIO number for the master clock of codecs that need one; `-1` does not output it. On ESP32 only GPIO 0, 1 and 3 can output MCLK (another pin makes `i2s_init()` fail). |
| `CONFIG_I2S2_MCLK_FREQ` | choice | `256 x sample rate` | MCLK frequency: 256, 384 or 512 x sample rate (shown when `CONFIG_I2S2_MCLK_IO` is set). |
| `CONFIG_I2S2_RINGBUF_SIZE_KB` | int | `32` | Size of the internal playback ringbuffer in Kilobytes. |
| `CONFIG_I2S2_RINGBUF_PREFETCH_KB` | int | `20` | Amount of data in Kilobytes required to prefetch before starting playback (1 to `CONFIG_I2S2_RINGBUF_SIZE_KB`). If the ringbuffer fills up first, or no more data arrives for one DMA duration (a sound shorter than the watermark), playback starts anyway. |

#### Playback Task and DMA (shared by all ports)

| Option | Type | Default Value | Description |
| :--- | :--- | :--- | :--- |
| `CONFIG_I2S_TASK_STACK_SIZE` | int | `4096` | Stack size of each port's playback task in bytes. |
| `CONFIG_I2S_TASK_PRIORITY` | int | `22` | FreeRTOS priority of the playback tasks. |
| `CONFIG_I2S_TASK_CORE` | choice | `Core 1` (dual-core), `Core 0` (single-core) | Core the playback tasks are pinned to: `Core 0`, `Core 1` (dual-core targets only) or `No affinity`. |
| `CONFIG_I2S_WRITE_CHUNK_BYTES` | int | `1440` | Maximum bytes taken from the ringbuffer per channel write; a multiple of 4 (checked at build time). |
| `CONFIG_I2S_DMA_DESC_NUM` | int | `6` | DMA descriptor count of each channel. |
| `CONFIG_I2S_DMA_FRAME_NUM` | int | `1023` | DMA frames per descriptor (4 bytes per frame, at most 4092 bytes per descriptor). |

The DMA buffers last descriptors x frames / sample rate (about 139 ms with the defaults at 44.1 kHz). When the ringbuffer stays empty that long, the DAC has run out: playback suspends (`Ringbuffer I2S<n> empty, suspending playback`) and waits for the prefetch watermark again.

#### Volume (shared by all ports)

| Option | Type | Default Value | Description |
| :--- | :--- | :--- | :--- |
| `CONFIG_I2S_VOLUME_DEFAULT` | int | `100` | Volume in % when a port starts. |
| `CONFIG_I2S_VOLUME_CURVE` | choice | `Logarithmic (dB)` | `Logarithmic (dB)`: gain = -`RANGE_DB` x (100 - volume) / 100 dB; `Linear amplitude`: gain = volume / 100. 0 % mutes with both. |
| `CONFIG_I2S_VOLUME_RANGE_DB` | int | `48` | Attenuation in dB at 1 % (20 to 90, logarithmic curve only). |

`CONFIG_I2S_PORT_COUNT` is derived (not shown in menuconfig): highest enabled port number + 1, used as the size of the internal port table.

## API Reference

To use the APIs, include the header file:
```c
#include "esp32_i2s.h"
```

### Initialization & Lifecycle

#### `esp_err_t i2s_init(void)`
- **Description**: Initializes enabled I2S hardware ports (`I2S_NUM_0`, `I2S_NUM_1`, `I2S_NUM_2`) according to Kconfig configurations. Spawns dedicated internal tasks and structures for data buffering and DMA processing.
- **Return**: `ESP_OK` if every enabled port started; `ESP_ERR_INVALID_STATE` if called a second time; `ESP_FAIL` if any port failed (the failing step is logged and ports that started keep running).

### Core Functions

#### `esp_err_t i2s_set_format(int port, uint32_t sample_rate, uint8_t channels)`
- **Description**: Sets the format of the PCM data written from now on: sample rate and channel count, 16-bit samples. A port starts as 44.1 kHz stereo. The clock and slots are changed in one disable / reconfigure / enable. Data still buffered from before the call is discarded instead of being played in the new format; data written while the call runs may be played in either format.
- **Parameters**:
  - `port`: The target I2S hardware port (`I2S_NUM_0`, `I2S_NUM_1` or `I2S_NUM_2`).
  - `sample_rate`: Frequency in Hz (e.g. 44100, 48000).
  - `channels`: `1` (mono, the same sample is sent to both slots) or `2` (interleaved stereo).
- **Return**: `ESP_OK`; `ESP_ERR_INVALID_ARG` if the port number is out of range, `sample_rate` is 0 or `channels` is not 1 / 2; `ESP_ERR_INVALID_STATE` if the port is not enabled or not initialized; otherwise the error of the channel disable / reconfiguration / enable (after a reconfiguration error the port keeps playing with the previous format). Safe to call while audio is playing: the playback task does not write to the channel during the reconfiguration.

#### `esp_err_t i2s_write_pcm(int port, const uint8_t *data, size_t len)`
- **Description**: Copies raw PCM bytes into the internal ringbuffer. The dedicated I2S task drains this buffer into the I2S DMA registers asynchronously. If the buffer is completely filled due to slow consumption, the driver temporarily enters the `DROPPING` state, ignoring incoming data until the buffer content drops below the prefetch watermark to avoid complete heap lockups.
- **Parameters**:
  - `port`: The target I2S hardware port (`I2S_NUM_0`, `I2S_NUM_1` or `I2S_NUM_2`).
  - `data`: Pointer to the buffer containing PCM raw bytes.
  - `len`: Length of the audio data buffer in bytes.
- **Return**: `ESP_OK`; `ESP_ERR_INVALID_ARG` / `ESP_ERR_INVALID_STATE` as above (`ESP_ERR_INVALID_ARG` also for `data == NULL` with `len > 0`); `ESP_ERR_INVALID_SIZE` if `len` is not whole frames of the current format (2 bytes mono, 4 bytes stereo) or larger than the whole ringbuffer; `ESP_ERR_NO_MEM` if the data was dropped (ringbuffer full or draining).
#### `esp_err_t i2s_set_volume(int port, uint8_t percent)`
- **Description**: Sets the playback volume of a port in %. Never blocks, so it can be called from the Bluetooth stack task (e.g. on an AVRCP absolute volume command).
- **Parameters**:
  - `port`: The target I2S hardware port (`I2S_NUM_0`, `I2S_NUM_1` or `I2S_NUM_2`).
  - `percent`: 0 ~ 100; 0 mutes, 100 plays the data unchanged.
- **Return**: `ESP_OK`; `ESP_ERR_INVALID_ARG` if the port number is out of range or `percent` is above 100; `ESP_ERR_INVALID_STATE` if the port is not enabled or not initialized.

- Argument errors of all functions (bad port, NULL data) are logged once (the first occurrence only), so a bad call in the audio path does not flood the log.

## Usage Example

The following code illustrates a complete application initializing the I2S subsystem, writing raw PCM frames, and dynamically changing the playback format.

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
    if (i2s_init() != ESP_OK) {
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
    i2s_set_format(I2S_NUM_0, sample_rate_441, 1);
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
    i2s_set_format(I2S_NUM_0, sample_rate_48, 1);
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
