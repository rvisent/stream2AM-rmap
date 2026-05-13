/*
 * Icecast Task - continuous HTTP/HTTPS streaming with adaptive burst drain,
 *                inline frame extraction (MP3 ADTS-like + AAC ADTS) and
 *                automatic reconnect.
 */

#ifndef ICECAST_TASK_H
#define ICECAST_TASK_H

#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"

#ifdef __cplusplus
extern "C" {
#endif

// Audio frames extracted by this task are pushed into this ringbuffer.
extern RingbufHandle_t frame_ringbuf;

/**
 * @brief FreeRTOS task: streams from stream_config[switch_sel].url, drains the
 *        burst-on-connect, then continuously extracts frames into
 *        frame_ringbuf until the user changes switch_sel or the connection
 *        drops. Reconnects automatically with bounded backoff.
 *
 * Sets current_format from stream_config[switch_sel].format on each connection
 * so the decoder picks the right codec (MP3 vs AAC).
 *
 * @param pvParameters Unused (NULL).
 */
void icecast_task(void *pvParameters);

#ifdef __cplusplus
}
#endif

#endif // ICECAST_TASK_H
