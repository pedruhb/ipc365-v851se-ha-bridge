# Changelog

## 1.0.0
- Initial Home Assistant Add-on release (`amd64`, `aarch64`, `armv7`, `armhf`, `i386`).
- Direct LAN TCP `:9000` streaming via IP-locked static ARMv7 RAM agent (`cam_tcp_stream`) with automatic ADB raw sync fallback.
- GOP-safe demuxer & subscriber queues (eliminates H.264 smearing/artifacts).
- Built-in MPEG-TS live muxer (`/stream/cam0..2.ts`), JPEG snapshots, and WebCodecs 0-Buffer UI with live G.711 A-law WebAudio + fullscreen.
- Native TMI8150B SPI PTZ with press-and-hold + 5s safety auto-stop.
- Automatic Supervisor Mosquitto MQTT Auto-Discovery (28 entities including native `zrt_app` motion/alarm events).
- Full Home Assistant Ingress sidebar support.
