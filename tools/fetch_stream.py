#!/usr/bin/env python3
"""
fetch_stream.py — extracts the stream URL from the <audio id="radiomapplayer">
                  tag of radiomap.eu pages, validates that the stream is
                  decodable by the ESP32-S3 stream2AM-rmap firmware, and
                  produces ready-to-paste C lines for stream_config[].

Usage:
    python fetch_stream.py URL [URL ...]

A URL can be:
    - a radiomap.eu page (e.g. https://radiomap.eu/it/play/rai-radio1.htm)
    - a direct Icecast/Shoutcast stream (e.g. http://icestreaming.rai.it/1.mp3)

For each URL the tool:
    1. If it is a radiomap.eu page, extracts the src of the <audio id="radiomapplayer"> tag.
    2. Opens the stream via raw socket (HTTP or HTTPS), following 30x redirects.
    3. Parses HTTP/ICY headers (Content-Type, icy-name, icy-br, icy-metaint, ...).
    4. Reads ~24 KB of payload, skips initial ID3v2 tags, identifies MP3 / AAC ADTS
       via sync word with cross-validation of a second frame header.
    5. Parses the first frame header to extract bitrate, sample rate, channels.
    6. Checks that the stream is decodable by the firmware:
         - MP3 -> Layer III (other layers are not supported)
         - AAC -> ADTS, AAC-LC profile (HE-AAC ok only if aac_plus_enable=true)
         - sample rate among the standard ones
    7. Prints a ready-to-paste C line for stream_config[].

Depends only on the Python 3.7+ stdlib.
"""

import sys
import re
import ssl
import socket
import argparse
import urllib.request
from urllib.parse import urlparse


# Force stdout/stderr to UTF-8 even on Windows (cp1252) so prints of station
# names / metadata with non-ASCII characters don't crash.
for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except (AttributeError, ValueError):
        pass


USER_AGENT = "Mozilla/5.0 stream2AM-rmap/fetch_stream.py"
SOCKET_TIMEOUT = 10.0
SNIFF_TARGET_BYTES = 24 * 1024
MAX_REDIRECTS = 5


# MPEG audio bitrate table indexed by (version_id, layer_idx).
# version_id: 0=2.5, 2=2, 3=1
# layer_idx:  1=Layer I, 2=Layer II, 3=Layer III
MPEG_BITRATE = {
    (3, 1): [0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448, -1],
    (3, 2): [0, 32, 48, 56,  64,  80,  96, 112, 128, 160, 192, 224, 256, 320, 384, -1],
    (3, 3): [0, 32, 40, 48,  56,  64,  80,  96, 112, 128, 160, 192, 224, 256, 320, -1],
    (2, 1): [0, 32, 48, 56,  64,  80,  96, 112, 128, 144, 160, 176, 192, 224, 256, -1],
    (2, 2): [0,  8, 16, 24,  32,  40,  48,  56,  64,  80,  96, 112, 128, 144, 160, -1],
    (2, 3): [0,  8, 16, 24,  32,  40,  48,  56,  64,  80,  96, 112, 128, 144, 160, -1],
    (0, 1): [0, 32, 48, 56,  64,  80,  96, 112, 128, 144, 160, 176, 192, 224, 256, -1],
    (0, 2): [0,  8, 16, 24,  32,  40,  48,  56,  64,  80,  96, 112, 128, 144, 160, -1],
    (0, 3): [0,  8, 16, 24,  32,  40,  48,  56,  64,  80,  96, 112, 128, 144, 160, -1],
}

MPEG_SAMPLE_RATE = {
    3: [44100, 48000, 32000, 0],   # MPEG-1
    2: [22050, 24000, 16000, 0],   # MPEG-2
    0: [11025, 12000,  8000, 0],   # MPEG-2.5
}

ADTS_SAMPLE_RATE = [
    96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
    16000, 12000, 11025,  8000,  7350,    0,     0,     0,
]

AAC_PROFILE = {0: "AAC-Main", 1: "AAC-LC", 2: "AAC-SSR", 3: "AAC-LTP"}


# ---------- radiomap.eu page extraction ----------

def fetch_radiomap_page(url: str) -> str:
    req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
    with urllib.request.urlopen(req, timeout=SOCKET_TIMEOUT) as r:
        raw = r.read()
    # pages are utf-8 with charset declared in meta
    return raw.decode("utf-8", errors="replace")


def extract_audio_url(html: str):
    # both attribute orders
    for pattern in (
        r'<audio[^>]*\bid\s*=\s*"radiomapplayer"[^>]*\bsrc\s*=\s*"([^"]+)"',
        r'<audio[^>]*\bsrc\s*=\s*"([^"]+)"[^>]*\bid\s*=\s*"radiomapplayer"',
    ):
        m = re.search(pattern, html, re.IGNORECASE)
        if m:
            return m.group(1)
    return None


def extract_station_name(html: str) -> str:
    # typical layout:
    # <span class=player><img ...>
    # Rai Radio 1 - Italia<br>
    # </span>
    m = re.search(r'<span\s+class=player\s*>\s*<img[^>]*>\s*([^<]+?)\s*<',
                  html, re.IGNORECASE)
    if m:
        name = m.group(1).strip()
        # strip trailing " - <city, country>" (requires spaces around the dash)
        name = re.sub(r'\s+-\s+[\w\s,]+$', '', name).strip()
        if name:
            return name
    # fallback: <title>
    m = re.search(r'<title>(.*?)</title>', html, re.IGNORECASE | re.DOTALL)
    if m:
        t = m.group(1).strip()
        # strip leading unicode icons
        t = re.sub(r'^\W+', '', t).strip()
        t = re.sub(r'\s+-\s+[\w\s,]+$', '', t).strip()
        return t or "?"
    return "?"


# ---------- raw HTTP / ICY streaming ----------

def parse_url(url: str):
    p = urlparse(url)
    if p.scheme not in ("http", "https"):
        raise ValueError(f"unsupported scheme: {p.scheme}")
    host = p.hostname
    port = p.port or (443 if p.scheme == "https" else 80)
    path = p.path or "/"
    if p.query:
        path += "?" + p.query
    return p.scheme, host, port, path


def open_socket(scheme: str, host: str, port: int):
    sock = socket.create_connection((host, port), timeout=SOCKET_TIMEOUT)
    if scheme == "https":
        ctx = ssl.create_default_context()
        sock = ctx.wrap_socket(sock, server_hostname=host)
    return sock


def read_until_double_crlf(sock):
    buf = b""
    while b"\r\n\r\n" not in buf:
        chunk = sock.recv(4096)
        if not chunk:
            break
        buf += chunk
        if len(buf) > 64 * 1024:
            raise RuntimeError("headers > 64 KB, aborting")
    head, _, body = buf.partition(b"\r\n\r\n")
    lines = head.split(b"\r\n")
    status = lines[0].decode("latin-1", errors="replace")
    headers = {}
    for line in lines[1:]:
        if b":" in line:
            k, _, v = line.partition(b":")
            headers[k.decode("latin-1").strip().lower()] = v.decode("latin-1").strip()
    return status, headers, body


def get_status_code(status: str):
    parts = status.split(None, 2)
    if len(parts) >= 2 and parts[1].isdigit():
        return int(parts[1])
    return None


def open_stream(url: str):
    """
    Open the stream with manual redirect handling, returns:
      (status_line, headers_dict, body_prefix, final_url, sock)
    """
    current = url
    for hop in range(MAX_REDIRECTS + 1):
        scheme, host, port, path = parse_url(current)
        sock = open_socket(scheme, host, port)
        # Icy-MetaData: 0 -> the server does NOT insert StreamTitle/StreamUrl
        # interleaved in the stream. We only care about the initial ICY response
        # headers (icy-name, icy-br, icy-genre, ...), which are always present.
        # Consistent with what the firmware does.
        request = (
            f"GET {path} HTTP/1.1\r\n"
            f"Host: {host}\r\n"
            f"User-Agent: {USER_AGENT}\r\n"
            f"Icy-MetaData: 0\r\n"
            f"Accept: */*\r\n"
            f"Connection: close\r\n"
            f"\r\n"
        )
        sock.sendall(request.encode("ascii"))
        status, headers, body = read_until_double_crlf(sock)
        code = get_status_code(status)
        if code in (301, 302, 303, 307, 308):
            loc = headers.get("location")
            if not loc:
                sock.close()
                raise RuntimeError(f"redirect {code} without Location")
            sock.close()
            if loc.startswith("/"):
                loc = f"{scheme}://{host}:{port}{loc}"
            elif not loc.startswith(("http://", "https://")):
                base = current.rsplit("/", 1)[0]
                loc = base + "/" + loc
            current = loc
            continue
        return status, headers, body, current, sock
    raise RuntimeError("too many redirects")


def read_more(sock, body: bytes, target: int) -> bytes:
    while len(body) < target:
        try:
            chunk = sock.recv(4096)
        except (socket.timeout, TimeoutError):
            break
        if not chunk:
            break
        body += chunk
    return body


# ---------- format detection ----------

def skip_id3v2(data: bytes) -> int:
    if len(data) >= 10 and data[:3] == b"ID3":
        # syncsafe int
        size = ((data[6] & 0x7F) << 21) | ((data[7] & 0x7F) << 14) \
             | ((data[8] & 0x7F) << 7)  | (data[9] & 0x7F)
        return 10 + size
    return 0


def parse_mpeg_header(buf: bytes, off: int):
    if off + 4 > len(buf):
        return None
    h0, h1, h2, h3 = buf[off], buf[off + 1], buf[off + 2], buf[off + 3]
    if h0 != 0xFF or (h1 & 0xE0) != 0xE0:
        return None
    version = (h1 >> 3) & 0x03   # 0=2.5, 2=2, 3=1
    layer_b = (h1 >> 1) & 0x03   # 1=L3, 2=L2, 3=L1
    if version == 1 or layer_b == 0:
        return None
    layer_idx = 4 - layer_b      # 1=L1, 2=L2, 3=L3
    bitrate_idx = (h2 >> 4) & 0x0F
    sr_idx      = (h2 >> 2) & 0x03
    padding     = (h2 >> 1) & 0x01
    chan_mode   = (h3 >> 6) & 0x03
    if (version, layer_idx) not in MPEG_BITRATE:
        return None
    bitrate_kbps = MPEG_BITRATE[(version, layer_idx)][bitrate_idx]
    if bitrate_kbps <= 0:
        return None
    sample_rate = MPEG_SAMPLE_RATE[version][sr_idx]
    if sample_rate <= 0:
        return None
    if layer_idx == 1:
        frame_size = (12 * bitrate_kbps * 1000 // sample_rate + padding) * 4
    else:
        coef = 144 if (version == 3 or layer_idx == 2) else 72
        frame_size = coef * bitrate_kbps * 1000 // sample_rate + padding
    channels = 1 if chan_mode == 3 else 2
    version_str = {3: "MPEG-1", 2: "MPEG-2", 0: "MPEG-2.5"}[version]
    layer_str   = {1: "Layer I", 2: "Layer II", 3: "Layer III"}[layer_idx]
    return {
        "kind":         "MP3",
        "fmt":          f"{version_str} {layer_str}",
        "version":      version_str,
        "layer":        layer_str,
        "bitrate_kbps": bitrate_kbps,
        "sample_rate":  sample_rate,
        "channels":     channels,
        "frame_size":   frame_size,
    }


def parse_adts_header(buf: bytes, off: int):
    if off + 7 > len(buf):
        return None
    h = buf[off:off + 7]
    if h[0] != 0xFF or (h[1] & 0xF0) != 0xF0:
        return None
    if (h[1] & 0x06) != 0:  # layer must be 0 for ADTS
        return None
    profile     = (h[2] >> 6) & 0x03
    sr_idx      = (h[2] >> 2) & 0x0F
    channel_cfg = ((h[2] & 0x01) << 2) | ((h[3] >> 6) & 0x03)
    frame_len   = ((h[3] & 0x03) << 11) | (h[4] << 3) | ((h[5] >> 5) & 0x07)
    sample_rate = ADTS_SAMPLE_RATE[sr_idx]
    if sample_rate == 0 or frame_len < 7:
        return None
    return {
        "kind":        "AAC",
        "fmt":         "AAC ADTS",
        "profile":     AAC_PROFILE.get(profile, f"unk({profile})"),
        "sample_rate": sample_rate,
        "channels":    channel_cfg,
        "frame_size":  frame_len,
    }


def detect_format(data: bytes):
    """Return (header_dict|None, sync_offset)."""
    off = skip_id3v2(data)
    end = min(len(data) - 7, off + 8192)
    while off <= end:
        if data[off] == 0xFF:
            b1 = data[off + 1]
            if (b1 & 0xF0) == 0xF0 and (b1 & 0x06) == 0:
                hdr = parse_adts_header(data, off)
                if hdr:
                    # cross-validate: is there a second sync at the expected distance?
                    nxt = off + hdr["frame_size"]
                    if nxt + 2 <= len(data) and data[nxt] == 0xFF and (data[nxt + 1] & 0xF0) == 0xF0:
                        return hdr, off
            if (b1 & 0xE0) == 0xE0:
                hdr = parse_mpeg_header(data, off)
                if hdr:
                    nxt = off + hdr["frame_size"]
                    if nxt + 2 <= len(data) and data[nxt] == 0xFF and (data[nxt + 1] & 0xE0) == 0xE0:
                        return hdr, off
        off += 1
    # last-chance pass without cross-validation (very short streams / single frame read)
    off = skip_id3v2(data)
    while off <= end:
        if data[off] == 0xFF:
            b1 = data[off + 1]
            if (b1 & 0xF0) == 0xF0 and (b1 & 0x06) == 0:
                hdr = parse_adts_header(data, off)
                if hdr:
                    return hdr, off
            if (b1 & 0xE0) == 0xE0:
                hdr = parse_mpeg_header(data, off)
                if hdr:
                    return hdr, off
        off += 1
    return None, 0


# ---------- main per-URL processor ----------

def is_radiomap_url(url: str) -> bool:
    return "radiomap.eu" in (urlparse(url).netloc or "")


def process_one(url: str, position):
    print(f"\n=== [{position}] {url} ===")
    if is_radiomap_url(url):
        try:
            html = fetch_radiomap_page(url)
        except Exception as e:
            print(f"  ERROR fetching radiomap page: {e}")
            return None
        stream_url = extract_audio_url(html)
        if not stream_url:
            print(f"  ERROR: no <audio id=\"radiomapplayer\"> tag found.")
            print(f"         (the page probably uses an HLS/JS player, not supported.)")
            return None
        station = extract_station_name(html)
        print(f"  [page]   station     : {station}")
        print(f"  [page]   audio src   : {stream_url}")
    else:
        stream_url = url
        station = "?"

    try:
        status, headers, body, final_url, sock = open_stream(stream_url)
    except Exception as e:
        print(f"  ERROR opening stream: {e}")
        return None

    print(f"  [stream] status      : {status}")
    code = get_status_code(status)
    if code is not None and code != 200:
        print(f"  ERROR: status {code} != 200")
        sock.close()
        return None
    if final_url != stream_url:
        print(f"  [stream] final URL   : {final_url}")

    interesting = ("content-type", "icy-name", "icy-genre", "icy-br",
                   "icy-description", "icy-url", "icy-sr", "icy-metaint",
                   "server", "ice-audio-info")
    for k in interesting:
        if k in headers:
            print(f"  [hdr]    {k:<14}: {headers[k]}")

    metaint = 0
    try:
        metaint = int(headers.get("icy-metaint", "0") or 0)
    except ValueError:
        metaint = 0

    body = read_more(sock, body, target=SNIFF_TARGET_BYTES)
    sock.close()

    if metaint:
        # Server doesn't honor Icy-MetaData: 0. detect_format() can still
        # cope thanks to the second-sync cross-validation.
        print(f"  WARNING: server inserted icy-metaint={metaint} despite Icy-MetaData: 0")
    clean = body

    hdr, off = detect_format(clean)
    if hdr is None:
        print(f"  ERROR: no MP3/AAC sync found in {len(clean)} bytes.")
        print(f"         first 16 bytes: {' '.join('%02x' % b for b in clean[:16])}")
        return None

    if off > 0:
        print(f"  [sniff]  sync offset : {off}  (skipped ID3 / pre-roll)")
    print(f"  [sniff]  format      : {hdr['fmt']}")
    print(f"  [sniff]  sample rate : {hdr['sample_rate']} Hz")
    print(f"  [sniff]  channels    : {hdr['channels']}")
    if "bitrate_kbps" in hdr:
        print(f"  [sniff]  bitrate     : {hdr['bitrate_kbps']} kbps  (frame {hdr['frame_size']} B)")
    else:
        print(f"  [sniff]  profile     : {hdr['profile']}  (frame {hdr['frame_size']} B)")

    issues = []
    if hdr["kind"] == "MP3" and hdr.get("layer") != "Layer III":
        issues.append(f"MPEG {hdr.get('layer')} not supported (only Layer III / MP3)")
    if hdr["kind"] == "AAC":
        prof = hdr.get("profile", "")
        if prof not in ("AAC-LC", "AAC-Main"):
            issues.append(f"AAC profile '{prof}' requires aac_plus_enable=true in the firmware")
    if hdr["sample_rate"] not in (8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000):
        issues.append(f"unusual sample rate ({hdr['sample_rate']} Hz)")

    if issues:
        for w in issues:
            print(f"  WARNING: {w}")
    else:
        print(f"  [ok]     decodable by the firmware.")

    fmt_const = "FMT_AAC" if hdr["kind"] == "AAC" else "FMT_MP3"
    line = f'    /* {position} */ {{ "{stream_url}", {fmt_const}, "{station}" }},'
    print(f"  [C]      {line.strip()}")

    return {
        "position":    position,
        "url":         stream_url,
        "format":      hdr["kind"],
        "fmt_const":   fmt_const,
        "station":     station,
        "sample_rate": hdr["sample_rate"],
        "ok":          not issues,
    }


def print_summary(results):
    print()
    print("=" * 72)
    print("stream_config[] summary (copy-paste into main.c):")
    print("=" * 72)
    print("static const stream_config_t stream_config[8] = {")
    for r in results:
        if r is None:
            print(f'    /* ?? */ {{ "/* ERROR */", FMT_MP3, "?" }},')
        else:
            print(f'    /* {r["position"]} */ {{ "{r["url"]}", {r["fmt_const"]}, "{r["station"]}" }},')
    print("};")
    print()
    ok = sum(1 for r in results if r and r["ok"])
    fail = sum(1 for r in results if r is None)
    warn = len(results) - ok - fail
    print(f"OK: {ok}   with warnings: {warn}   failed: {fail}")


def main():
    ap = argparse.ArgumentParser(
        description="Extract and validate stream URLs from radiomap.eu for the ESP32-S3 stream2AM-rmap firmware.")
    ap.add_argument("urls", nargs="+", help="radiomap.eu page URL or direct Icecast/Shoutcast stream URL")
    args = ap.parse_args()

    results = []
    for i, url in enumerate(args.urls):
        try:
            r = process_one(url, position=i)
        except KeyboardInterrupt:
            raise
        except Exception as e:
            print(f"  EXCEPTION: {e}")
            r = None
        results.append(r)

    print_summary(results)
    return 0 if all(r is not None for r in results) else 1


if __name__ == "__main__":
    sys.exit(main())
