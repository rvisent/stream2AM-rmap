# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project Overview

ESP32-S3 firmware that streams Internet radio stations to AM via sigma-delta encoding.
This is an ESP-IDF project written in C that:

- Connects to WiFi with **8 selectable credential sets** (stored in NVS)
- **Hardware switch control**: 8-position rotary switch (GPIO 40, 41, 42) for station selection
- **BOOT button**: save current switch position as WiFi credential index for next boot
- **Optional jumper** (GPIO 3): enable SIN_TEST mode for multi-frequency test signal generation
- **RGB LED status**: visual feedback (blue=WiFi saved, green=station change, red=PCM timeout, white=frame timeout)
- Streams via **direct Icecast/Shoutcast HTTP** from radiomap.eu (one HTTP connection per station, continuous)
- Supports **MP3 and AAC ADTS** codecs interchangeably (decoder switches per station)
- **drain_to_sync**: on connect, discards all pre-roll (server burst + ID3 tags) until three consecutive valid frame headers are found
- **Auto-reconnect** with bounded backoff when the stream drops
- Decodes audio in real-time on Core 0
- Encodes audio with automatic compression and **sigma-delta** for AM transmission on Core 1
- Outputs via I2S to GPIO 17 for RF direct output

**Target hardware**: ESP32-S3 (tested on ESP32-S3-WROOM-1-N16R8 with 16 MB flash, 8 MB PSRAM)
**Framework**: ESP-IDF 6.0.1+
**Status**: all 8 stations working — MP3 (including RTL 102.5 at 320 kbps) and AAC/HE-AAC (Radio Top FM)

## Build System

ESP-IDF CMake-based, NOT Arduino or PlatformIO.

ESP-IDF tools must be on the PATH first. On Windows: `%IDF_PATH%\export.bat` or use the
ESP-IDF PowerShell/CMD shortcut.

```bash
idf.py set-target esp32s3      # first time only
idf.py build
idf.py flash monitor           # flash and watch serial
idf.py monitor                 # watch serial only
idf.py fullclean               # full clean
idf.py menuconfig              # configure project settings
```

The project is configured for VSCode (`.vscode/settings.json` sets flash type to JTAG;
clangd uses `build/compile_commands.json`).

## Architecture

### Stream pipeline (current)

```
icecast_task (Core 0, prio 5)
   ├─ HTTP open on stream_config[switch_sel].url (follows 30x redirects)
   ├─ Sends "Icy-MetaData: 0" request header (no Connection: close)
   ├─ Logs ICY headers (icy-name, icy-br, content-type, ...)
   ├─ drain_to_sync: discard all pre-roll (burst, ID3 tags) until 3 consecutive valid
   │  frame headers found; on success, buf contains pre-confirmed audio data
   └─ Frame extraction MP3/AAC -> frame_ringbuf (NOSPLIT, 32 KB)
                                          |
                                          v
decoder_task (Core 0, prio 4)
   ├─ On switch_sel or format change: flushes frame_ringbuf, resets active decoder
   ├─ Picks decoder via current_format (FMT_MP3 or FMT_AAC)
   ├─ Updates global fMusic from effective_sr (derived from decoded frame size for AAC/HE-AAC SBR)
   └─ PCM -> pcm_ringbuf (BYTEBUF, 128 KB)
                          |
                          v
audio_process_task (Core 1, prio 6)
   ├─ Reads PCM blocks (non-blocking, ≤2048 B at a time), applies peak-detector compressor
   ├─ On switch_sel change: drains all stale PCM from pcm_ringbuf
   ├─ On underrun: feeds sigma_delta(silence) to I2S (red LED) until pcm_ringbuf ≥75% full
   └─ Sigma-delta encodes with interpolation (fMusic dynamic) -> I2S GPIO 17
       I2S channel configured explicitly: dma_desc_num=8, dma_frame_num=512 (→ 16 KB DMA ring
       at 16-bit stereo), auto_clear_after_cb=true, intr_priority=3 (above WiFi ISR @ prio 2);
       CONFIG_I2S_ISR_IRAM_SAFE=y

main loop (Core 0, prio 1, 1 s tick)
   ├─ Reads rotary switch -> updates switch_sel (green LED on change)
   ├─ Reads optional jumper -> opt_jumper_on (enables SIN_TEST)
   ├─ Reads BOOT button -> saves switch_sel to NVS (blue LED on save)
   └─ Logs free heap every 60 s
```

### Files in `main/`

- **`main.c`** - boot, NVS, GPIO, WiFi, decoder init, ringbuffer alloc, task spawn, main loop.
  Defines `stream_config[8]` (the 8 radio stations) and `current_format`.
- **`stream_config.h`** - `stream_format_t` enum (FMT_MP3 / FMT_AAC), `stream_config_t` struct,
  extern `stream_config[8]` and extern `volatile stream_format_t current_format`.
- **`icecast_task.c/h`** - the streaming task. HTTP open with redirect follow, `Icy-MetaData: 0`
  header only (no `Connection: close`), ICY header dump, `drain_to_sync` (discards pre-roll until
  3-header cross-validation succeeds), MP3 + AAC ADTS frame extraction, ID3v2 skip, switch-change
  abort, reconnect with backoff (0.5 -> 1 -> 2 -> 5 -> 5 ... s).
  Timing diagnostic: logs `slow read: N ms, len=M` for any `esp_http_client_read` call that takes
  >1000 ms (threshold set to ignore normal ~400 ms reads at 320 kbps).
- **`decoder_task.c/h`** - decoder loop. On station switch (`switch_sel` change) or codec
  change (`current_format` change): flushes all frames from `frame_ringbuf` and resets the
  active decoder — this ensures a clean state even when switching between stations with the
  same codec but different bitrate. Picks `mp3_decoder` or `aac_decoder` based on
  `current_format`. Stale frames from a previous codec are discarded via sync byte-1
  bits[2:1] check (00=AAC ADTS, 02=MPEG Layer III) as a race-condition safety net.
  Updates `fMusic` via `effective_sr` formula (adts_core_sr from ADTS header, not
  dec_info.sample_rate — see Dynamic sample rate section). PCM output buffer: 8192 bytes
  (required for HE-AAC/SBR 2048 samp/ch/frame; 4096 silently truncates SBR output).
  Frame receive timeout: 1000 ms (on timeout: white LED 50 ms flash, then retry).
- **`process_audio.c/h`** - I2S init, sigma-delta encoder (`sigma_delta_encode(data, size, fAudio)` —
  rate passed explicitly, `tStep_Q15` recomputed each call), compressor with rate-adaptive time
  constants (separate tuning for fMusic>32000 Hz vs ≤32000 Hz), SIN_TEST mode.
  PCM is read non-blocking (`xRingbufferReceiveUpTo`, timeout=0, ≤2048 B per call). The 2048-byte
  read size keeps the per-call mutex/spinlock overhead low (≈10.7 ms of audio at 48 kHz vs ≈2.6 ms
  with the previous 512 B): worst-case encoded output is `2048 × (fRF/16/22050) ≈ 5816 B`, which
  still fits the 8192-byte `pEncodedData` buffer. On underrun: feeds
  `sigma_delta_encode(nullBuf=512 zeros, fMusic)` → I2S in a loop (red LED on) until
  `xRingbufferGetCurFreeSize(pcm_ringbuf) ≤ PCM_RINGBUF_SIZE/4` (buffer ≥75% full), then resumes.
  On `switch_sel` change: drains pcm_ringbuf completely before continuing.
  I2S channel is initialized via an explicit `i2s_chan_config_t` literal (no longer
  `I2S_CHANNEL_DEFAULT_CONFIG`) so we can set `intr_priority = 3` (above WiFi @ prio 2) and
  enlarge the DMA ring (`dma_desc_num = 8`, `dma_frame_num = 512` → 16 KB at 16-bit stereo,
  vs the macro default of 6×240×4 = 5760 B). Combined with `CONFIG_I2S_ISR_IRAM_SAFE=y`, this
  minimizes I2S jitter from WiFi/lwIP activity (helps suppress a faint background tone audible
  during silence).
- **`led_control.c/h`** - WS2812B driver wrapper with mutex.
- **`credentials.h`** - 8 WiFi credential pairs (git-ignored; copy from `credentials.h.example`).

### Hardware Controls

**8-Position Rotary Switch** (GPIO 40, 41, 42):
- Binary 3-bit, common to GND, internal pull-ups, inverted reading.
- **Real-time**: indexes `stream_config[]` -> selects radio station.
- **On BOOT press**: saved to NVS as WiFi credential index for next reboot.

**BOOT Button** (GPIO 0): pull-up, active low. On press, saves `switch_sel` to NVS for WiFi
credential selection on next boot. Blue LED flash confirms. Debounced via release-wait.

**RGB LED** (GPIO 48, WS2812B): status indicator.
- **Blue** (100 ms): WiFi credentials saved.
- **Green** (100 ms): station changed (switch position different).
- **Red** (adaptive): PCM ringbuffer underrun — stays on while feeding silence to I2S until
  pcm_ringbuf is ≥75% full, then turns off. Duration depends on how empty the buffer is.
- **White** (50 ms): audio frame ringbuffer timeout (icecast_task not keeping up).

**Optional Jumper** (GPIO 3): pull-up, inverted reading. Closed -> SIN_TEST mode active.
In SIN_TEST mode the rotary switch selects the test frequency (real-time, no reboot needed).

### Globals shared between tasks

- `volatile uint8_t switch_sel` — current rotary position (0-7), main loop writes, icecast_task & SIN_TEST read.
- `volatile uint8_t opt_jumper_on` — jumper state, main loop writes, audio task reads.
- `volatile stream_format_t current_format` — codec for the active stream, icecast_task writes, decoder_task reads.
- `volatile long fMusic` — decoded-stream sample rate (Hz), decoder_task writes, audio task reads.
- `RingbufHandle_t frame_ringbuf` — NOSPLIT, 32 KB, carries complete AAC ADTS or MP3 frames.
- `RingbufHandle_t pcm_ringbuf` — BYTEBUF, 128 KB, carries decoded PCM (16-bit stereo).
- `esp_audio_dec_handle_t aac_decoder, mp3_decoder` — opened once at boot, never closed.
- `SemaphoreHandle_t led_mutex` — serialises WS2812B access (LED ops are fast, this is just safety).

### NVS storage

Namespace `"stream2AM"`, key `"wifi_sel"` (uint8, 0-7). Stores WiFi credential selection only.

## Configuration

### WiFi credentials

```bash
cp main/credentials.h.example main/credentials.h
# edit main/credentials.h with WIFI_SSID_0..7 / WIFI_PASS_0..7
```

`credentials.h` is git-ignored. The CMakeLists.txt fails the build with a clear error if missing.
At boot the device uses WiFi index from NVS (default 0). Press BOOT with the rotary switch on
the desired position to save it as the boot WiFi credential index.

### Radio stations

Defined in `stream_config[8]` in `main.c` (extern from `stream_config.h`). All are direct
Icecast/Shoutcast streams (MP3 or AAC), no HLS, no playlist files. Validated offline with
`tools/fetch_stream.py`. Current list:

| Pos | Station       | URL                                                              | Codec | SR (Hz) | Bitrate |
|----:|---------------|------------------------------------------------------------------|:-----:|--------:|--------:|
| 0   | Rai Radio 1   | http://icestreaming.rai.it/1.mp3                                 | MP3   | 44100   | 256     |
| 1   | Rai Radio 2   | http://icestreaming.rai.it/2.mp3                                 | MP3   | 44100   | 256     |
| 2   | Radio 105     | https://icecast.unitedradio.it/Radio105.mp3                      | MP3   | 48000   | 128     |
| 3   | RTL 102.5     | https://streamingv2.shoutcast.com/rtl-1025                       | MP3   | 44100   | 320     |
| 4   | RFI Monde     | https://rfimonde64k.ice.infomaniak.ch/rfimonde-64.mp3            | MP3   | 22050   |  64     |
| 5   | BR Bayern 2   | https://dispatcher.rndfnk.com/br/br2/live/mp3/mid                | MP3   | 48000   | 128     |
| 6   | Radio Top FM  | https://topfm-live.cast.addradio.de/topfm/live/aac/low           | HE-AAC| 22050→44100 |  63 |
| 7   | VRT Radio 1   | https://icecast.vrtcdn.be/radio1-high.mp3                        | MP3   | 44100   | 128     |

To replace a station: see **Tools** section below, run `tools/fetch_stream.py` on a new
radiomap.eu URL, copy the C array line into `stream_config[]`.

### Sigma-delta / RF carrier

In `process_audio.c`:
- `long fRF = 960000;` — RF carrier (half of I2S bit rate). Default 960 kHz.
- `long fMusic` — written by decoder, used to compute `tStep_Q15` interpolation step each call.

### ESP-IDF settings

- Target: ESP32-S3 (Xtensa).
- Flash: 16 MB, PSRAM: 8 MB (enable in menuconfig).
- FreeRTOS tick: **500 Hz** (`CONFIG_FREERTOS_HZ=500`, raised from the ESP-IDF default 100 Hz).
  At 500 Hz a tick is 2 ms, more appropriate for the audio block timing (a 2048-byte PCM block
  is ~10.7 ms at 48 kHz). Strictly speaking 100 Hz also worked, but 500 Hz gives finer scheduling
  granularity around the I2S ISR / underrun edge cases at no measurable cost.
- TLS: certificate validation **disabled** for the streams (HTTPS works, no cert checks).
  Most station URLs are HTTPS; without validation TLS overhead stays modest.
- I2S ISR in IRAM (`CONFIG_I2S_ISR_IRAM_SAFE=y`) — keeps the I2S interrupt off flash so cache
  misses on lwIP/WiFi paths don't add jitter to the RF stream. Combined with the explicit
  `intr_priority=3` set in `process_audio.c` (above WiFi ISR @ prio 2), this makes I2S preempt
  WiFi work and helps suppress a faint background tone audible during silence that appeared to
  correlate with WiFi activity (the 100 µF supply bulk capacitor across 5 V did not change it,
  ruling out PSU ripple as the dominant cause).

### WiFi / LwIP throughput tuning (sdkconfig)

The ESP-IDF defaults are tuned for low-RAM devices and give very poor TCP throughput on WiFi,
causing frequent underruns at 320 kbps (RTL 102.5). The following values are set in `sdkconfig`
(changed from defaults via `idf.py menuconfig`):

CPU frequency stays at the ESP-IDF default (160 MHz on ESP32-S3) — after the lwIP/WiFi
changes below, 160 MHz is enough to sustain RTL 102.5 at 320 kbps. Raising it to 240 MHz
was tried earlier and is not required.

| Key | Default | Set to | Why |
|-----|--------:|-------:|-----|
| `CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM` | 10 | 16 | more DMA RX slots |
| `CONFIG_ESP_WIFI_DYNAMIC_RX_BUFFER_NUM` | 32 | 64 | larger WiFi RX queue |
| `CONFIG_ESP_WIFI_DYNAMIC_TX_BUFFER_NUM` | 32 | 64 | larger WiFi TX queue |
| `CONFIG_ESP_WIFI_TX_BA_WIN` | 6 | 32 | 802.11n TX Block ACK window → burst aggregation |
| `CONFIG_ESP_WIFI_RX_BA_WIN` | 6 | 32 | 802.11n RX Block ACK window |
| `CONFIG_LWIP_TCPIP_TASK_PRIO` | 18 | 18 | tried at 23 earlier, reverted — not necessary; line is commented out in `sdkconfig.defaults` |
| `CONFIG_LWIP_TCPIP_RECVMBOX_SIZE` | 32 | 64 | TCP/IP stack recv mailbox |
| `CONFIG_LWIP_TCP_SND_BUF_DEFAULT` | 5760 | 65535 | TCP send buffer (per socket) |
| `CONFIG_LWIP_TCP_WND_DEFAULT` | 5760 | 65535 | **TCP receive window** — critical for throughput |
| `CONFIG_LWIP_TCP_RECVMBOX_SIZE` | 6 | 64 | per-socket recv mailbox |
| `CONFIG_LWIP_UDP_RECVMBOX_SIZE` | 6 | 64 | per-socket UDP recv mailbox |
| `CONFIG_LWIP_IRAM_OPTIMIZATION` | n | **y** | lwIP hot paths (tcp_input, ip_input) in IRAM |
| `CONFIG_LWIP_EXTRA_IRAM_OPTIMIZATION` | n | y | additional lwIP functions in IRAM |
| `CONFIG_LWIP_TCP_SACK_OUT` | n | **y** | selective ACK — server retransmits only lost segments |
| `CONFIG_LWIP_TCP_HIGH_SPEED_RETRANSMISSION` | n | y | faster retransmission after loss detection |

The two most impactful settings for RTL 102.5 at 320 kbps were **`LWIP_IRAM_OPTIMIZATION`**
(lwIP hot paths running from flash instead of IRAM caused processing latency under high segment
rate) and **`LWIP_TCP_SACK_OUT`** (without SACK, any WiFi packet loss triggers TCP slow-start on
the Shoutcast server, dropping throughput for seconds until the congestion window recovers).

The Block ACK (BA) window increase enables 802.11n frame aggregation (A-MPDU), which is the
primary mechanism for high throughput on WiFi at short range.

**Note on low-bitrate stations**: for stations ≤256 kbps the bottleneck is `frame_ringbuf` fill
rate, not TCP throughput. `icecast_task` fills the buffer faster than the decoder drains it,
then blocks on `xRingbufferSend`. During that block the server keeps pushing data into the TCP
socket buffer, so the next `esp_http_client_read` returns immediately with data already waiting.
No slow reads appear in the log for those stations.

Side effect of the menuconfig session: G722 (`CONFIG_AUDIO_DECODER_G722_SUPPORT`,
`CONFIG_AUDIO_ENCODER_G722_SUPPORT`) and OGG simple decoder (`CONFIG_AUDIO_SIMPLE_DEC_OGG_SUPPORT`)
were also enabled. These are unused by the firmware but harmless.

## Component Dependencies

`main/CMakeLists.txt` requires:
```
REQUIRES      driver nvs_flash esp_wifi esp_http_client esp_ringbuf esp-tls mbedtls
              esp_timer espressif__esp_audio_codec led_strip
PRIV_REQUIRES esp_driver_i2s esp_driver_gpio
```

`esp_driver_i2s` and `esp_driver_gpio` were split out as separate components in ESP-IDF 6.x
(previously included transitively via `driver`).

`main/idf_component.yml`:
- `espressif/esp_audio_codec ^2.5.0` — provides `esp_aac_dec_*` and `esp_mp3_dec_*`.
- `espressif/led_strip ^3.0.3` — WS2812B over RMT. API change from v2: `led_strip_config_t`
  uses `.color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB` instead of the v2
  `.led_pixel_format = LED_PIXEL_FORMAT_GRB`.

## Key Implementation Details

### drain_to_sync (preamble drain + initial sync acquisition)

`drain_to_sync()` in `icecast_task.c` handles both the server pre-roll (burst) and the initial
sync search in one pass:

1. Reads `HTTP_BUF_SIZE` (16 KB) chunks. ID3v2 tags are fast-skipped (size from syncsafe int).
2. After any non-ID3 data, calls `find_first_sync()` which requires **three consecutive valid
   frame headers** at the correct frame-size offsets before declaring sync.
3. If no three-sync found in the chunk, keeps the last `SYNC_CARRYOVER=2048` bytes (enough to
   overlap a frame boundary) and reads the next chunk.
4. On success: returns with `buf[0..ret-1]` = first pre-validated audio data, ready for the
   frame extraction loop.
5. Cap at 16 MB; returns -1 on read error or exceeded cap, -2 on switch change.

**`Connection: close` is NOT sent** — it was removed because it broke addradio.de/radiohost.de
CDN (Radio Top FM). RAI's MainStreaming Edge CDN works fine without it after the `mpeg_samplerate`
`short` overflow bug was fixed (see MP3 frame extraction below).

The three-header requirement (vs a simpler two-header check) avoids false-sync on coincidental
0xFF bytes inside audio payload (~1 in 10^11 probability of three false positives in a row).

After drain, the only remaining latency is our own buffers (~32 KB frames + 128 KB PCM ≈ 1-3 s).
The server burst bytes are discarded during the scan; the connection lands near the live edge.

### MP3 frame extraction

`parse_mp3_frame_size()` decodes the 4-byte MPEG audio frame header:
- Sync word: `0xFF` followed by `0xE0/0xF0` mask.
- Version (MPEG-1, MPEG-2, MPEG-2.5) and Layer (I, II, III) determine bitrate / sample-rate
  tables (full tables in `icecast_task.c`).
- Frame size formulae:
  - Layer I: `(12 * br/sr + padding) * 4`
  - Layer II / Layer III MPEG-1: `144 * br/sr + padding`
  - Layer III MPEG-2 / MPEG-2.5: `72 * br/sr + padding`
- Returns 0 for any invalid combination -> parser treats as not-a-sync.

**IMPORTANT**: The `mpeg_samplerate` table must be `static const int`, NOT `static const short`.
`44100` and `48000` overflow `signed short` (max 32767), stored as negative values, causing
`parse_mp3_frame_size` to return 0 for all MPEG-1 streams at 44100/48000 Hz. This was a
historical bug; it is fixed. Do not regress this to `short`.

This handles all the streams in our list including RFI Monde, which is **MPEG-2 Layer III**
at 22.05 kHz / 64 kbps (less common variant).

### AAC ADTS frame extraction

Same logic as the previous HLS path: sync `0xFF F0/F1/F8/F9`, layer bits zero, frame_length
parsed from bytes 3-5 (13 bits). Frame range 7..8192 bytes.

### Initial sync acquisition (find_first_sync)

`find_first_sync()` is called by `drain_to_sync` to search a buffer for the first position where
**three consecutive valid frame headers** appear at the expected offsets. It returns the offset of
the first header, or `len` if no three-header run found.

The three-header requirement avoids false-sync on coincidental `0xFF Fx` byte pairs inside audio.
The minimum window needed: `fs1 + fs2 + 4` bytes (≈1676 B for 256 kbps/44.1 kHz MP3). The
`SYNC_CARRYOVER=2048` overlap between chunks guarantees a frame boundary near a chunk edge is
always rechecked with enough context.

After successful initial sync we trust frame alignment (frames are tightly packed in MP3/AAC
streams). If a frame parse ever fails mid-stream, the extractor drops back to the unsynced state
and re-acquires on the next chunk.

### ID3v2 skip

MP3 streams (RAI in particular) emit one or more ID3v2 tags at the start of the connection.
The parser handles consecutive tags. Tag size is read from the syncsafe integer in bytes 6-9
of the ID3 header.

### Dynamic sample rate (`fMusic`)

`sigma_delta_encode()` takes the audio rate as explicit `fAudio` parameter — callers pass
`(int)fMusic` for normal streaming or a fixed rate for test modes (51200 for SIN_TEST, 48000
for TRIANGLE_TEST). The Q15 interpolator is **stateless w.r.t. `tStep_Q15`** - changing the
step from one call to the next just yields a slightly different ratio of resampled output
samples to input samples. `tFrac_Q15` and `prev_audio_sample` carry over without reset. That's
why a stream switch from e.g. 44.1 kHz MP3 to 22.05 kHz AAC works without an audible glitch
on the PCM<->RF interpolation.

`fMusic` is written by `decoder_task` using `effective_sr`, not directly from `dec_info.sample_rate`:
- **MP3**: `effective_sr = dec_info.sample_rate` (always accurate).
- **AAC**: `effective_sr = (decoded_size / (ch * bps/8)) * adts_core_sr / 1024`, where
  `adts_core_sr` is parsed from **byte 2 bits[5:2] of the ADTS frame header** (the
  sampling_frequency_index field), NOT from `dec_info.sample_rate`.

  **Why not dec_info.sample_rate**: the esp_audio_codec AAC decoder always reports the
  SBR-upsampled rate (e.g. 44100 Hz) in `dec_info.sample_rate`, even before SBR is applied.
  Using it directly would give the wrong fMusic if the buffer is too small and the decoder
  silently truncates output (see pcm_buffer_size note above).

  **Critical decoder quirk**: with `out_frame.len = 4096`, the decoder silently outputs only
  4096 bytes (1024 samp/ch = half the SBR output) and returns `ESP_AUDIO_ERR_OK` — it does NOT
  return `BUFF_NOT_ENOUGH`. With `out_frame.len = 8192`, it correctly outputs 8192 bytes
  (2048 samp/ch). The adts_core_sr formula handles both cases cleanly:
  - AAC-LC  22050 Hz: adts=22050, spc=1024 → effective_sr=22050 Hz
  - AAC-LC  44100 Hz: adts=44100, spc=1024 → effective_sr=44100 Hz
  - HE-AAC/SBR 22050→44100: adts=22050, spc=2048 → effective_sr=44100 Hz ✓

### Switch handling

`switch_sel` is a single `volatile uint8_t` written by the main loop on change. It's polled by
icecast_task in two places:
1. Inside `drain_to_sync` → abort drain, close, retry with new station (returns -2).
2. Inside the frame extraction loop, on every frame → set `carry` to 0, return abort flag,
   close, retry.

There's no inter-task notification mechanism — pure polling. The maximum time between switch
change and audible station change is bounded by the longest blocking call in icecast_task, which
is `xRingbufferSend` with a 6 s timeout (only when the frame ringbuf is full, which only
happens if the decoder has stalled - rare).

### Reconnect / backoff

On connection failure (HTTP open error, non-200 status, read error mid-stream, etc.) the task
sleeps a backoff before retrying. Backoff doubles each consecutive failure: 0.5 -> 1 -> 2 -> 5
-> 5 -> 5 -> ... seconds (capped at 5 s). Resets to 0.5 s on every successful connect.

The backoff sleep is interruptible: it polls `switch_sel` every 100 ms and bails immediately if
the user changes station.

### Audio compressor

Peak detector, active only in normal streaming mode (disabled for TRIANGLE_TEST at compile time
and for SIN_TEST at runtime via `opt_jumper_on`). Floor at peak=20000 prevents excessive boost
on quiet passages. Gain range 0.56x..2.0x (`s_volume` 9..32 in Q4).

Time constants are **rate-adaptive** (split on `fMusic > 32000`):

| Rate | Attack | Decay |
|------|--------|-------|
| >32000 Hz (44100/48000) | 25% toward peak per sample | 32767/32768 ≈ −680 ms |
| ≤32000 Hz (22050) | 50% toward peak per sample | 32766/32768 ≈ −680 ms |

The faster per-sample constants at 22050 Hz compensate for the lower sample count per second,
keeping the absolute attack and decay times similar across all stations.

### Q15 fixed-point interpolation

```c
tStep_Q15 = ((fAudio<<15) + fRF/2) / fRF;
while (tFrac_Q15 < 32768) {
    audio_resampled = ((prev_audio_sample<<15)
                       + (audio_sample - prev_audio_sample) * tFrac_Q15) >> 15;
    tFrac_Q15 += tStep_Q15;
    /* sigma-delta encode... */
}
tFrac_Q15 -= 32768;
```

### Test modes

- **SIN_TEST** (GPIO 3 jumper closed): bypasses PCM ringbuf (PCM ringbuf is drained each
  iteration to prevent overflow), generates sine wave at 51200 Hz internal rate. Rotary switch
  selects frequency in real-time (no reboot):

  | Pos | Frequency |
  |----:|----------:|
  | 0   | 50 Hz     |
  | 1   | 100 Hz    |
  | 2   | 300 Hz    |
  | 3   | 600 Hz    |
  | 4   | 1 kHz     |
  | 5   | 2 kHz     |
  | 6   | 3.5 kHz   |
  | 7   | 5 kHz     |

  Amplitude 16384 (50% FS; with s_volume=25 this yields ~80% AM modulation depth). All frequencies are integer multiples of 50 Hz (whole number of periods in the 1024-sample, 20 ms buffer). Compressor disabled at runtime via `opt_jumper_on`.

- **TRIANGLE_TEST** (`#define` in `process_audio.h`): triangle wave at 48000 Hz for basic test.
- **SEQUENCE_TEST** (`#define` in `process_audio.h`): bit pattern output for digital signal verification.

## Tools

### `tools/fetch_stream.py`

Python script (stdlib only, Python 3.7+) that:

1. Takes one or more URLs (radiomap.eu pages or direct Icecast streams).
2. For radiomap.eu pages, extracts the `<audio id="radiomapplayer" src="...">` URL.
3. Opens the stream with a raw socket (handles ICY 200 OK responses, follows 30x redirects).
4. Dumps ICY headers (icy-name, icy-br, icy-genre, icy-metaint, content-type, server, ...).
5. Sniffs the first ~24 KB to identify codec (MP3 / AAC ADTS) by sync word + cross-validation.
6. Parses the first frame header to extract sample rate, channels, bitrate, profile.
7. Validates that the firmware can decode the stream (Layer III for MP3, AAC-LC for AAC, etc.).
8. Prints copy-paste-ready C lines for `stream_config[]`.

Use it whenever you want to add or replace a station:
```bash
python tools/fetch_stream.py https://radiomap.eu/.../<station>.htm
```

The radiomap.eu pages whose player uses HLS (e.g. BBC stations - they use `hls.js`) report
"no `<audio>` tag found" - those are not supported by this firmware.

## Memory configuration

| Buffer            | Size    | Type        | Notes                                                |
|-------------------|--------:|-------------|------------------------------------------------------|
| HTTP read         | 16 KB   | malloc      | Inside `icecast_task`                                |
| drain_to_sync     | (reuses HTTP buf) | -    | Pre-roll discarded during sync scan                  |
| frame_ringbuf     | 32 KB   | NOSPLIT     | Carries MP3 or AAC frames                            |
| PCM ringbuf       | 128 KB  | BYTEBUF     | 16-bit stereo, ~683 ms at 48 kHz                     |
| PCM read block    | ≤2048 B | (in-place)  | `xRingbufferReceiveUpTo` cap; ~10.7 ms @ 48 kHz      |
| Sigma-delta out   | 8 KB    | malloc      | `pEncodedData` (worst case 2048×2.84 ≈ 5816 B used)  |
| I2S DMA           | 16 KB   | driver      | 8 desc × 512 frames × 4 B/frame (16-bit stereo)      |

Free heap stable around 8 MB on a 16 MB / 8 MB PSRAM board.

## Performance / latency budget

- **Pre-drain latency**: eliminated — server burst is discarded during `drain_to_sync`.
- **Post-drain steady-state latency**: ~32 KB frames + 128 KB PCM ≈ 1-3 s depending on bitrate.
  Monitor logs `stream sync: skipped N KB preamble + M B, R B remain` on successful drain.
- **Switch responsiveness**: 1-2 s typical (polling at 1 s + frame ringbuf drain time).
- **CPU**: lower than the previous HLS/256 kbps build for most stations (5/8 are <=128 kbps).
  RTL 102.5 at 320 kbps is the worst case but still well below RaiPlay HLS load.

## Troubleshooting

### Build error "credentials.h not found"
Copy `main/credentials.h.example` to `main/credentials.h` and edit. CMakeLists.txt enforces this.

### "esp_timer not in REQUIRES"
Already fixed - the requirement is in `main/CMakeLists.txt`. If you add a new file that uses
`esp_timer.h`, no additional change needed.

### Station never syncs / drain_to_sync hits the preamble cap
Look for `drain[N]: no 3-sync avail=... h1=... h2=...` in the log. Interpret:
- `h1=0`: no valid `0xFF E0` bytes at all → the data is NOT audio (wrong URL, server error, or
  CDN is sending something other than raw bytes).
- `h1>0, h2=0`: valid-looking h1 candidates but none has a valid h2 at +frame_size → the byte
  at position +frame_size is not a frame header; ICY metadata injection is the most likely cause.
  Check `icy-metaint` header value (should be 0). If non-zero, the CDN is injecting ICY metadata
  between frames despite `Icy-MetaData: 0` — the frame extractor does not strip inline metadata.
- `h1>0, h2>0`: two-frame candidates exist but no third → enlarge `SYNC_CARRYOVER` or reduce
  the 3-frame requirement to 2 (less safe against false positives).

Also check `drain h2[836..]: ...` — if those bytes are not `0xFF FB/FA/...` the stream has
something between frames (metadata injection or chunked transfer boundaries not decoded).

### Decoder warns "Decode FAIL #N"
Normal at the first few frames after a connection (partial frame data, ID3 alignment, etc.).
Sustained failures across hundreds of frames mean a codec mismatch (`current_format` wrong) or
a corrupted stream.

### LED red on (adaptive duration)
PCM ringbuffer underrun. The audio task feeds silence to I2S until pcm_ringbuf reaches ≥75% full,
then resumes. Duration scales with how empty the buffer was. Occasional episodes are normal under
WiFi jitter. Frequent/long episodes: (1) WiFi packet loss slowing icecast_task, (2) decoder
stalled. Check serial for `slow read` (>1000 ms) or decode errors.

### LED white flashing frequently
Audio frame ringbuffer underrun (decoder waiting for frames from icecast_task). Same root causes
as red but more upstream. Often paired with red flashing.

### Switch change has no effect
- Verify GPIO 40/41/42 wiring (common to GND, internal pull-ups enabled).
- Check serial: `Switch: X -> Y (Name)` line should appear within 1 s of the change.
- If logged but station doesn't change: icecast_task may be in a long blocking read (HTTP timeout
  is 10 s) - wait, then it'll reconnect to the new station.

### HTTPS streams fail
TLS configuration in sdkconfig - certificate validation must be disabled (the project shipped
with this disabled). Verify with `idf.py menuconfig`:
- `Component config -> ESP-TLS -> Allow potentially insecure options -> Skip server certificate verification`.

### Adding a new station with `tools/fetch_stream.py`
If the tool reports "no `<audio id=\"radiomapplayer\"> found"`, the radiomap.eu page uses an
HLS player (`hls.js`). HLS is **not** supported by the current firmware. Pick a different
station or different aggregator.

## Code style notes

- Italian comments and log messages historically; English in newer code is fine.
- ESP-IDF logging via `ESP_LOGI/E/W`.
- FreeRTOS primitives for inter-task communication (ring buffers, mutex, simple `volatile` globals).
- Static buffers + selective malloc for large ones (HTTP read, PCM, frame ringbuf).
- Modular: one file per task / subsystem in `main/`.

## Future work

- Pre-set `fMusic` from `stream_config[]` at station switch to suppress initialization noise/glitches
  before the first decoded frame updates it from the default 48000 Hz.
- Move to a master `stream_config.h`-driven station list with optional "playlist" support
  (.m3u/.pls resolution at boot or in the Python tool, hard-coded resolved URL in the array).
- ICY metadata extraction (`StreamTitle='...'`) for now-playing display on serial / future LCD.
- Reconnect smoothing (don't kill the PCM playback during reconnect bursts).
- Optional Vorbis decoder if a useful station only offers OGG.
