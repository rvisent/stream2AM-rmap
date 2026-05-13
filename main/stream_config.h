/*
 * Stream Configuration - lista delle 8 stazioni radio selezionabili
 *                        dallo switch rotativo (3 bit, 0..7).
 *
 * URL e codec sono validati offline con tools/fetch_stream.py.
 * L'array stream_config[] e' definito in main.c.
 */

#ifndef STREAM_CONFIG_H
#define STREAM_CONFIG_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    FMT_MP3 = 0,
    FMT_AAC = 1,
} stream_format_t;

typedef struct {
    const char     *url;     // URL Icecast/Shoutcast (HTTP o HTTPS, redirect 30x ammessi)
    stream_format_t format;  // codec atteso
    const char     *name;    // nome stazione per i log
} stream_config_t;

extern const stream_config_t stream_config[8];

/**
 * Codec of the stream currently being fed into the decoder. Read by the
 * decoder task to pick MP3 vs AAC; written by whoever opens the connection
 * (currently the HLS pipeline keeps it FMT_AAC). Default FMT_AAC keeps the
 * existing pipeline unchanged.
 */
extern volatile stream_format_t current_format;

#ifdef __cplusplus
}
#endif

#endif // STREAM_CONFIG_H
