/*
 * Icecast Task - continuous HTTP/HTTPS streaming with adaptive burst drain,
 *                inline frame extraction (MP3 + AAC ADTS) and reconnect.
 *
 * One task per system; every iteration of the outer loop:
 *   1. reads stream_config[switch_sel] to pick URL + codec
 *   2. opens HTTP/HTTPS connection (redirects followed automatically)
 *   3. dumps ICY response headers
 *   4. drain_to_sync: discard all preamble (pre-roll, ID3 tags, etc.) until
 *      three consecutive valid frame headers are found
 *   5. inline frame extraction loop until switch change or disconnect
 *   6. closes; on disconnect uses backoff before reopening, on switch change
 *      reconnects immediately
 */

#include "icecast_task.h"
#include <string.h>
#include <stdlib.h>
#include "esp_log.h"
#include "esp_http_client.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "stream_config.h"

static const char *TAG = "ICECAST";

// HTTP buffer size: small (16 KB), the stream is continuous so we don't need
// huge chunks. Smaller buffer -> lower latency budget.
#define HTTP_BUF_SIZE        (16 * 1024)

// During sync acquisition (before the first valid three-frame run is found), keep
// this many bytes from the tail of each unsuccessful chunk and prepend them to the
// next read. This ensures that a real sync near the end of a chunk is always
// rechecked with enough room for three-header validation.
// Must be > 2 * max_frame_size (max ~836 bytes for 256 kbps / 44.1 kHz).
#define SYNC_CARRYOVER       2048

// Reconnect backoff: 0.5 -> 1 -> 2 -> 5 -> 5 ... seconds (capped).
#define RECONNECT_BACKOFF_INITIAL_MS 500
#define RECONNECT_BACKOFF_MAX_MS     5000

// User agent: some servers reject non-browser-looking clients.
#define USER_AGENT "Mozilla/5.0 stream2AM-rmap/1.0"

// Switch read - shared with rest of system (defined in main.c)
extern volatile uint8_t switch_sel;

// ---------- ID3v2 ----------

static size_t skip_id3v2_size(const uint8_t *data, size_t len)
{
    if (len < 10) return 0;
    if (data[0] != 'I' || data[1] != 'D' || data[2] != '3') return 0;
    // syncsafe int (7 bits per byte)
    uint32_t size = ((uint32_t)(data[6] & 0x7F) << 21) |
                    ((uint32_t)(data[7] & 0x7F) << 14) |
                    ((uint32_t)(data[8] & 0x7F) << 7)  |
                    ((uint32_t)(data[9] & 0x7F));
    return 10 + size;
}

// ---------- AAC ADTS ----------

// Returns frame length on valid ADTS sync, 0 otherwise.
static int parse_aac_frame_size(const uint8_t *d, size_t len)
{
    if (len < 7) return 0;
    if (d[0] != 0xFF) return 0;
    if ((d[1] & 0xF0) != 0xF0) return 0;
    if ((d[1] & 0x06) != 0)    return 0;  // layer must be 0 for ADTS
    int frame_length = ((d[3] & 0x03) << 11) | (d[4] << 3) | ((d[5] & 0xE0) >> 5);
    if (frame_length < 7 || frame_length > 8192) return 0;
    return frame_length;
}

// ---------- MPEG audio (MP3) ----------

// Bitrate tables [vGroup][layerIdx][brIdx]
//   vGroup:   0 = MPEG-1, 1 = MPEG-2 / MPEG-2.5
//   layerIdx: 0 = Layer I, 1 = Layer II, 2 = Layer III
//   brIdx:    0..15 (0 and 15 are invalid -> -1)
static const short mpeg_bitrate[2][3][16] = {
    {
        {0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448, -1},
        {0, 32, 48, 56,  64,  80,  96, 112, 128, 160, 192, 224, 256, 320, 384, -1},
        {0, 32, 40, 48,  56,  64,  80,  96, 112, 128, 160, 192, 224, 256, 320, -1},
    }, {
        {0, 32, 48, 56,  64,  80,  96, 112, 128, 144, 160, 176, 192, 224, 256, -1},
        {0,  8, 16, 24,  32,  40,  48,  56,  64,  80,  96, 112, 128, 144, 160, -1},
        {0,  8, 16, 24,  32,  40,  48,  56,  64,  80,  96, 112, 128, 144, 160, -1},
    },
};
// [versionId][srIdx]: versionId 0 = 2.5, 2 = 2, 3 = 1; srIdx 3 invalid.
static const int mpeg_samplerate[4][4] = {
    {11025, 12000,  8000, 0}, // 2.5
    {    0,     0,     0, 0}, // reserved
    {22050, 24000, 16000, 0}, // 2
    {44100, 48000, 32000, 0}, // 1
};

// Returns frame size on valid MPEG audio sync, 0 otherwise.
static int parse_mp3_frame_size(const uint8_t *d, size_t len)
{
    if (len < 4) return 0;
    if (d[0] != 0xFF) return 0;
    if ((d[1] & 0xE0) != 0xE0) return 0;
    int version_b = (d[1] >> 3) & 0x03;   // 0=2.5, 1=reserved, 2=2, 3=1
    int layer_b   = (d[1] >> 1) & 0x03;   // 0=reserved, 1=L3, 2=L2, 3=L1
    if (version_b == 1 || layer_b == 0) return 0;
    int v_group   = (version_b == 3) ? 0 : 1;        // 0=MPEG-1, 1=MPEG-2/2.5
    int layer_idx = 3 - layer_b;                     // 0=L1, 1=L2, 2=L3
    int br_idx    = (d[2] >> 4) & 0x0F;
    int sr_idx    = (d[2] >> 2) & 0x03;
    int padding   = (d[2] >> 1) & 0x01;
    int br_kbps   = mpeg_bitrate[v_group][layer_idx][br_idx];
    if (br_kbps <= 0) return 0;
    int sr        = mpeg_samplerate[version_b][sr_idx];
    if (sr <= 0) return 0;
    int frame_size;
    if (layer_idx == 0) {
        // Layer I: (12 * br/sr + pad) * 4
        frame_size = (12 * br_kbps * 1000 / sr + padding) * 4;
    } else {
        // Layer II/III
        int coef = (version_b == 3 || layer_idx == 1) ? 144 : 72;
        frame_size = coef * br_kbps * 1000 / sr + padding;
    }
    if (frame_size < 7 || frame_size > 8192) return 0;
    return frame_size;
}

// Generic dispatch.
static int parse_frame_size(stream_format_t fmt, const uint8_t *d, size_t len)
{
    return (fmt == FMT_MP3) ? parse_mp3_frame_size(d, len)
                            : parse_aac_frame_size(d, len);
}

// ---------- HTTP event handler (header dump) ----------

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    if (evt->event_id == HTTP_EVENT_ON_HEADER) {
        ESP_LOGI(TAG, "  %s: %s", evt->header_key, evt->header_value);
    }
    return ESP_OK;
}

// ---------- Frame extraction ----------

typedef struct {
    bool synced;        // have we ever found a valid sync in this connection?
} extractor_state_t;

// Require THREE consecutive valid frame headers before declaring sync.
//
// A single spurious valid-looking header appears roughly once per 5 KB of compressed
// audio payload; three in a row at the correct consecutive offsets is ~1 in 10^11 -
// essentially impossible. No tentative early-accept: candidates near the end of the
// buffer (where the 3rd header would fall outside) are silently skipped; the carryover
// in process_chunk ensures they are rechecked in the next chunk.
// Returns the offset of the first header, or len if no three-header sync found.
static size_t find_first_sync(stream_format_t fmt, const uint8_t *buf, size_t len)
{
    if (len < 8) return len;
    for (size_t off = 0; off + 4 <= len; off++) {
        if (buf[off] != 0xFF) continue;
        int fs1 = parse_frame_size(fmt, buf + off, len - off);
        if (fs1 <= 0) continue;
        size_t off2 = off + (size_t)fs1;
        if (off2 + 4 > len) continue;
        int fs2 = parse_frame_size(fmt, buf + off2, len - off2);
        if (fs2 <= 0) continue;
        size_t off3 = off2 + (size_t)fs2;
        if (off3 + 4 > len) continue;
        if (parse_frame_size(fmt, buf + off3, len - off3) > 0) return off;
    }
    return len;
}

// Read from the open HTTP connection, discarding everything (server pre-roll, ID3
// tags, any non-audio preamble) until three consecutive valid frame headers are
// confirmed in a row.  On success:
//   - buf[0..(ret-1)] contains data starting at the first valid header
//   - ret >= 2 full frames worth of bytes (guaranteed by find_first_sync's 3-header rule)
//   - the caller can immediately start the frame extraction loop with carry=ret
// Returns negative on error: -1=read/connection error, -2=switch changed.
//
// ID3v2 tags are fast-skipped using the size declared in their 10-byte header,
// so multi-MB tags (album art etc.) are consumed without scanning frame candidates
// inside them.  The 16 MB cap applies to non-ID3 preamble only.
static int drain_to_sync(esp_http_client_handle_t client,
                          uint8_t *buf, size_t buf_size,
                          stream_format_t fmt, uint8_t expected_switch)
{
    ESP_LOGI(TAG, "drain_to_sync: fmt=%d (%s)", (int)fmt, fmt == FMT_MP3 ? "MP3" : "AAC");
    size_t carry = 0;
    size_t total_discarded = 0;
    size_t id3_remaining = 0;   // bytes left in a large ID3 tag being fast-skipped
    const size_t MAX_PREAMBLE = 16 * 1024 * 1024;
    uint32_t iter = 0;

    while (total_discarded < MAX_PREAMBLE) {
        if ((switch_sel & 0x07) != expected_switch) return -2;

        int n = esp_http_client_read(client, (char *)buf + carry, buf_size - carry);
        if (n <= 0) {
            ESP_LOGW(TAG, "drain_to_sync: read error %d after %u KB",
                     n, (unsigned)(total_discarded / 1024));
            return -1;
        }
        size_t avail = carry + (size_t)n;
        carry = 0;
        iter++;

        // First 5 iterations: log n, avail, disc so we can see read sizes.
        if (iter <= 5) {
            ESP_LOGI(TAG, "drain[%u]: n=%d avail=%u disc=%u carry_was=%u",
                     iter, n, (unsigned)avail,
                     (unsigned)(total_discarded / 1024), (unsigned)(avail - (size_t)n));
        }

        // On the very first read: dump h1, h2, h3 positions to expose any
        // non-audio bytes between frames (ICY metadata, chunked boundaries, etc.).
        if (total_discarded == 0 && id3_remaining == 0 && avail >= 4) {
            int fs1 = parse_frame_size(fmt, buf, avail);
            ESP_LOGI(TAG, "drain h1[0..3]: %02X %02X %02X %02X  fs1=%d  avail=%u",
                     buf[0], buf[1], buf[2], buf[3], fs1, (unsigned)avail);
            if (fs1 > 0 && (size_t)fs1 + 4 < avail) {
                size_t off2 = (size_t)fs1;
                int fs2 = parse_frame_size(fmt, buf + off2, avail - off2);
                ESP_LOGI(TAG, "drain h2[%u..]: %02X %02X %02X %02X  fs2=%d",
                         (unsigned)off2,
                         buf[off2], buf[off2+1], buf[off2+2], buf[off2+3], fs2);
                if (fs2 > 0 && off2 + (size_t)fs2 + 4 < avail) {
                    size_t off3 = off2 + (size_t)fs2;
                    int fs3 = parse_frame_size(fmt, buf + off3, avail - off3);
                    ESP_LOGI(TAG, "drain h3[%u..]: %02X %02X %02X %02X  fs3=%d",
                             (unsigned)off3,
                             buf[off3], buf[off3+1], buf[off3+2], buf[off3+3], fs3);
                }
            }
        }

        // Fast-skip remaining body bytes of an oversized ID3 tag.
        if (id3_remaining > 0) {
            if (avail <= id3_remaining) {
                id3_remaining -= avail;
                total_discarded += avail;
                continue;
            }
            total_discarded += id3_remaining;
            avail -= id3_remaining;
            memmove(buf, buf + id3_remaining, avail);
            id3_remaining = 0;
        }

        // Detect and skip ID3v2 tags at the front of the buffer (may loop for
        // consecutive tags).  For tags larger than the buffer, set id3_remaining
        // and fast-skip the body on subsequent reads.
        while (avail >= 10 && buf[0] == 'I' && buf[1] == 'D' && buf[2] == '3') {
            uint32_t tag_size = ((uint32_t)(buf[6] & 0x7F) << 21) |
                                ((uint32_t)(buf[7] & 0x7F) << 14) |
                                ((uint32_t)(buf[8] & 0x7F) << 7)  |
                                ((uint32_t)(buf[9] & 0x7F));
            size_t id3_total = 10 + (size_t)tag_size;
            ESP_LOGI(TAG, "drain_to_sync: ID3v2 tag %u B", (unsigned)id3_total);
            if (id3_total <= avail) {
                total_discarded += id3_total;
                avail -= id3_total;
                memmove(buf, buf + id3_total, avail);
            } else {
                id3_remaining = id3_total - avail;
                total_discarded += avail;
                avail = 0;
                break;
            }
        }
        if (avail == 0) continue;

        // Too few bytes to reliably check for ID3 or run find_first_sync; carry forward.
        if (avail < 10) {
            carry = avail;
            continue;
        }

        size_t sync_off = find_first_sync(fmt, buf, avail);
        if (sync_off < avail) {
            size_t remaining = avail - sync_off;
            if (sync_off > 0) memmove(buf, buf + sync_off, remaining);
            ESP_LOGI(TAG, "stream sync: skipped %u KB preamble + %u B, %u B remain",
                     (unsigned)(total_discarded / 1024),
                     (unsigned)(total_discarded % 1024), (unsigned)remaining);
            return (int)remaining;
        }

        // No sync in this chunk. Log for first few iterations so we can see why.
        if (iter <= 5) {
            // Count valid h1 candidates in the buffer to distinguish
            // "no 0xFF at all" from "0xFF present but h2 fails".
            int h1_cnt = 0, h2_cnt = 0;
            for (size_t k = 0; k + 4 <= avail; k++) {
                if (buf[k] != 0xFF) continue;
                int fs1 = parse_frame_size(fmt, buf + k, avail - k);
                if (fs1 <= 0) continue;
                h1_cnt++;
                size_t k2 = k + (size_t)fs1;
                if (k2 + 4 > avail) continue;
                if (parse_frame_size(fmt, buf + k2, avail - k2) > 0) h2_cnt++;
            }
            ESP_LOGW(TAG, "drain[%u]: no 3-sync avail=%u h1=%d h2=%d",
                     iter, (unsigned)avail, h1_cnt, h2_cnt);
        }

        // No sync yet - keep the last SYNC_CARRYOVER bytes and read more.
        size_t keep = (avail > SYNC_CARRYOVER) ? SYNC_CARRYOVER : avail;
        total_discarded += avail - keep;
        memmove(buf, buf + avail - keep, keep);
        carry = keep;
    }
    ESP_LOGE(TAG, "drain_to_sync: preamble exceeded %u MB",
             (unsigned)(MAX_PREAMBLE >> 20));
    return -1;
}

// Process one chunk: skip ID3, (re)acquire sync if needed, extract complete
// frames into the ringbuffer, save partial trailing bytes via memmove.
// Returns true if we should abort (switch change).
static bool process_chunk(uint8_t *buf, size_t len, size_t *carry_out,
                          extractor_state_t *st,
                          stream_format_t fmt, uint8_t expected_switch)
{
    *carry_out = 0;
    size_t off = 0;

    // Drop any leading ID3v2 tags. Stream MP3 servers (RAI, ...) sometimes
    // emit them at start; harmless on AAC paths.
    
    while (off < len) {
        size_t id3 = skip_id3v2_size(buf + off, len - off);
        if (id3 == 0) break;
        if (id3 >= len - off) {
            // tag spans beyond what we have - keep the partial tag for next chunk
            size_t leftover = len - off;
            memmove(buf, buf + off, leftover);
            *carry_out = leftover;
            return false;
        }
        off += id3;
    }

    // Acquire sync the first time we see audio bytes. On subsequent chunks
    // we trust frame alignment (frames are tightly packed).
    if (!st->synced) {
        size_t sync_off = find_first_sync(fmt, buf + off, len - off);
        if (sync_off >= len - off) {
            // No sync in this chunk. Carry over the last SYNC_CARRYOVER bytes so
            // that a real sync near the end of this chunk can be three-validated
            // against headers in the next read.
            size_t keep = (len - off > SYNC_CARRYOVER) ? SYNC_CARRYOVER : (len - off);
            memmove(buf, buf + (len - keep), keep);
            *carry_out = keep;
            return false;
        }
        off += sync_off;
        st->synced = true;
        ESP_LOGI(TAG, "synced at offset %u (skipped %u byte preamble)",
                 (unsigned)sync_off, (unsigned)off);
    }

    // Extract frames.
    while (off < len) {
        if ((switch_sel & 0x07) != expected_switch) {
            *carry_out = 0;
            return true;
        }
        size_t remaining = len - off;
        if (remaining < 7) break;  // partial header
        int frame_size = parse_frame_size(fmt, buf + off, remaining);
        if (frame_size <= 0) {
            // Lost sync mid-stream (rare). Drop synced flag so next chunk
            // does an explicit resync; for now break out and accumulate.
            ESP_LOGW(TAG, "lost sync at offset %u (byte %02X %02X)",
                     (unsigned)off, buf[off], (unsigned)(off + 1 < len ? buf[off + 1] : 0));
            st->synced = false;
            break;
        }
        if (remaining < (size_t)frame_size) break;  // partial frame
        // Push the complete frame. 6 s timeout matches the legacy AAC path.
        if (xRingbufferSend(frame_ringbuf, buf + off, frame_size,
                            pdMS_TO_TICKS(6000)) != pdTRUE) {
            static uint32_t warn_count = 0;
            if (warn_count++ % 100 == 0) {
                ESP_LOGW(TAG, "frame ringbuffer full");
            }
        }
        off += frame_size;
    }

    size_t leftover = len - off;
    if (leftover > 0) {
        memmove(buf, buf + off, leftover);
        *carry_out = leftover;
    }
    return false;
}

// ---------- Main task ----------

void icecast_task(void *pvParameters)
{
    ESP_LOGI(TAG, "icecast task on core %d", xPortGetCoreID());

    uint8_t *http_buf = malloc(HTTP_BUF_SIZE);
    if (!http_buf) {
        ESP_LOGE(TAG, "buffer alloc error");
        vTaskDelete(NULL);
        return;
    }

    int backoff_ms = RECONNECT_BACKOFF_INITIAL_MS;

    while (1) {
        uint8_t cur_switch  = switch_sel & 0x07;
        const stream_config_t *cfg = &stream_config[cur_switch];
        if (!cfg->url || cfg->url[0] == '\0') {
            ESP_LOGW(TAG, "stream %d not configured", cur_switch);
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        // Tell the decoder which codec to expect for this connection.
        current_format = cfg->format;

        ESP_LOGI(TAG, "[%d] %s -> %s (%s)",
                 cur_switch, cfg->name, cfg->url,
                 cfg->format == FMT_AAC ? "AAC" : "MP3");

        esp_http_client_config_t http_cfg = {
            .url            = cfg->url,
            .timeout_ms     = 10000,
            .buffer_size    = HTTP_BUF_SIZE,
            .user_agent     = USER_AGENT,
            .event_handler  = http_event_handler,
            // Note: disable_auto_redirect only matters for esp_http_client_perform().
            // With the streaming open() + read() pattern below we follow redirects manually.
        };
        esp_http_client_handle_t client = esp_http_client_init(&http_cfg);
        if (!client) {
            ESP_LOGE(TAG, "http_client init failed");
            vTaskDelay(pdMS_TO_TICKS(backoff_ms));
            backoff_ms = (backoff_ms < RECONNECT_BACKOFF_MAX_MS)
                         ? backoff_ms * 2 : RECONNECT_BACKOFF_MAX_MS;
            continue;
        }
        esp_http_client_set_header(client, "Icy-MetaData", "0");

        // Open + manual redirect follow loop. esp_http_client only follows 30x
        // automatically when used with esp_http_client_perform(); the streaming
        // path below needs the application to follow them.
        esp_err_t err = ESP_OK;
        int status = 0;
        const int MAX_REDIRECTS = 5;
        int redirects = 0;
        bool open_ok = false;
        bool connection_open = false;
        while (redirects <= MAX_REDIRECTS) {
            err = esp_http_client_open(client, 0);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "open error: %s", esp_err_to_name(err));
                break;
            }
            connection_open = true;
            esp_http_client_fetch_headers(client);
            status = esp_http_client_get_status_code(client);
            if (status == 200) {
                open_ok = true;
                break;
            }
            if (status == 301 || status == 302 || status == 303 ||
                status == 307 || status == 308) {
                ESP_LOGI(TAG, "redirect (status %d, hop %d)", status, redirects + 1);
                esp_http_client_set_redirection(client);  // update URL from Location
                esp_http_client_close(client);
                connection_open = false;
                redirects++;
                continue;
            }
            ESP_LOGE(TAG, "HTTP status %d (final)", status);
            break;
        }
        if (!open_ok) {
            if (connection_open) esp_http_client_close(client);
            esp_http_client_cleanup(client);
            // backoff but allow an immediate retry on switch change
            for (int t = 0; t < backoff_ms; t += 100) {
                if ((switch_sel & 0x07) != cur_switch) break;
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            backoff_ms = (backoff_ms < RECONNECT_BACKOFF_MAX_MS)
                         ? backoff_ms * 2 : RECONNECT_BACKOFF_MAX_MS;
            continue;
        }

        // Connected. Reset backoff for next failure.
        backoff_ms = RECONNECT_BACKOFF_INITIAL_MS;

        // Skip all preamble (server pre-roll, ID3 tags, etc.) until the first
        // three consecutive valid audio frames are confirmed.
        int pre_synced = drain_to_sync(client, http_buf, HTTP_BUF_SIZE,
                                       cfg->format, cur_switch);
        if (pre_synced == -2) {
            ESP_LOGI(TAG, "switch changed during preamble drain");
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            continue;
        }
        if (pre_synced < 0) {
            ESP_LOGW(TAG, "preamble drain read error");
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            vTaskDelay(pdMS_TO_TICKS(backoff_ms));
            continue;
        }

        ESP_LOGI(TAG, "drain_to_sync -> %d bytes pre-synced", pre_synced);

        // Frame extraction loop. drain_to_sync already confirmed the sync so
        // start with synced=true and the pre-loaded frame bytes as carry.
        extractor_state_t st = { .synced = true };
        size_t carry = (size_t)pre_synced;
        bool aborted = false;

        // Process the pre-synced bytes first. This is necessary because
        // drain_to_sync may fill the buffer completely (e.g. when the stream
        // starts with no preamble), which would leave HTTP_BUF_SIZE - carry == 0
        // and cause the first esp_http_client_read to request 0 bytes -> disconnect.
        if (carry > 0) {
            aborted = process_chunk(http_buf, carry, &carry,
                                    &st, cfg->format, cur_switch);
        }

        while (!aborted) {
            int64_t t0 = esp_timer_get_time();
            int read_len = esp_http_client_read(client,
                                                (char *)http_buf + carry,
                                                HTTP_BUF_SIZE - carry);
            int64_t dt_ms = (esp_timer_get_time() - t0) / 1000;
            if (dt_ms > 1000)
                ESP_LOGW(TAG, "slow read: %lld ms, len=%d", dt_ms, read_len);
            if (read_len <= 0) {
                ESP_LOGW(TAG, "read returned %d - disconnect", read_len);
                break;
            }
            size_t total = carry + (size_t)read_len;
            aborted = process_chunk(http_buf, total, &carry,
                                    &st, cfg->format, cur_switch);
        }

        esp_http_client_close(client);
        esp_http_client_cleanup(client);

        if (aborted) {
            ESP_LOGI(TAG, "switch changed - reconnecting immediately");
            // no backoff, immediate next iteration picks up new station
        } else {
            ESP_LOGI(TAG, "reconnect in %d ms", backoff_ms);
            // sleep but bail early if user changes station
            for (int t = 0; t < backoff_ms; t += 100) {
                if ((switch_sel & 0x07) != cur_switch) break;
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            backoff_ms = (backoff_ms < RECONNECT_BACKOFF_MAX_MS)
                         ? backoff_ms * 2 : RECONNECT_BACKOFF_MAX_MS;
        }
    }
    // unreachable
    free(http_buf);
    vTaskDelete(NULL);
}
