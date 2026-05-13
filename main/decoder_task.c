/*
 * Decoder Task - Decodes MP3 or AAC frames to PCM (selected by current_format).
 */

#include "decoder_task.h"
#include <stdlib.h>
#include "esp_log.h"
#include "esp_aac_dec.h"
#include "esp_mp3_dec.h"
#include "freertos/task.h"
#include "led_control.h"
#include "stream_config.h"   // current_format
#include "process_audio.h"   // fMusic

static const char *TAG = "DECODER_TASK";

extern volatile uint8_t switch_sel;

/* Helper: decodes a single complete audio frame using the format selected by
 * current_format (FMT_MP3 -> mp3_decoder, FMT_AAC -> aac_decoder). */
static void decode_frame(uint8_t *frame_data, size_t frame_size)
{
    static uint8_t *pcm_buffer = NULL;
    static int pcm_buffer_size = 8192; // HE-AAC/SBR outputs 2048 samp/ch/frame = 8192 bytes
    static bool first_decode = true;
    static uint32_t success_count = 0;
    static uint32_t fail_count = 0;

    // Discard stale frames from the previous station's codec.
    // The ring buffer may still hold frames for the old format when current_format changes.
    // Feeding them to the wrong decoder corrupts its state even after reset (the decoder
    // silently accepts partial bytes, leaving internal state dirty for valid frames later).
    // Sync word byte-1 bits[2:1]: 00 = AAC ADTS (no MPEG layer), 02 = MPEG Layer III (MP3).
    if (current_format == FMT_AAC && (frame_data[1] & 0x06) != 0x00) return;
    if (current_format == FMT_MP3 && (frame_data[1] & 0x06) == 0x00) return;

    // Pick decoder based on current_format
    void *handle;
    const char *fmt_name;
    if (current_format == FMT_MP3) {
        handle    = mp3_decoder;
        fmt_name  = "MP3";
    } else {
        handle    = aac_decoder;
        fmt_name  = "AAC";
    }

    if (!handle) {
        ESP_LOGE(TAG, "%s decoder not initialized", fmt_name);
        return;
    }

    // Allocate PCM buffer on first call
    if (!pcm_buffer) {
        pcm_buffer = malloc(pcm_buffer_size);
        if (!pcm_buffer) {
            ESP_LOGE(TAG, "PCM buffer allocation error");
            return;
        }
    }

    esp_audio_dec_in_raw_t in_frame = {
        .buffer   = frame_data,
        .len      = frame_size,
        .consumed = 0,
    };
    esp_audio_dec_out_frame_t out_frame = {
        .buffer       = pcm_buffer,
        .len          = pcm_buffer_size,
        .decoded_size = 0,
    };

    esp_audio_err_t ret = (current_format == FMT_MP3)
        ? esp_mp3_dec_decode(handle, &in_frame, &out_frame, &dec_info)
        : esp_aac_dec_decode(handle, &in_frame, &out_frame, &dec_info);

    // Resize buffer if needed and retry
    if (ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
        pcm_buffer_size = out_frame.needed_size;
        uint8_t *new_buffer = realloc(pcm_buffer, pcm_buffer_size);
        if (new_buffer) {
            pcm_buffer = new_buffer;
            out_frame.buffer = pcm_buffer;
            out_frame.len    = pcm_buffer_size;
            ret = (current_format == FMT_MP3)
                ? esp_mp3_dec_decode(handle, &in_frame, &out_frame, &dec_info)
                : esp_aac_dec_decode(handle, &in_frame, &out_frame, &dec_info);
        }
    }

    if (ret == ESP_AUDIO_ERR_OK && out_frame.decoded_size > 0) {
        if (first_decode) {
            ESP_LOGI(TAG, "First %s frame decoded! SR:%d CH:%d BPS:%d Size:%d",
                     fmt_name, dec_info.sample_rate, dec_info.channel,
                     dec_info.bits_per_sample, out_frame.decoded_size);
            first_decode = false;
        }
        // Derive effective output sample rate from decoded frame size.
        // The esp_audio_codec AAC decoder may report dec_info.sample_rate as the
        // SBR-upsampled rate (e.g. 44100) even when it outputs only 1024 samples/ch
        // (not the 2048 expected for full SBR). Using dec_info.sample_rate directly
        // would set fMusic to 2x the true rate, draining the PCM buffer twice as fast.
        // Fix: read the true core rate from the ADTS header (byte 2 bits[5:2]) which
        // always carries the actual encoded sample rate regardless of SBR.
        // Formula: effective_sr = (samples_per_channel) * adts_core_sr / 1024
        //   AAC-LC  22050 Hz:  1024 samp/ch -> effective_sr = 22050 Hz
        //   AAC-LC  44100 Hz:  1024 samp/ch -> effective_sr = 44100 Hz
        //   HE-AAC (full SBR): 2048 samp/ch, adts=22050 -> effective_sr = 44100 Hz
        //   MP3: uses dec_info.sample_rate directly (no ADTS header)
        long effective_sr;
        if (current_format == FMT_AAC
                && dec_info.channel > 0 && dec_info.bits_per_sample > 0) {
            static const int adts_sr_table[] = {96000,88200,64000,48000,44100,32000,
                                                24000,22050,16000,12000,11025,8000,7350};
            int sri = (frame_data[2] >> 2) & 0x0F;
            int adts_core_sr = (sri < 13) ? adts_sr_table[sri] : dec_info.sample_rate;
            int spc = out_frame.decoded_size
                      / (dec_info.channel * (dec_info.bits_per_sample / 8));
            effective_sr = (spc > 0) ? (long)spc * adts_core_sr / 1024
                                     : adts_core_sr;
        } else {
            effective_sr = dec_info.sample_rate;
        }
        if (effective_sr > 0 && effective_sr != fMusic) {
            ESP_LOGI(TAG, "fMusic %ld -> %ld Hz (dec_sr=%d decoded=%d)",
                     fMusic, effective_sr, dec_info.sample_rate, out_frame.decoded_size);
            fMusic = effective_sr;
        }

        success_count++;
        if (xRingbufferSend(pcm_ringbuf, pcm_buffer, out_frame.decoded_size, pdMS_TO_TICKS(6000)) != pdTRUE) {
            ESP_LOGW(TAG, "PCM ringbuffer full!");
        }
        if (success_count % 1000 == 0) {
            ESP_LOGI(TAG, "Decode: %lu frames OK", success_count);
        }
    } else {
        fail_count++;
        if (fail_count <= 10 || fail_count % 100 == 0) {
            ESP_LOGW(TAG, "Decode FAIL #%lu (%s): ret=%d, size=%zu, decoded=%d, consumed=%d, first_bytes=%02X %02X %02X %02X (successes=%lu)",
                     fail_count, fmt_name, ret, frame_size, out_frame.decoded_size, in_frame.consumed,
                     frame_data[0], frame_data[1], frame_data[2], frame_data[3], success_count);
        }
    }
}

/* Decoder task: pulls complete frames from the ringbuffer and feeds the
 * decoder selected by current_format (FMT_MP3 or FMT_AAC).
 * On station or format change: flushes all queued frames and resets the
 * active decoder before resuming, so bitrate/codec transitions are clean. */
void decoder_task(void *pvParameters)
{
    ESP_LOGI(TAG, "Decoder task on core %d", xPortGetCoreID());

    size_t item_size = 0;
    static uint32_t frames_received = 0;
    uint8_t last_switch_sel = switch_sel;
    stream_format_t last_fmt = current_format;

    while (1) {
        uint8_t *frame = (uint8_t *)xRingbufferReceive(frame_ringbuf, &item_size, pdMS_TO_TICKS(1000));
        if (frame != NULL) {
            frames_received++;

            uint8_t cur_sw = switch_sel;
            stream_format_t cur_fmt = current_format;

            if (cur_sw != last_switch_sel || cur_fmt != last_fmt) {
                // Station or format changed: discard this frame, drain the rest, reset decoder.
                vRingbufferReturnItem(frame_ringbuf, (void *)frame);
                uint8_t *stale;
                size_t stale_size;
                while ((stale = (uint8_t *)xRingbufferReceive(frame_ringbuf, &stale_size, 0)) != NULL) {
                    vRingbufferReturnItem(frame_ringbuf, (void *)stale);
                }
                if (cur_fmt == FMT_MP3) {
                    esp_mp3_dec_reset(mp3_decoder);
                } else {
                    esp_aac_dec_reset(aac_decoder);
                }
                ESP_LOGI(TAG, "Flush+reset %s: sw %d->%d fmt %d->%d",
                         cur_fmt == FMT_MP3 ? "MP3" : "AAC",
                         last_switch_sel, cur_sw, last_fmt, cur_fmt);
                last_switch_sel = cur_sw;
                last_fmt = cur_fmt;
                continue;
            }

            if (frames_received % 1000 == 0) {
                ESP_LOGI(TAG, "Frames received: %lu", frames_received);
            }
            decode_frame(frame, item_size);
            vRingbufferReturnItem(frame_ringbuf, (void *)frame);
        } else {
            // Frame wait timeout: flash white LED
            led_flash(255, 255, 255, 50);
            // delay some further time to allow the ring buffer to fill up (50% in 0.5 s @ 256 kbps)
            // no, not necessary to fill up, the buffer just handles peaks of data
            //vTaskDelay(pdMS_TO_TICKS(450));
        }
    }
}
