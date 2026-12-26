# Icecast xHE/HLS Mod

## Project overview, license and features

Icecast 2.5.0 – modification “icecast hls mod 2.5.0” for HLS/DASH from
classic sources, extended web playlists and an integrated xHE/HLS web player.
Based on Icecast 2.5.0 (Xiph.Org Foundation, GPL-2.0). The changes are
released under **GPL-2.0**; full source code in `src\`, binary
`bin\icecast.exe` (3,391,287 bytes, SHA256
`A3482E9D00CA5890A072787E1096A7FE646A6F808626889DD8CFE32064214E5B`).
License texts: `COPYING`, `bin\icecast.COPYING`; third-party components:
`THIRD-PARTY.md`.

### Relationship to the other projects

The release consists of three projects: **BUTT xHE/HLS Mod**, **Icecast xHE/HLS Mod** and **xHE/HLS Plugin for Streaming**.

- **BUTT xHE/HLS Mod** is the matching source
  client: its profiles connect to the Icecast source port and push one
  classic source stream per mount. The production profiles
  (`config\buttrc_024k_xhe.cfg` for `stream024`, `config\buttrc_128k_opus.cfg`
  for `stream128`) match `config\icecast.srv.xml` (port 6640, placeholder
  password `change-me-source`); the demo profiles `buttrc`/`buttrc2` match
  `config\icecast.xml` (port 8000). Icecast derives HLS/DASH from these
  streams and serves the status page with the web player.
- **xHE/HLS Plugin for Streaming** is an optional
  player for the resulting streams (direct URL, HLS, DASH, playlists); it is
  not required by Icecast. The status page and playlists are usable by
  browsers and other HTTP clients directly.
- Keep the source password in sync between `config\icecast.srv.xml` and the
  **BUTT xHE/HLS Mod** profiles.

### Features

- **Web server/streaming:** classic Icecast streams (Ogg/Opus/Vorbis/FLAC,
  MP3, AAC/ADTS, fMP4, WebM, WAV), mount management, admin interface, status
  page and playlists; optional YP/TLS support.
- **HLS/DASH remuxer:** BUTT delivers one classic stream per mount; Icecast
  derives HLS and DASH from it without altering the classic stream:
  - fMP4/CMAF for AAC (LC, HE-AAC v1/v2, xHE-AAC), Opus, FLAC, MP3 (OTI
    `0x6B`/`0x69`) and PCM (`ipcm`/`fpcm`),
  - WebM for Vorbis and Opus,
  - MP3 “packed audio” (ES, default) or fMP4,
  - endpoints `/<mount>/hls.m3u8`, `/<mount>/master.m3u8`,
    `/<mount>/manifest.mpd`, `init.mp4`/`seg-N.m4s`,
    `init.webm`/`chunk-N.webm`, `chunk-N.mp3`/`chunk-N.wav`;
    Range/HEAD/CORS support.
- **Status page/web player (`web\status.xsl`):** original Icecast page with
  mount badges (`<mount> <name> <kbps> <status>`), collapsible “Further
  information”, HLS/DASH buttons per mount, embedded xHE/HLS web player
  (native playback → progressive → MSE fallback, codec detection via
  `canPlayType`/`MediaSource.isTypeSupported`, multiple simultaneous players,
  10 s buffer target/15 s cap, auto-stop/reconnect, watchdog) and a
  collapsible yellow “Stream status” box.
- **Global playlists:** exactly one global box with `M3U`
  (`/playlist.m3u`), `XSPF` (`/playlist.xspf`), `HLS`
  (`/playlist-hls.m3u`, `.m3u8` links) and `DASH` (`/playlist-dash.m3u`,
  `.mpd` links); order reversed relative to Icecast sorting (mount
  descending). Empty sources → “Nicht bereit” without links.
- **Buffering:** mount overrides with 10 s burst / 15 s queue (bytes =
  kbit/s × 125 × seconds); the queue caps backlog at 15 s; MSE keeps 10 s
  ahead of the live edge and jumps back only beyond 15 s.
- **Network:** IPv6 dual-stack listener (`::` on port 6640 with fallback to
  `0.0.0.0`), `::1`/IPv4-mapped addresses; IPv6 display in
  `/admin/listclients`.

## Installation and prerequisites

- Windows 10/11 x64; the included `bin\` folder is portable (all runtime
  DLLs and license texts are stored flat inside it).
- **Start (demo configuration):** `bin\start_icecast.cmd` – uses
  `bin\config\icecast.xml` (port 8000, `127.0.0.1`, test passwords
  `xhe-test-source`/`xhe-test-admin`, mount `/xhe`).
- **Start (production configuration):** `bin\start_icecast_srv.cmd` – uses
  `bin\config\icecast.srv.xml` (port 6640, dual-stack, mounts
  `/stream320`, `/stream128`, `/stream064`, `/stream024`, `/stream016`,
  `/stream012`). **Before use**, change the passwords (`change-me-*`), the
  hostname (`localhost`) and the admin data as needed; the same credentials
  must be configured in the **BUTT xHE/HLS Mod** profiles (`bin\config\`).
- Alternative: `bin\icecast.exe -c config\<file>.xml` (run from `bin\`; paths
  in the configuration are relative to `bin\`). Web page:
  `http://localhost:6640/` (or 8000), admin: `/admin/`.
- **Build from source (optional, MSYS2 UCRT64):** `libxml2`, `libxslt`,
  `libcurl`, `openssl`, `libogg`, `libvorbis`, `librhash`, `zlib`,
  `libigloo >= 0.9.4`; `gcc`, `make`, `pkg-config`. In `src\`:
  `mkdir build && cd build && ../configure --prefix=<prefix> && make -j8`
  → `build/src/.libs/icecast.exe`. `configure`/`Makefile.in` are included
  (`autoreconf -fi` only after changes to `configure.ac`/`Makefile.am`). The
  status page and includes are located in `src\web\` and installed by
  `make install`. Use a path without spaces (Autoconf limitation).

## Program help

```
icecast [-b] -c <file>
icecast {-v|--version}
```

| Option | Meaning |
|---|---|
| `-c <file>` | configuration file |
| `-v`, `--version` | version information |
| `-b` | run in the background |

Important HTTP endpoints: `/` (status page), `/status.xsl`,
`/status-json.xsl`, `/playlist.m3u`, `/playlist.xspf`,
`/playlist-hls.m3u`, `/playlist-hls.xspf`, `/playlist-dash.m3u`,
`/playlist-dash.xspf`, `/<mount>` (classic stream), `/<mount>/hls.m3u8`,
`/<mount>/manifest.mpd`, `/admin/` (admin interface).

## Configuration help

`config\icecast.xml` (demo) and `config\icecast.srv.xml` (production
template with placeholders) are XML files following the Icecast 2.5.0 schema:

| Area | Important elements |
|---|---|
| Server | `<location>`, `<admin>`, `<hostname>` (used for playlist URLs), optional `<server-id>` (global name on the status page) |
| `<limits>` | `<clients>`, `<sources>`, `<queue-size>`, `<burst-size>`, `<client-timeout>`, `<header-timeout>`, `<source-timeout>` |
| `<authentication>` | `<source-password>`, `<relay-password>`, `<admin-user>`, `<admin-password>` |
| `<listen-socket>` | `<port>6640</port>`; without `<bind-address>` the Windows build binds dual-stack `::` (IPv4+IPv6); optionally `<bind-address>127.0.0.1</bind-address>` |
| `<paths>` | `<logdir>logs</logdir>`, `<webroot>web</webroot>`, `<adminroot>admin</adminroot>`, `<mime-types>mime.types</mime-types>`, `<alias source="/" destination="/status.xsl"/>` |
| `<logging>` | `<accesslog>access.log</accesslog>`, `<errorlog>-</errorlog>` (console) or file, `<loglevel>`, `<logsize>`, `<logarchive>` |
| `<security>` | optional TLS (`<tls-certificate>`, `<tls-key>`), PRNG, `<chroot>false</chroot>` |
| `<mount>` | `<mount-name>/stream024</mount-name>`, `<queue-size>`, `<burst-size>`, `<stream-name>`, `<stream-description>`, `<public>`, protocol/container options |
| `<http-headers>` | CORS headers |

**Buffer size calculation:** `bytes = kbit/s × 125 × seconds` (e.g.
24 kbit/s: 10 s burst = 30,000 B, 15 s queue = 45,000 B). Production
template:

| Mount | Codec (example) | Burst (10 s) | Queue (15 s) |
|---|---|---:|---:|
| `/stream320` | 320 kbit/s | 400000 | 600000 |
| `/stream128` | 128 kbit/s | 160000 | 240000 |
| `/stream064` | 64 kbit/s | 80000 | 120000 |
| `/stream024` | 24 kbit/s (xHE) | 30000 | 45000 |
| `/stream016` | 16 kbit/s | 20000 | 30000 |
| `/stream012` | 12 kbit/s | 15000 | 22500 |

Without a `<mount>` entry, the global `<limits>` values apply (queue 524288,
burst 20000). Mount names without a leading slash are used only in BUTT;
Icecast mounts begin with `/`. CORS is enabled by default
(`Access-Control-Allow-*`).

## Technical and design decisions

- **License separation:** Icecast base and changes are released under
  GPL-2.0; binary and complete source code (`src\`) are shipped together.
  Runtime DLLs (MSYS2 UCRT64) are under various free licenses; their texts
  are placed flat in `bin\` (`THIRD-PARTY.md`).
- **Classic stays classic:** the remuxer (`remux.c`, `remux_mux.c`) taps the
  stream at the formatter taps (fMP4/WebM/packed ES/WAV); classic listeners
  continue to receive the original format. HLS/DASH segments are produced
  from it and wrapped with manifests/timelines.
- **DASH per mount:** each MPD is a dynamic single-mount MPD with its own
  period/timeline basis. A combined MPD for several live mounts would be
  ambiguous; therefore the `DASH` button serves an M3U with the `.mpd` links
  of the mounts (no combined MPD).
- **Playlist order:** Icecast keeps sources sorted ascending by mount; the
  bundled playlists (`fserve.c`) iterate in reverse (mount descending). The
  stream boxes on the status page keep Icecast order.
- **Buffering/latency:** burst is the initial buffer, queue is the upper
  bound of the backlog (no unbounded latency growth). The web player prefers
  MSE in Chromium/Edge (10 s target, 15 s cap); Firefox/Safari use native
  playback or the MSE fallback. Clients that buffer by byte count cannot be
  tuned by the server-side burst setting.
- **IPv6:** a single `<listen-socket>` on port 6640 without `bind-address`
  uses the dual-stack listener `::` (fallback `0.0.0.0`); the former
  combination of separate IPv4/IPv6 listeners is not required.
