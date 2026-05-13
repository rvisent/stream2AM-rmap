# Transmit Internet Radio to AM with an ESP32-S3

ESP32-S3 firmware that streams Internet radio stations to AM radio via sigma-delta encoding.
Default transmission frequency is 960 kHz. Audio sample rate is dynamic (per station, between
22.05 kHz and 48 kHz) and is tracked automatically by the sigma-delta interpolator.

> **Derived from:** this project is derived from the previous HLS/AAC-only version
> [github.com/rvisent/stream2AM](https://github.com/rvisent/stream2AM). The pipeline has
> been rewritten around direct Icecast/Shoutcast streaming with mixed MP3 + AAC support; the
> sigma-delta RF stage is unchanged.

## Features

- 8 selectable radio stations via hardware rotary switch
- WiFi credential management (8 credential sets stored in NVS)
- Direct **Icecast/Shoutcast** HTTP streaming (no HLS, no playlist files), one persistent
  connection per station
- Mixed **MP3 and AAC ADTS** decoding, including **HE-AAC/SBR** — the decoder switches per
  station
- `drain_to_sync`: on connect, all pre-roll (server burst, ID3 tags, partial frames) is
  discarded until three consecutive valid frame headers are found, so playback starts near
  the live edge
- Automatic reconnect with bounded backoff (0.5 → 1 → 2 → 5 s) when a stream drops
- Rate-adaptive audio compressor with peak detector
- Sigma-delta encoding for AM radio transmission
- RGB LED status indicators
- Optional multi-frequency sinusoidal test signal generator
- Helper Python tool to discover and validate new stations from radiomap.eu

## Principle of Operation

The device connects to a Wi-Fi access point and reads the selected streaming source over a
direct HTTP Icecast/Shoutcast connection. The stream is either MP3 or AAC ADTS (the firmware
picks the right decoder per station) and is decoded to a stereo, 16-bit, PCM sequence at the
native sample rate of the stream (most commonly 44.1 kHz or 48 kHz, but 22.05 kHz is also
supported, e.g. for HE-AAC). The stereo PCM sequence is then converted to mono, with gentle
dynamic range compression applied, and used for AM modulation of an RF carrier using a
sigma-delta second-order algorithm. The trick used here (taken and improved from project
[github.com/rvisent/TeslaCoil_BT](https://github.com/rvisent/TeslaCoil_BT) of the same
author) consists of:
1. adding a slight amount of high-pass filtered noise (derivative filter) to improve performance of the sigma-delta encoder during silence
2. adding a DC component equal to half the allowed peak range, in order to obtain a waveform varying from 0 to double the DC value, corresponding to the envelope of the desired AM modulation
3. linearly interpolating the mono samples to the carrier frequency. This is done in a loop, using a counter holding the fraction of audio sample duration for each RF sample: the same counter is used to get the interpolation weight and to understand when it is time to move to a new audio sample. The audio rate is read from a `volatile long fMusic` global that the decoder updates per frame, so the interpolator follows the stream rate transparently — there is no audible glitch when switching between stations of different sample rates.
4. every time 16 samples are ready at the RF frequency, double them to 32 by alternating the bits with zeroes. This actually generates a squarewave-like sequence that is a squarewave at the desired RF frequency only during 100% modulation peaks. When the modulation is at an intermediate value, pairs of zero bits appear pseudo-randomly (actually in a sequence carefully computed by the sigma-delta algorithm) and the spectral content around the carrier becomes the desired AM modulation.
5. collect the previous 32-bit sequences in a buffer. Audio is processed in batches of 128 stereo samples (512 bytes). With RF=960 kHz (doubled to 1920 kHz after inserting the zero bits) and audio at 48 kHz the ratio is 1920/48 = 40 RF bits per audio sample, giving a 512*40/32 = 640-byte output buffer. The same code works at any audio rate; the ratio just changes accordingly.
6. There is an optional SIN_TEST mode, used to transmit a sinusoidal waveform with ~80% AM depth and a selection of audio frequencies. The same procedure described in points 1–5 is followed, but at a fixed internal rate of 51.2 kHz and with 1024 audio samples per buffer to improve resolution. Frequencies are integer multiples of 50 Hz so that a whole number of periods fit in the 20 ms buffer.
7. use the built-in I2S device to output the buffer. The device is configured for 32-bit operation, with no additional synchronization bits and using only one GPIO line for data output. The programmed I2S frequency refers to the entire bit batch, so it is fRF*2/32 = (in the default case) = 960 kHz*2/32 = 60 kHz.

The I2S output is then buffered and translated from 3.3 V to 5 V to be sent to a resonating ferrite antenna. Here a totem-pole output is required: a single-ended driver based on a 2N2222A BJT was tested before, but exhibited significant linearity errors with varying modulation index, causing significant audio distortion of approximately 10% at 80% modulation index. Many solutions are possible for the totem-pole driver: in the prototype a MOS gate driver IC was used because it was available and proved very simple to interface.

The resonating ferrite antenna is a typical one recovered from an old AM transistor radio: the ferrite is 8 mm in diameter and 110 mm in length; the resonating winding (secondary) is ~100 turns of enameled copper wire over a 24 mm length; the excitation primary is just 2 turns; the resonating capacitor is again recovered from an AM transistor radio and is used with the two sections in parallel. Resonance is simply found by maximizing the received signal level from a receiver at 2–3 m distance.

The software can output a selection of sinusoidal waveforms at 80% modulation depth, to allow instrumental measurements on the system. In the prototype (with the final driver) it has been found that in perfect resonance conditions the distortion at 80% modulation is ~3%, but reduces to a negligible level by applying a very slight detuning of the resonator. This was probably due to the high resonator Q factor that caused some distortion in the ferrite and may be different on other prototypes.

The radiated power is very modest and allows reception up to a distance of a few meters. Should the output be amplified to high power, filters would be needed to avoid interference with other equipment.

## Hardware Requirements

- ESP32-S3 development board (tested on ESP32-S3-WROOM-1-N16R8)
  - 16 MB Flash recommended
  - 8 MB PSRAM recommended
- 8-position binary-encoded rotary switch (GPIO 40, 41, 42) with common connected to GND
- WS2812B RGB LED on GPIO 48 (placed onboard on several implementations of ESP32-S3, may require a solder jumper)
- Optional jumper on GPIO 3 to GND for test mode
- BOOT button (GPIO 0) for WiFi credential saving (placed onboard on ~all implementations of ESP32-S3)
- I2S RF output on GPIO 17 (3.3 V → 5 V translator + totem-pole driver → resonating ferrite antenna; see Principle of Operation)

## Software Requirements

- ESP-IDF **6.0.1** or later
- Components (auto-downloaded via ESP-IDF component manager):
  - `espressif/esp_audio_codec` ^2.5.0 (provides MP3 and AAC ADTS decoders)
  - `espressif/led_strip` ^3.0.3

## Building and Flashing

### 1. Install ESP-IDF 6.0.1+

Follow the official ESP-IDF installation guide:
```
https://docs.espressif.com/projects/esp-idf/en/latest/esp32s3/get-started/
```

### 2. Clone this repository

```bash
git clone <repository-url>
cd stream2AM-rmap
```

### 3. Configure WiFi credentials

First, copy the template file:
```bash
cp main/credentials.h.example main/credentials.h
```

Then edit `main/credentials.h` with your WiFi networks (8 sets):
```c
#define WIFI_SSID_0 "your_network_0"
#define WIFI_PASS_0 "your_password_0"
// ... up to WIFI_SSID_7, WIFI_PASS_7
```

`credentials.h` is git-ignored to protect your credentials. The build fails with a clear
error if the file is missing.

### 4. Configure radio stations

The station list lives in `stream_config[8]` in `main/main.c` (declared in
`main/stream_config.h`). Each entry is a `stream_config_t`:

```c
typedef struct {
    const char     *url;     // Icecast/Shoutcast URL (HTTP or HTTPS, 30x redirects ok)
    stream_format_t format;  // FMT_MP3 or FMT_AAC
    const char     *name;    // short display name (used in logs)
} stream_config_t;
```

All URLs must be **direct Icecast/Shoutcast streams** — HLS is not supported by this
firmware.

The default list is:

| Pos | Station       | Codec  | SR (Hz)       | Bitrate |
|----:|---------------|:------:|--------------:|--------:|
| 0   | Rai Radio 1   | MP3    | 44100         | 256     |
| 1   | Rai Radio 2   | MP3    | 44100         | 256     |
| 2   | Radio 105     | MP3    | 48000         | 128     |
| 3   | RTL 102.5     | MP3    | 44100         | 320     |
| 4   | RFI Monde     | MP3    | 22050         |  64     |
| 5   | BR Bayern 2   | MP3    | 48000         | 128     |
| 6   | Radio Top FM  | HE-AAC | 22050→44100   |  63     |
| 7   | VRT Radio 1   | MP3    | 44100         | 128     |

#### Replacing a station with `tools/fetch_stream.py`

The helper tool resolves a radiomap.eu page (or a direct Icecast/Shoutcast URL) to a stream
URL, opens it, sniffs the first ~24 KB of payload, validates that the firmware can decode
it, and prints a copy-paste-ready C line for `stream_config[]`. See `tools/README.md` for
full details.

**Step 1 — run the tool on the new source.** Pass the radiomap.eu page (or the direct
stream URL). You can also pass multiple URLs in one go; each gets its own report and the
end-of-run summary prints a full `stream_config[8]` block.

```bash
python tools/fetch_stream.py https://radiomap.eu/it/play/<some-station>.htm
```

**Step 2 — read the per-URL report.** For each URL the tool prints something like:

```
=== [0] https://radiomap.eu/it/play/rai-radio1.htm ===
  [page]   station     : Rai Radio 1
  [page]   audio src   : http://icestreaming.rai.it/1.mp3
  [stream] status      : ICY 200 OK
  [hdr]    content-type  : audio/mpeg
  [hdr]    icy-name      : Rai Radio 1
  [hdr]    icy-br        : 256
  [sniff]  format      : MPEG-1 Layer III
  [sniff]  sample rate : 44100 Hz
  [sniff]  channels    : 2
  [sniff]  bitrate     : 256 kbps  (frame 836 B)
  [ok]     decodable by the firmware.
  [C]      /* 0 */ { "http://icestreaming.rai.it/1.mp3", FMT_MP3, "Rai Radio 1" },
```

Check that:

- `[stream] status` is `ICY 200 OK` or `HTTP/1.x 200 OK` (any 30x redirect is followed
  automatically — the printed final URL is what ends up in the C line).
- `[sniff] format` is `MPEG-1/2/2.5 Layer III` or `AAC ADTS` and the last line is
  `[ok] decodable by the firmware.`. Any `WARNING:` line is a hard caveat:
    - `MPEG Layer I/II not supported` → unusable, the firmware decodes only Layer III.
    - `AAC profile '<x>' requires aac_plus_enable=true` → fine for HE-AAC/SBR streams
      (the firmware enables it; Radio Top FM is exactly this case).
    - `server inserted icy-metaint=N despite Icy-MetaData: 0` → the CDN injects metadata
      between frames despite our request; the firmware does **not** strip inline ICY
      metadata, so the stream will likely fail to sync. Pick a different source.
- The sample rate is one of `22050 / 24000 / 32000 / 44100 / 48000` Hz (or 11025/12000/16000
  for MPEG-2.5). HE-AAC streams report the core rate here (22050 for Top FM); the firmware
  doubles it to 44100 internally via SBR.

The line marked `[C]` is the row to copy. The leading `/* N */` is just the position the
tool ran the URL in; renumber it to the slot you want to replace.

**Step 3 — replace the corresponding row in `main/main.c`.** Open `main/main.c`, find the
`stream_config[8]` array (around line 55), and overwrite the slot you want to change.
Example — replacing position 5 (BR Bayern 2) with the result of the example above:

```c
const stream_config_t stream_config[8] = {
    /* 0 */ { "http://icestreaming.rai.it/1.mp3",                       FMT_MP3, "Rai Radio 1" },
    ...
    /* 5 */ { "http://icestreaming.rai.it/1.mp3", FMT_MP3, "Rai Radio 1" },  // <-- new row
    ...
};
```

Keep `name` short — it shows up in the `Switch: X -> Y (Name)` serial log on every station
change.

**Step 4 — rebuild and flash.** `idf.py flash monitor`. The station is now selectable at
the corresponding rotary-switch position; the change takes effect on next power-up or after
the next rotary-switch transition through that position.

> Tip: to refresh the whole list at once, pass all 8 URLs to the tool in order. The
> end-of-run "stream_config[] summary" block prints the full `stream_config[8] = { ... }`
> array ready to overwrite the existing one in `main.c`.

> If the tool reports `no <audio id="radiomapplayer"> tag found`, the radiomap.eu page
> uses an HLS player (`hls.js`, e.g. BBC stations) — pick a different aggregator or a
> direct Icecast/Shoutcast URL.

### 5. Configure RF frequency

Edit `main/process_audio.c` — update the variable `fRF` from `960000` (960 kHz) to the
desired frequency in the AM broadcast band. Operation above 1 MHz may be problematic due to
the excessive CPU load during sigma-delta encoding.

### 6. Build the project

```bash
idf.py set-target esp32s3     # first time only
idf.py build
```

### 7. Flash to ESP32-S3

```bash
idf.py flash monitor
```

## Configuration

The project uses `sdkconfig.defaults` for core configuration:
- Target: ESP32-S3
- Flash: 16 MB
- PSRAM: 8 MB Octal at 80 MHz
- CPU frequency: 160 MHz (ESP-IDF default — no override needed)
- FreeRTOS tick: 500 Hz (`CONFIG_FREERTOS_HZ=500`) — finer scheduling around the I2S /
  underrun edge cases
- TLS: certificate validation disabled (most station URLs are HTTPS)
- WiFi / lwIP tuning for sustained streaming up to 320 kbps (larger TCP windows, Block ACK
  window enlarged to 32, lwIP hot paths in IRAM, TCP SACK enabled). See `CLAUDE.md` →
  *WiFi / LwIP throughput tuning* for the full table and rationale.
- I2S ISR in IRAM (`CONFIG_I2S_ISR_IRAM_SAFE=y`) plus explicit interrupt priority above WiFi
  (`intr_priority = 3` in the I2S channel config), to keep the RF stream jitter-free during
  WiFi bursts and reduce a faint WiFi-correlated background tone audible in silence.

**Warning:** TLS certificate validation is disabled for performance. The general
recommendation is to use trusted stream sources; in practice it is quite unlikely that any
malicious payload could harm the ESP32.

To modify configuration:
```bash
idf.py menuconfig
```

## Usage

### Saving the boot WiFi credentials

1. Set the rotary switch to the desired credential slot (0–7).
2. Press BOOT. A blue LED flash confirms the save.
3. Press RST or cycle power to reboot with the new credentials.

### Station selection

1. Turn the rotary switch to a station position (0–7).
2. A green LED flash confirms the change.
3. The new station starts within 1–2 s.

### Status Indicators

- **Blue flash** (100 ms): WiFi credentials saved.
- **Green flash** (100 ms): station changed.
- **Red, adaptive duration**: PCM ringbuffer underrun — the audio task feeds silence to the
  I2S output until the buffer is ≥75% full, then turns off. Duration scales with how empty
  the buffer was. Occasional episodes are normal under WiFi jitter.
- **White flash** (50 ms): audio frame ringbuffer timeout — the streaming task did not
  deliver a frame within 1 s.

### Test Mode (SIN_TEST)

Used to generate test sinusoids at ~80% AM modulation depth.
1. Close the jumper between GPIO 3 and GND.
2. Use the rotary switch to select the test frequency in real time (no reboot needed):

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

All frequencies are integer multiples of 50 Hz, so a whole number of periods fit in the
1024-sample (20 ms) test buffer.

## Architecture

Multi-core FreeRTOS architecture optimized for real-time audio:

**Core 0 (download & decode):**
- `icecast_task` (priority 5) — HTTP open, redirect follow, `drain_to_sync`, MP3 / AAC ADTS
  frame extraction, reconnect with backoff.
- `decoder_task` (priority 4) — picks MP3 or AAC decoder per `current_format`, flushes and
  resets on station / codec change, writes PCM into the ringbuf and updates `fMusic`.

**Core 1 (real-time RF):**
- `audio_process_task` (priority 6) — compressor, sigma-delta encoding with Q15
  interpolation, I2S output on GPIO 17. On underrun, feeds silence (red LED) until
  pcm_ringbuf ≥75% full, then resumes.

**Main loop** (Core 0, priority 1, 1 s tick): polls rotary switch, jumper, BOOT button;
saves WiFi index to NVS on BOOT press; logs free heap every 60 s.

### Data Flow

```
WiFi → HTTPS → icecast_task
                    ├─ drain_to_sync (discard burst + ID3 until 3 valid frame headers)
                    └─ MP3 / AAC ADTS frame extraction
                              ↓
            frame_ringbuf (NOSPLIT, 32 KB)
                              ↓
                       decoder_task
                    (mp3_decoder | aac_decoder)
                              ↓
            pcm_ringbuf (BYTEBUF, 128 KB, 16-bit stereo)
                              ↓
              audio_process_task
              (compressor + sigma-delta)
                              ↓
                  I2S output (GPIO 17)
```

### Key Implementation Notes

- **Initial sync acquisition**: `drain_to_sync` discards every byte of the server burst
  (preamble) until **three consecutive valid frame headers** are found at the correct
  inter-frame offsets. This eliminates startup latency from the burst and makes the
  three-header probability of false-sync negligible (~10⁻¹¹).
- **Dynamic sample rate**: the decoder writes `fMusic` per frame; the Q15 interpolator
  recomputes `tStep_Q15` each call and carries the fractional phase across calls, so rate
  changes (e.g. on station switch) do not glitch the RF output.
- **HE-AAC / SBR**: for AAC the effective sample rate is computed from the ADTS core rate
  and the decoded frame size (not from `dec_info.sample_rate`, which the codec library
  always reports as the SBR-upsampled value). The PCM output buffer is 8 KB — 4 KB would
  cause the decoder to silently halve the SBR output.
- **Rate-adaptive compressor**: separate attack/decay constants for `fMusic > 32000 Hz` and
  `≤ 32000 Hz`, so the absolute attack and decay times stay similar across all stations.
- **No HLS, no playlist parsing**: the firmware speaks one HTTP connection per station,
  continuously. Switching stations closes the socket and opens a new one.

See `CLAUDE.md` for the full technical documentation.

## Performance

- **Pre-drain latency**: eliminated — the server burst is discarded during `drain_to_sync`.
- **Post-drain latency**: ~32 KB frames + 128 KB PCM ≈ 1–3 s depending on bitrate.
- **Station switching**: 1–2 s typical (1 s polling + ringbuf drain).
- **CPU**: comfortable headroom on all stations; RTL 102.5 at 320 kbps is the worst case
  and runs stable after the WiFi / lwIP tuning (TCP receive window, Block ACK window,
  lwIP IRAM, TCP SACK — see `CLAUDE.md`).
- **Audio quality**: continuous playback without microinterruptions if Internet access is
  sufficiently fast and stable.

## Status

All 8 default stations have been validated and stream stably, including the 320 kbps RTL
102.5 and the 63 kbps HE-AAC Radio Top FM.

## License

Apache License 2.0

## Credits

- MP3 / AAC decoders: Espressif `esp_audio_codec` library (Apache 2.0)
- LED driver: Espressif `led_strip` library (Apache 2.0)
- Development: Roberto Visentin, with the help of Claude AI (Sonnet 4.5 and Opus 4.7)
- Documentation assistance: Claude AI

## Acknowledgments

This project demonstrates ESP32-S3 capabilities for real-time RF transmission of
Internet-streamed audio on the AM broadcast band. Sample station URLs are provided for
testing purposes only.
