# tools/

PC-side utilities supporting firmware development.

## fetch_stream.py

Extracts the stream URL from the `<audio id="radiomapplayer">` tag of a
radiomap.eu page, verifies that the stream is decodable by the firmware
(MP3 / AAC ADTS, standard sample rate, compatible AAC profile), and produces
ready-to-paste C lines for `stream_config[]`.

### Requirements

Python 3.7+ only (stdlib, no external packages).

### Usage

```bash
python tools/fetch_stream.py URL [URL ...]
```

A URL can be:
- a radiomap.eu page (e.g. `https://radiomap.eu/it/play/rai-radio1.htm`)
- a direct Icecast/Shoutcast stream (e.g. `http://icestreaming.rai.it/1.mp3`)

### Example

To populate all 8 firmware stations at once:

```bash
python tools/fetch_stream.py \
    https://radiomap.eu/it/play/rai-radio1.htm \
    https://radiomap.eu/it/play/rai-radio2.htm \
    https://radiomap.eu/it/play/radio105.htm \
    https://radiomap.eu/it/play/rtl1025.htm \
    https://radiomap.eu/fr/play/rfi_monde.htm \
    https://radiomap.eu/de/play/br-bayern2.htm \
    https://radiomap.eu/de/play/by_topfm.htm \
    https://radiomap.eu/be/play/vrt-radio1.htm
```

For each URL the tool prints:
- station name + stream URL extracted from the page
- HTTP/ICY response headers (Content-Type, icy-name, icy-br, icy-metaint, ...)
- format detected by sniffing the first bytes of the payload (sample rate, channels, bitrate)
- warnings if the stream is not directly decodable by the firmware

At the end it prints a copy-paste-ready block such as:

```c
static const stream_config_t stream_config[8] = {
    /* 0 */ { "http://...", FMT_MP3, "RAI Radio 1" },
    ...
};
```

### Known limitations

- No OGG/Vorbis (the firmware does not decode it).
- No HLS (`.m3u8`): if the radiomap.eu page has no `<audio>` tag and uses
  hls.js, the tool reports an error.
- For radiomap.eu pages the `type` attribute of the `<audio>` tag is
  unreliable (some pages declare `audio/mpeg` for AAC streams): the codec is
  detected by sniffing the first payload bytes, never from the page.
