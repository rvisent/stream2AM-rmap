/*
 * ESP32-S3 Internet Radio Stream Reader - Audio Processing
 * modified by Roberto Visentin (2025) to output upsampled sigma-delta stream
 *  with I2S to broadcast AM radio
 */

#include "process_audio.h"
#include "esp_log.h"
#include <stdlib.h>
#include "driver/i2s_std.h"
#include "../i2s_private.h" // for i2s_chan_handle_t structure access (tx_handle->curr_mclk_hz)
#include "led_control.h"
#include <math.h> // for sin()

static const char *TAG = "AUDIO_PROC";
static uint8_t *pEncodedData = NULL;
static long prev_audio_sample = 0;
static long tFrac_Q15 = 0;
uint8_t s_volume = 32;    // volume 0..127, 16 = unity (1.0) in Q4
static uint8_t outBuf[16];  // partial output sequence container
static uint8_t outIdx = 0;
static long z1 = 0, z2 = 0;  // sigma-delta history variables
static uint8_t nullBuf[512] = {0}; // for writing zeros to I2S when no data to send

// I2S channel handle (nuove API)
static i2s_chan_handle_t tx_handle = NULL;

long fRF = 960000; // carrier RF frequency (half of I2S sampling frequency)
volatile long fMusic = 48000; // decoded-stream sample rate; written by the decoder.

extern volatile uint8_t switch_sel; // used in SIN_TEST
extern volatile uint8_t opt_jumper_on; // used to enable SIN_TEST

/* Task audio process */
void audio_process_task(void *pvParameters)
{
    RingbufHandle_t pcm_ringbuf = (RingbufHandle_t)pvParameters;
    size_t bytes_written = 0;
    size_t item_size = 0;
    uint8_t *pcm_data;  // Used for all test and normal blocks
    static uint32_t success_count = 0;
    static uint32_t timeout_count = 0;
    uint8_t last_switch_sel = switch_sel;

    ESP_LOGI(TAG, "Audio task started on core %d", xPortGetCoreID());

    // New I2S API for ESP-IDF 5.x
    uint32_t sample_rate = fRF*2/32;  // fRF*2 because of sigma-delta 2x oversampling, 32 bits per sample output (47.5 kHz at 760 kHz RF, 48 @ 768, 60 @ 960)
    // I2S channel configuration with 16384 bytes DMA buffer
    i2s_chan_config_t chan_cfg = {      // I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER)
        .id = I2S_NUM_1,
        .role = I2S_ROLE_MASTER,
        .dma_desc_num = 8,              // default 6
        .dma_frame_num = 512,           // default 240
        .auto_clear_after_cb = true,    // default false
        .auto_clear_before_cb = false,
        .allow_pd = false,
        .intr_priority = 3,             // default 0 (automatic), but we want a priority higher than Wi-Fi (intr_priority 2)
    };

    // Create TX channel
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &tx_handle, NULL));

    // I2S standard configuration
    i2s_std_config_t std_cfg = {
        .clk_cfg = {
            .sample_rate_hz = sample_rate,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .mclk_multiple = I2S_MCLK_MULTIPLE_256,
        },
        .slot_cfg = {
             .data_bit_width = I2S_DATA_BIT_WIDTH_16BIT,
             .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO,
             .slot_mode = I2S_SLOT_MODE_STEREO,
             .slot_mask = I2S_STD_SLOT_BOTH,
             .ws_width = I2S_DATA_BIT_WIDTH_16BIT,
             .ws_pol = 0,
             .bit_shift = 0,
             .left_align = 1,
             .big_endian = 1,
             .bit_order_lsb = 0
        },
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = I2S_GPIO_UNUSED,
            .ws = I2S_GPIO_UNUSED,
            .dout = 17,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };

    ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx_handle, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_enable(tx_handle));

    // get real rate for good interpolation
    //i2s_get_real_rate(&apll_data);
    ESP_LOGI(TAG, "f_I2S = %u", tx_handle->curr_mclk_hz/2/I2S_MCLK_MULTIPLE_256);

    // allocate memory for sigma-delta encoded data
    pEncodedData = (uint8_t *)malloc(ENCDATA_BUFSIZE);
    if (!pEncodedData) {
        ESP_LOGE(TAG, "pEncodedData malloc error");
        return;
    }

    outIdx = 0;
    tFrac_Q15 = 0;
    z1 = z2 = 0;

#if DUMP_BLOCK
    static int delay=1000;
#endif

#if TRIANGLE_TEST
    int i;
    long d;
    uint8_t *p;
    size_t encoded_size;
    int cnt = 0;
    pcm_data = malloc(4096);    // ok, not freed...
    for (i=0; i<1024; i++) {
        // triangle +/-16384
        if (i<=256) d = i*64;
        else if (i<=768) d = 32768-i*64;
        else d = -65536+i*64;
        p = pcm_data+i*4;
        *p = *(p+2) = (uint8_t)d;
        *(p+1)=*(p+3) = (uint8_t)(d>>8);
    }
    item_size = 4096;

    ESP_LOGI(TAG, "entering loop");
    s_volume = 32;  // volume = 2 in Q4, so we run full-scale triangle
    for (;;) {
        encoded_size = sigma_delta_encode(pcm_data, item_size, 48000);
        if (i2s_channel_write(tx_handle, pEncodedData, encoded_size, &bytes_written, portMAX_DELAY) != ESP_OK)
            ESP_LOGE(TAG, "i2s_channel_write error");
        else {
            if (cnt++ > 100) {
                cnt = 0;
                ESP_LOGI(TAG, "looping");
            }
        }
    }

#elif SEQUENCE_TEST

    int i;
    long d;
    uint8_t *p;
    size_t encoded_size;
    int cnt = 0;
    // test sequence: first a 32-bit packet all 1s
    // then increasing-width packets (MSB first, so starts with 0s — contrasts with the preceding 1s)
    // then a 32-bit packet all 0s
    // then a 1010... pattern starting with 1 (contrasts with preceding 0s) ending with 0 (contrasts with following 1s)
    // repeats...
    pEncodedData[0] = 0xFF; pEncodedData[1] = 0xFF; pEncodedData[2] = 0xFF; pEncodedData[3] = 0xFF;
    pEncodedData[4] = 1; pEncodedData[5] = 3; pEncodedData[6] = 7; pEncodedData[7] = 0x0F;
    pEncodedData[8] = 0x1F; pEncodedData[9] = 0x3F; pEncodedData[10] = 0x7F; pEncodedData[11] = 0xFF;
    pEncodedData[12] = 0; pEncodedData[13] = 0; pEncodedData[14] = 0; pEncodedData[15] = 0;
    pEncodedData[16] = 0xAA; pEncodedData[17] = 0xAA; pEncodedData[18] = 0xAA; pEncodedData[19] = 0xAA;
    encoded_size = 20;

    ESP_LOGI(TAG, "entering loop");
    for (;;) {
        if (i2s_channel_write(tx_handle, pEncodedData, encoded_size, &bytes_written, portMAX_DELAY) != ESP_OK)
            ESP_LOGE(TAG, "i2s_channel_write error");
        else {
            if (cnt++ > 10000) {
                cnt = 0;
                ESP_LOGI(TAG, "looping");
            }
        }
    }

#else

    for (;;) {
        if (!opt_jumper_on) {
            // normal operation: get PCM data from ringbuffer
            // 2048 bytes become in the worst case 2048*2.84 = 5816 bytes, that fit well in the 8192 bytes encoded data buffer
            pcm_data = (uint8_t *)xRingbufferReceiveUpTo(pcm_ringbuf, &item_size, 0 /*pdMS_TO_TICKS(1)*/, 2048);
            if (pcm_data != NULL) {
                size_t encoded_size;
                success_count++;
#if DUMP_BLOCK
                if (delay-- == 0) {
                    // dump block to serial
                    int k;
                    // insert markers
                    ets_write_char_uart('\r');
                    ets_write_char_uart('\n');
                    ets_write_char_uart(0);
                    ets_write_char_uart(0);
                    for (k=0; k<item_size; k++)
                        ets_write_char_uart(pcm_data[k]);
                    ets_write_char_uart(0);
                    ets_write_char_uart(0);
                    ets_write_char_uart('\r');
                    ets_write_char_uart('\n');
                }
#endif

                uint8_t cur_sw = switch_sel;
                if (cur_sw != last_switch_sel) {
                    // Station changed: discard this frame and drain the rest
                    vRingbufferReturnItem(pcm_ringbuf, (void *)pcm_data);
                    uint8_t *stale;
                    size_t stale_size;
                    while ((stale = (uint8_t *)xRingbufferReceive(pcm_ringbuf, &stale_size, 0)) != NULL) {
                        vRingbufferReturnItem(pcm_ringbuf, (void *)stale);
                    }
                    last_switch_sel = cur_sw;
                }

                // now encode sigma-delta and write to I2S
                encoded_size = sigma_delta_encode(pcm_data, item_size, fMusic);
                i2s_channel_write(tx_handle, pEncodedData, encoded_size, &bytes_written, portMAX_DELAY);
                // return item to ringbuffer to free memory
                vRingbufferReturnItem(pcm_ringbuf,(void *)pcm_data);
            }
            else {
                // Buffer was empty: write zeros to I2S to avoid under-run and get a clean carrier
                // Do so until the ring buffer size is full at 75%, so it will self balance
                // Turn on the red LED during this time
                led_set_color(255, 0, 0);
                while (xRingbufferGetCurFreeSize(pcm_ringbuf) > PCM_RINGBUF_SIZE / 4) {
                    size_t encoded_size = sigma_delta_encode(nullBuf, sizeof(nullBuf), fMusic);
                    i2s_channel_write(tx_handle, pEncodedData, encoded_size, &bytes_written, portMAX_DELAY);
                }
                led_off();
                timeout_count++;

                // log timeouts every 100 occurrences to avoid flooding logs 
                if (timeout_count % 100 == 0)
                    ESP_LOGI(TAG, "pcm_ringbuf tmout: success=%u, timeout=%u", success_count, timeout_count);
            }
        }
        else {
            // SIN_TEST: generate sine wave at frequency selected by switch
            static uint8_t cur_switch_sel = 0xFF;
            static uint8_t *sin_data = NULL;

            // assume a suitable audio sample rate to get standard frequencies with integer periods in the 1024-sample test buffer
            // 51200 Hz gives us a 20 ms duration, or 50 Hz steps with 1024-sample buffer
            
            // if selection changed and initially, compute waveform and place on buffer
            if (cur_switch_sel != switch_sel) {
                ESP_LOGI(TAG, "SIN_TEST: switch_sel = %d", switch_sel);
                cur_switch_sel = switch_sel;
                // recompute buffer with new frequency (allocate if necessary)
                if (sin_data == NULL) {
                    sin_data = malloc(4096);    // ok, never freed...
                    if (!sin_data) {
                        ESP_LOGE(TAG, "sin_data malloc error");
                        return;
                    }
                }
                int16_t *p = (int16_t *)sin_data;
                // sinusoid with frequency depending on switch_sel
                // we want a whole number of periods in 20 ms. With 20 periods we get 1000 Hz
                float sin_arg = 2*M_PI/1024; 
                switch(switch_sel) {
                    case 1: sin_arg *= 2; break;   // 100 Hz
                    case 2: sin_arg *= 6; break;   // 300 Hz
                    case 3: sin_arg *= 12; break;  // 600 Hz
                    case 4: sin_arg *= 20; break;  // 1 kHz
                    case 5: sin_arg *= 40; break;  // 2 kHz
                    case 6: sin_arg *= 70; break;  // 3.5 kHz
                    case 7: sin_arg *= 100; break; // 5 kHz
                    default: ;  // case 0, just one full period in 1024 samples (50 Hz)
                }
                for (int i=0; i<1024; i++) {
                    // sinusoid, amp 16384
                    // 1024 samples at 51200 Hz = 20 ms
                    int16_t d = (int16_t)(16384.0 * sin(sin_arg*i));
                    // the buffer expects stereo interleaved, so duplicate the sample in both channels
                    *p++ = d;
                    *p++ = d;
                }
                s_volume = 25;  // volume = 1.56 in Q4, so we run ~80% AM depth
            }

            // play waveform
            item_size = 4096;
            size_t encoded_size = sigma_delta_encode(sin_data, item_size, 51200);
            if (i2s_channel_write(tx_handle, pEncodedData, encoded_size, &bytes_written, portMAX_DELAY) != ESP_OK)
                ESP_LOGE(TAG, "i2s_channel_write error");
            else {
                static int cnt = 0;
                if (cnt++ > 500) {
                    cnt = 0;
                    ESP_LOGI(TAG, "looping");
                }
            }

            // empty the ringbuffer to avoid error logs about it filling up while we're in SIN_TEST
            // use a buffer size allowing to clear more than 20 ms of audio at 48 kHz (the maximum audio rate)
            // the minimum is 48000*4*0.02 = 3840 bytes, so we use 4096
            // no timeout!
            pcm_data = (uint8_t *)xRingbufferReceiveUpTo(pcm_ringbuf, &item_size, 0, 4096);
            if (pcm_data != NULL) {
                vRingbufferReturnItem(pcm_ringbuf,(void *)pcm_data);
            }
        }
    }
#endif

}


// Sigma-Delta encode audio data
// data: input PCM audio data (interleaved stereo, 16 bit little endian)
// returned data size is ~fRF/16/fMusic times input size
//   because we eat multiples of one stereo sample (4 bytes) @ fMusic (22.05-48 kHz)
//   and output 4 encoded bytes at a rate fRF/16 (32 bits with 16 bits payload, interleaved with zeroes)
// so, for example, for fRF=960kHz and fMusic=48kHz, output size is 60/48 = 1.25 times input size
// for fRF=1000 kHz and fMusic=22.05 kHz, output size is 1000/16/22.05 = 2.84 times input size
size_t sigma_delta_encode(uint8_t *data, size_t item_size, int fAudio)
{
    int i,j;
    long audio_sample, audio_resampled;
    long tStep_Q15;
    long d;

    // fMusic is volatile (set by decoder); the interpolator is stateless
    // w.r.t. tStep_Q15, so we can pick up rate changes on every call without
    // resetting tFrac_Q15 / prev_audio_sample.
    tStep_Q15 = (long)(((fAudio<<15)+fRF/2)/fRF);   // step in Q15 with rounding

    // pick one stereo sample at a time    
    for (i=j=0; i<item_size; i+=4) {
        // build one mono sample
        audio_sample = *(int16_t *)(data+i);
        audio_sample += *(int16_t *)(data+i+2);

        // add slight high-pass noise to improve performance in silence
        // hoped to put in fast loop below, but it saturates CPU
        static int16_t prev_noise;
        int16_t cur_noise = (int16_t)(rand() & 0xFFFF); // random noise in -32768..32767
        audio_sample += (cur_noise-prev_noise) >> 10;
        prev_noise = cur_noise;

#if !TRIANGLE_TEST
        if (!opt_jumper_on) {   // don't compress also for SIN_TEST
            // compressor based on peak detection
            long abs_sample = abs(audio_sample);
            static long peak = 20000;
            // separate formula for high and slow sample rates
            // high rates: 44100 and 48000 Hz
            if (fMusic > 32000) {
                if (abs_sample > peak) {
                    peak = (peak*3 + abs_sample) >> 2; // very fast risetime, because peaks are not continuous
                } else {
                    // decay peak
                    peak = peak*32767 >> 15; // decay time = ~ 680 ms
                    if (peak < 20000)
                        peak = 20000; // avoid going too high with gain
                }
            }
            else {
                // low rates like 22050 Hz, use time constants divided by 2
                if (abs_sample > peak) {
                    peak = (peak + abs_sample) >> 1; // very fast risetime, because peaks are not continuous
                } else {
                    // decay peak
                    peak = peak*32766 >> 15; // decay time = ~ 680 ms
                    if (peak < 20000)
                        peak = 20000; // avoid going too high with gain
                }
            }
            // audio sample is max 65536, so minimum s_volume is 9 for very high levels (gain 0.56)
            // keep s_volume at max 32 (gain 2.0) for low levels
            s_volume = (uint8_t) (640000L / peak);
        }
#endif // !TRIANGLE_TEST

        // apply volume and saturation to +/-65536 (we have added two channels)
        // volume is 0..127, allow multiplication by 8
        audio_sample = (audio_sample*s_volume) >> 4;
        if (audio_sample < -65536)
            audio_sample = -65536;
        else if (audio_sample > 65535)
            audio_sample = 65535;

        // interpolate to samples @fRF
        // frac_time is Q15
        while (tFrac_Q15 < 32768) {
            audio_resampled = ((prev_audio_sample<<15)+(audio_sample-prev_audio_sample)*tFrac_Q15) >> 15;
            tFrac_Q15 += tStep_Q15;

            // encode current sample
            // we map audio sample to output range 0.0-1.0 for the RF
            // now audio is Q16 (Q15 native in range +/-1.0, one bit added by average of stereo channels without division)
            // we interpret as Q17, so range becomes +/-0.5, and add Q17(0.5)=65536 to shift to 0..1.0;
            audio_resampled += 65536L;
            d = audio_resampled - (2*z1 - z2);
            // saturate at +/-10
            if (d > 1310720L)
                d = 1310720L;
            else if (d < -1310720L)
                d = -1310720L;

            // set output bit
            outBuf[outIdx++] = (d > 0) ? 255:0;

            // update z^-2, z^-1 = out-d
            z2 = z1;
            z1 = ((d > 0) ? 131072L:0) - d;

            // if we have a full buffer, we can fill an I2S stereo sample (32 bits)
            if (outIdx == 16) {
                uint8_t *p = pEncodedData+j;
                // all bits in even positions are zero
                *p++ = (outBuf[0]&0x80)  | (outBuf[1]&0x20)  | (outBuf[2]&0x08)  | (outBuf[3]&0x02);
                *p++ = (outBuf[4]&0x80)  | (outBuf[5]&0x20)  | (outBuf[6]&0x08)  | (outBuf[7]&0x02);
                *p++ = (outBuf[8]&0x80)  | (outBuf[9]&0x20)  | (outBuf[10]&0x08) | (outBuf[11]&0x02);
                *p   = (outBuf[12]&0x80) | (outBuf[13]&0x20) | (outBuf[14]&0x08) | (outBuf[15]&0x02);
                outIdx = 0;
                j += 4;
                if (j > ENCDATA_BUFSIZE-4) {
                    ESP_LOGE(TAG, "pEncodedData overflow, item_size=%u, i=%d", item_size, i);
                    j = ENCDATA_BUFSIZE-4;
                }
            }
        }

        // copy current sample to previous and adjust frac_time_Q15, removing one sample time
        prev_audio_sample = audio_sample;
        tFrac_Q15 -= 32768;
    }

    return j;
}
