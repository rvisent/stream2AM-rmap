/*
 * Decoder Task - Decodes MP3 and AAC frames to PCM
 */

#ifndef DECODER_TASK_H
#define DECODER_TASK_H

#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"
#include "esp_audio_dec.h"

#define FRAME_RINGBUF_SIZE (32 * 1024) // 32 KB ring buffer for complete encoded frames (AAC ADTS or MP3)

// Ringbuffers and decoders (defined in main.c). The decoder task picks
// between aac_decoder and mp3_decoder based on the current_format global
// declared in stream_config.h.
extern RingbufHandle_t frame_ringbuf;
extern RingbufHandle_t pcm_ringbuf;
extern esp_audio_dec_handle_t aac_decoder;
extern esp_audio_dec_handle_t mp3_decoder;
extern esp_audio_dec_info_t dec_info;

// Task function
void decoder_task(void *pvParameters);

#endif // DECODER_TASK_H
