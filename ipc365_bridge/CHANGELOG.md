# Changelog

## 1.1.0
- Added **multi-camera support** inside a single Add-on instance via the `cameras` list in Configuration (automatic port assignment `8088`, `8089`, `8090`, ..., isolated per-camera ADB server ports `5037+`, isolated data directories, and unique MQTT topics/node IDs).
- Full backwards compatibility with existing `camera_target` single-camera configurations.
- Companion **HACS Native Home Assistant Integration** (`custom_components/ipc365_bridge`) that auto-creates all 3 live camera entities + 28 controls/sensors per camera device.

## 1.0.0
- Initial Home Assistant Add-on release (`amd64`, `aarch64`, `armv7`, `armhf`, `i386`).
- Direct LAN TCP `:9000` streaming via IP-locked static ARMv7 RAM agent (`cam_tcp_stream`) with automatic ADB raw sync fallback.
- GOP-safe demuxer & subscriber queues (eliminates H.264 smearing/artifacts).
- Built-in MPEG-TS live muxer (`/stream/cam0..2.ts`), JPEG snapshots, and WebCodecs 0-Buffer UI with live G.711 A-law WebAudio + fullscreen.
- Native TMI8150B SPI PTZ with press-and-hold + 5s safety auto-stop.
- Automatic Supervisor Mosquitto MQTT Auto-Discovery (28 entities including native `zrt_app` motion/alarm events).
- Full Home Assistant Ingress sidebar support.
