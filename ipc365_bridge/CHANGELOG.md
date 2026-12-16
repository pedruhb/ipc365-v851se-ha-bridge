# Changelog

## 1.1.5
- Fixed infinite loading in HA Ingress web UI caused by auto-starting 3 MJPEG `<img>` streams on page load (restored default behavior so Ingress loads instantly).
- Made `tcp_port: 0` go straight to the fixed 2 MB `ADB raw sync` transport without attempting `TCP-TUNNEL`, and added camera log output on tunnel errors.

## 1.1.4
- Added **ADB TCP Tunnel (`adb tcp:9000`)** fast transport fallback (`cam_tcp_stream` bound to `127.0.0.1` tunneled over ADB `:5555`) — bypasses VirtualBox/VM Wi-Fi bridge TCP `:9000` stalls automatically (also used immediately when `tcp_port: 0`).
- Increased ADB raw sync (`CAMERA_CHUNK_SCRIPT`) catch-up threshold from 256 KB to 2 MB (and chunk size to 256 KB) so daytime high-bitrate streams never skip keyframes.
- Fixed missing `settimeout(None)` on `_serve_mjpeg` and auto-selected MJPEG mode in the web dashboard when `WebCodecs` is unavailable (HTTP Ingress).

## 1.1.3
- Fixed FFmpeg MPEG-TS & MJPEG startup timeout (`Error opening stream`) by setting `-probesize 65536 -analyzeduration 500000`, replacing `-use_wallclock_as_timestamps 1` with monotonic `-r <fps>` + `-fflags +genpts+nobuffer+discardcorrupt`, starting MJPEG strictly on an IDR keyframe, and logging FFmpeg stderr diagnostics.

## 1.1.2
- Upgraded `/stream/cam0..2.ts` to use zero-transcode native **FFmpeg `-c:v copy -f mpegts`** when FFmpeg is present (100% PyAV/Home Assistant `stream`/go2rtc compatible, eliminating 30s demux timeouts and frozen frames), with automatic fallback to pure-Python `MpegTsMuxer` (or `?mux=py`).
- Added clean `proc.wait()` cleanup on FFmpeg subprocess exit.

## 1.1.1
- Fixed MPEG-TS live stream demuxing in Home Assistant's `stream` component (removed duplicate trailing H.264 AUD inside PES packets, added periodic PAT/PMT and PCR packets, improved PTS pacing, increased GOP cache to 150 frames, and seeded immediate keyframe delivery on connect).

## 1.1.0
- Replaced single `camera_target` / `device_name` options with a clean **`cameras` list** supporting 1 or unlimited cameras inside a single Add-on instance (automatic port assignment `8088`, `8089`, `8090`, ..., isolated per-camera ADB server ports `5037+`, isolated data directories, and unique MQTT topics/node IDs).
- Companion **HACS Native Home Assistant Integration** (`custom_components/ipc365_bridge`) that auto-creates all 3 live camera entities + 28 controls/sensors per camera device.

## 1.0.0
- Initial Home Assistant Add-on release (`amd64`, `aarch64`, `armv7`, `armhf`, `i386`).
- Direct LAN TCP `:9000` streaming via IP-locked static ARMv7 RAM agent (`cam_tcp_stream`) with automatic ADB raw sync fallback.
- GOP-safe demuxer & subscriber queues (eliminates H.264 smearing/artifacts).
- Built-in MPEG-TS live muxer (`/stream/cam0..2.ts`), JPEG snapshots, and WebCodecs 0-Buffer UI with live G.711 A-law WebAudio + fullscreen.
- Native TMI8150B SPI PTZ with press-and-hold + 5s safety auto-stop.
- Automatic Supervisor Mosquitto MQTT Auto-Discovery (28 entities including native `zrt_app` motion/alarm events).
- Full Home Assistant Ingress sidebar support.
