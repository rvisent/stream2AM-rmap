/*
 * ESP32-S3 Internet Radio Stream Reader - Audio Processing
 * PCM audio processing task management
 */

#pragma once

#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"

#ifdef __cplusplus
extern "C" {
#endif

// Configuration
#define SAMPLES_PER_PACKET 100  // number of audio samples per packet passed to encoding (interleaved stereo)
#define ENCDATA_BUFSIZE 8192    // encoded data buffer size
#define TRIANGLE_TEST 0         // if 1, send triangular wave at 46.875 Hz (1024 stereo samples at 48 kHz)
#define SEQUENCE_TEST 0         // if 1, send several bit sequences for testing
#define DUMP_BLOCK 0            // if 1, dumps block #1000 to serial

#define PCM_RINGBUF_SIZE (32 * 4096) // 128 KB ring buffer for decoded PCM audio

/**
 * Decoded-stream sample rate (Hz). Read by sigma_delta_encode() each call
 * to recompute the interpolation step (tStep_Q15); written by the decoder
 * as soon as it has the first frame's parameters. Default 48000.
 * Typical values across the 8 stations: 22050, 44100, 48000.
 */
extern volatile long fMusic;

/**
 * @brief FreeRTOS task for audio processing
 * @param pvParameters Ring buffer from which to read PCM data (RingbufHandle_t)
 */
void audio_process_task(void *pvParameters);

/**
 * @brief Function for sigma-delta mono encoding of PCM audio data
 * @param data PCM audio data (interleaved stereo, 16 bit little endian)
 * @param item_size Size of PCM data in bytes
 * @return Size of encoded data in bytes
 */
size_t sigma_delta_encode(uint8_t *data, size_t item_size, int fAudio);

#ifdef __cplusplus
}
#endif
