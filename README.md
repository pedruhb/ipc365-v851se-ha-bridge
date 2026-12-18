# IPC365 / Allwinner V851SE — Custom Firmware (CFW) & Home Assistant Bridge

[![Custom Firmware](https://img.shields.io/badge/IPC365--CFW-v1.0.0-0a84ff)](firmware/README.md)
[![ONVIF + RTSP](https://img.shields.io/badge/ONVIF%20Profile%20S%20%2B%20PTZ-RTSP%20%3A554-30d158)](firmware/README.md)
[![Home Assistant](https://img.shields.io/badge/Home%20Assistant-ONVIF%20%2B%20MQTT%20Auto--Discovery-41BDF5?logo=homeassistant)](docs/SETUP_HOME_ASSISTANT.md)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)

> **Language / Idioma:** [🇺🇸 English](#-english) | [🇧🇷 Português (Brasil)](#-português-brasil)

---

# 🇺🇸 English

## Choose Your Setup (2 Options)

| | ⭐ Option 1: **Native Custom Firmware (`IPC365-CFW`)** *(Recommended)* | Option 2: **External Bridge (`ipc365_bridge`)** |
| :--- | :--- | :--- |
| **Where it runs** | **Directly inside the camera** (zero PC / zero Add-on needed!) | Home Assistant Add-on, Windows PC, Linux, or Docker |
| **Flash / Brick risk** | **Zero brick risk** — runs safely from `/media/debug.sh` on SD card (remove SD = 100% factory stock!) | Zero flash modification (RAM-only agent `/tmp/cam_tcp_stream`) |
| **Video Protocols** | Native **RTSP (`:554`)** (3 lenses + G.711A + smooth pacing), **ONVIF Profile S + PTZ + Presets**, **Live HTML5 fMP4**, **MP4 Recording Player & Download** | HTTP MPEG-TS (`.ts`), raw H.264, MJPEG/Snapshots via FFmpeg |
| **Extra Features** | Login + RTSP password, Contextual `?` Help Modals, Live Audio + **Push-to-Talk Intercom + Volume**, **12 Hardware-Counter PTZ Presets + Physical Calibration**, **Flip 180° / WDR / 60 Hz Anti-Flicker / Lean `zrt_app` Mode**, **Offline Wi-Fi Recovery (`IPC365-CFW-Setup` Hotspot + `wifi.txt`)**, **GitHub Auto-Update (toggleable)** + Web OTA | WebCodecs dashboard, ADB self-healing bridge, Multi-camera Add-on |
| **Home Assistant** | **100% Native** (built-in **ONVIF** + **MQTT Auto-Discovery** + **Generic Camera / go2rtc**) — no HACS needed! | HA Add-on Store + Marketplace / Custom Integration |
| **Guide** | 👉 **[firmware/README.md](firmware/README.md)** & **[docs/SETUP_HOME_ASSISTANT.md](docs/SETUP_HOME_ASSISTANT.md)** | See External Bridge section below |

> **Recommendation:** Use **Option 1 (`IPC365-CFW`)** for 24/7 Home Assistant use — it eliminates intermediate PC/VM bottlenecks, cuts Wi-Fi traffic by up to 66% (only streams lenses you actually watch), and gives you native ONVIF, RTSP, speaker siren/TTS, recording playback, and motion automation straight from the camera.

## Screenshots (`IPC365-CFW v1.0.0` Web UI)

| 1. Live 3-Lens Preview, PTZ & Lighting | 2. Real-Time Telemetry Charts & Logs |
| :---: | :---: |
| ![Live 3-Lens & PTZ](docs/screenshots/01-live-ptz.jpg) | ![Telemetry Charts & Logs](docs/screenshots/02-charts-logs.jpg) |

| 3. Recordings Calendar, MP4 Player & Privacy | 4. Security, GitHub OTA, Lean Mode & Image |
| :---: | :---: |
| ![Recordings Calendar & SD](docs/screenshots/03-recordings-calendar.jpg) | ![Security, OTA & Image Settings](docs/screenshots/04-security-integrations.jpg) |

<details>
<summary><b>5. Built-in Native Home Assistant Setup Guide & API Docs</b> (click to expand)</summary>

![Home Assistant Guide & API](docs/screenshots/05-home-assistant-guide.jpg)

</details>

## Overview

Many inexpensive **3-lens Wi-Fi PTZ cameras** based on the **Allwinner V851SE** SoC (sold under brands/apps like *IPC365*, *Puwell*, `PC305-B10Y15`, running `zrt_app` / `Daemon_app` on Tina Linux) lock users into proprietary cloud apps — they ship with **no RTSP server and no ONVIF server** compiled in, and automatically revert `/config/cfg.txt` edits via an MD5 integrity check.

However, these cameras expose **ADB over TCP (`5555`)** on the local network and continuously write all **3× 1080p H.264 lenses + G.711 A-law audio** unencrypted to the SD card in a multiplexed `.264` container.

**This project turns that cloud-locked 3-lens camera into a 100% local, zero-cloud, Home Assistant-ready camera — without modifying flash memory or risking a brick:**

- **Zero flash modification:** The tiny ARMv7 C streaming agent (`cam_tcp_stream`, 33 KB static binary) runs strictly in camera RAM (`/tmp/`, `< 200 KB` RAM, `< 0.5%` CPU) and vanishes cleanly on reboot (re-deployed automatically on reconnect).
- **Direct LAN TCP streaming (`:9000`):** Bypasses ADB's slow 4 KB stop-and-wait bottleneck (~15 ms per 128 KB instead of ~517 ms), with automatic fallback to incremental ADB `sync:RECV`.
- **Zero Python dependencies:** Pure Python 3 standard library — includes a built-in **MPEG-TS live muxer** (`/stream/cam0..2.ts`, works in `go2rtc`/VLC/Home Assistant **without FFmpeg**), a built-in **MQTT 3.1.1 Home Assistant Auto-Discovery client** (**28 native entities**, including native `zrt_app` motion/alarm events), and a **WebCodecs 0-Buffer** dashboard with **live G.711 A-law WebAudio**, **fullscreen**, and **press-and-hold PTZ** (with 5s hardware safety auto-stop).
- **Full local hardware control:** Native SPI PTZ (`TMI8150B` on `/dev/spidev3.0`), dimmable White LED (`PWM9`), IR LED (`GPIO 234`), IR-Cut filter (`GPIO 130/138`), and full hardware telemetry (LDR light sensor, SoC temperature, RAM, CPU load, SD storage, active processes).
- **Hardened for LAN 24/7 use:** Camera port `9000` is automatically IP-locked to the bridge host; remote HTTP API/stream requests require an auto-generated API Token (`localhost` remains friction-free); PTZ rate-limiter, Wi-Fi `GPIO 139` hardware guard, 24/7 ADB self-healing reconnection, and rotating logs.

---

## Architecture

```mermaid
flowchart LR
    subgraph Camera["IP Camera (Allwinner V851SE / Tina Linux)"]
        ZRT["zrt_app\n3x 1080p H.264 + G.711A"] -->|writes 128KB blocks| SD["/media/YYYY-MM-DD/*.264"]
        SD -->|pread / 40ms poll| AGENT["/tmp/cam_tcp_stream (:9000)\n33 KB ARMv7 static, IP-locked"]
        HW["/dev/spidev3.0 (TMI8150B PTZ)\nPWM9 (LED) • GPIOs (IR/IR-Cut) • GPADC (LDR)"]
    end

    subgraph Bridge["Camera Bridge (Windows / Linux / Docker — Zero Deps)"]
        DEMUX["bridge.py\nDemuxer + H.264 AUD + Self-Healing ADB"]
        TS["ts_muxer.py\nMPEG-TS (.ts)"]
        MQTT["ha_mqtt.py\nMQTT Auto-Discovery"]
        UI["index.html\nWebCodecs 0-Buffer UI"]
    end

    subgraph Clients["Home Assistant & Players"]
        HA["Home Assistant\n26 Native Entities + 3x Cameras"]
        GO2["go2rtc (optional)\nRTSP :8554 / WebRTC :1984"]
        WEB["Browser (Chrome/Edge)\nhttp://localhost:8088"]
    end

    AGENT -- "Direct LAN TCP :9000\n(IP-locked to Bridge)" --> DEMUX
    DEMUX <-- "ADB :5555\n(Controls, Sensors & Fallback)" --> HW
    DEMUX --> TS --> GO2 --> HA
    DEMUX --> TS --> HA
    DEMUX <--> MQTT <--> HA
    DEMUX --> UI --> WEB
```

---

## Compatible Hardware & Prerequisites

This bridge was reverse-engineered and verified on:
- **SoC / OS:** Allwinner `V851SE` (ARMv7 Cortex-A7, Tina Linux / OpenWrt musl, Kernel `4.9.191`)
- **Board / Firmware:** `PC305-B10Y15` / `IPC365` / Puwell (`zrt_app` + `Daemon_app`)
- **Video:** 3× 1080p H.264 lenses (e.g. 3× H63P sensors) + G.711 A-law 8 kHz mono audio
- **PTZ Driver:** `TMI8150B` dual stepper driver on `/dev/spidev3.0`
- **Requirements:**
  1. Camera connected to your Wi-Fi with **ADB reachable on port `5555`** (`adb connect <CAMERA_IP>:5555`).
  2. A **microSD card inserted** in the camera with continuous recording enabled (the bridge streams live from the active `.264` file).
  3. **Python 3.8+** and **ADB** (`Minimal ADB and Fastboot` / `platform-tools` on Windows, or `android-tools-adb` on Linux).

> Deep-dive reverse engineering details (container binary format, TMI8150B SPI register map, GPIOs, why ONVIF resets) are documented in [docs/HARDWARE_NOTES.md](docs/HARDWARE_NOTES.md).

---

## Project Structure

```text
camera_bridge/                    # Home Assistant Add-on + HACS Custom Integration Repository!
├── repository.yaml               # Home Assistant Add-on Store repository manifest
├── hacs.json                     # HACS Custom Integration repository manifest
├── custom_components/
│   └── ipc365_bridge/            # Native HA Integration (auto-creates 3 live cameras + 28 controls/sensors!)
│       ├── manifest.json         # HA integration metadata
│       ├── config_flow.py        # UI setup & options flow (PT-BR / EN)
│       ├── api.py / coordinator.py
│       ├── camera.py             # 3x Live MPEG-TS/WebRTC camera entities + JPEG snapshots
│       └── light.py / switch.py / select.py / number.py / button.py / sensor.py / binary_sensor.py
├── ipc365_bridge/                # Home Assistant Add-on (self-contained build context)
│   ├── config.yaml               # Add-on manifest (Ingress, host_network, mqtt:want, 5 archs)
│   ├── build.yaml                # Official HA Debian Bookworm multi-arch base images
│   ├── Dockerfile                # Add-on container (Python 3 + ADB + FFmpeg)
│   ├── run.sh                    # Reads HA options + auto-discovers Mosquitto MQTT via bashio
│   ├── icon.png / logo.png       # Add-on Store icon & logo
│   ├── DOCS.md / CHANGELOG.md    # Shown inside Home Assistant Add-on tabs
│   ├── bridge.py                 # Main HTTP/API/Stream server + self-healing ADB client
│   ├── ts_muxer.py               # Pure-Python H.264 Annex-B -> MPEG-TS live muxer
│   ├── ha_mqtt.py                # Pure-Python MQTT 3.1.1 + HA Auto-Discovery (28 entities)
│   ├── index.html                # Responsive WebCodecs 0-Buffer + WebAudio + Ingress UI
│   └── camera_agent/
│       ├── cam_tcp_stream.c      # Lightweight POSIX C TCP streamer for camera RAM
│       └── cam_tcp_stream        # Pre-built ARMv7 hard-float musl static binary (33 KB)
├── config/
│   ├── go2rtc.yaml               # go2rtc config using native MPEG-TS (no FFmpeg needed)
│   └── homeassistant_example.yaml# HA go2rtc snippets, Lovelace dashboard card & REST fallback
├── docker/
│   ├── Dockerfile                # Standalone Docker image
│   └── docker-compose.yml        # Standalone Bridge + go2rtc stack (host network)
├── scripts/
│   ├── install_go2rtc.bat        # 1-click downloader for official Windows go2rtc.exe
│   ├── install_autostart.bat     # Registers silent 24/7 Windows Task Scheduler autostart
│   └── uninstall_autostart.bat   # Removes Windows autostart task
├── docs/
│   ├── HARDWARE_NOTES.md         # Reverse-engineering report & hardware register reference
│   └── screenshots/              # Optional screenshots for your GitHub repo
├── start.bat                     # Windows 1-click launcher (auto-restart + auto-starts go2rtc.exe)
├── start.sh                      # Linux / macOS launcher
├── bridge_config.example.json    # Sample configuration template
├── .gitignore                    # Protects local tokens, IPs, logs & runtime files
└── LICENSE                       # MIT License
```

---

## Quick Start

### Option 1 — Home Assistant Add-on (1-Click, Recommended — No PC Needed!)
Run the bridge **directly inside Home Assistant OS / Supervised 24/7**:

1. In Home Assistant, go to **Settings → Add-ons → Add-on Store → ⋮ (top right) → Repositories**.
2. Paste this repository URL (`https://github.com/pedruhb/ipc365-v851se-ha-bridge`) and click **Add**.
3. Refresh the store, select **IPC365 3-Lens Camera Bridge**, and click **Install**.
4. In the **Configuration** tab, add your camera(s) to the **`cameras`** list (`name` + `target`, e.g. `192.168.1.50:5555` — multiple cameras automatically get ports `8088`, `8089`, `8090`, ... with isolated ADB servers and MQTT IDs) and click **Save**.
   - If you use the official **Mosquitto broker** add-on, MQTT credentials are **auto-discovered** (`mqtt_auto: true`) and all **28 entities** appear automatically!
5. Click **Start** and enable **Show in sidebar** to open the 3-lens live dashboard + PTZ + audio right inside Home Assistant!
6. Add the 3 live streams locally via `http://127.0.0.1:8088/stream/cam0.ts` (`cam1.ts`, `cam2.ts`) and snapshots via `http://127.0.0.1:8088/snapshot/cam0.jpg`.

### Option 2 — Windows (Native)
1. Ensure ADB is installed (e.g. `Minimal ADB and Fastboot` or `platform-tools` — auto-detected by `bridge.py`).
2. Connect once to your camera:
   ```cmd
   adb connect 192.168.1.50:5555
   ```
3. Double-click **`start.bat`** (or pass the IP directly: `start.bat 192.168.1.50`).
4. Open **`http://localhost:8088/`** in Chrome or Edge — all 3 lenses open immediately via native **WebCodecs H.264** (`0-Buffer` mode).
5. *(Optional — RTSP/WebRTC/Snapshots on Windows without FFmpeg)*: Run **`scripts\install_go2rtc.bat`** (downloads official `go2rtc.exe` in 1 click) — `start.bat` launches it automatically using `config/go2rtc.yaml` (`rtsp://<PC_IP>:8554/cam0..2`).
6. *(Optional — 24/7 background startup)*: Run **`scripts\install_autostart.bat`** so the bridge starts silently every time Windows boots.

### Option 3 — Linux / macOS
```bash
sudo apt install -y adb python3   # Debian/Ubuntu
chmod +x start.sh
./start.sh 192.168.1.50:5555
```

### Option 4 — Standalone Docker (Linux host)
```bash
cd docker
# Edit CAMERA_ADB in docker-compose.yml with your camera IP:5555
mkdir -p data && cp ../bridge_config.example.json data/bridge_config.json
docker compose up -d --build
```

---

## Home Assistant Integration

> 📖 **Full step-by-step Home Assistant Setup Guide (PT-BR):** [docs/SETUP_HOME_ASSISTANT.md](docs/SETUP_HOME_ASSISTANT.md)

### Option A — Native Integration via HACS (Recommended — Auto-creates 3 Live Cameras + 28 Controls/Sensors in ONE Device!)
No MQTT broker and no manual Generic Camera setup needed:
1. Install via **HACS**: open **HACS → ⋮ (top right) → Custom repositories**, paste `https://github.com/pedruhb/ipc365-v851se-ha-bridge`, select category **Integration**, install **IPC365 3-Lens Camera Bridge**, and restart Home Assistant.
   *(Or manually copy `custom_components/ipc365_bridge` into `/config/custom_components/ipc365_bridge` and restart HA.)*
2. Go to **Settings → Devices & Services → Add Integration → IPC365 3-Lens Camera Bridge**.
3. Enter the bridge URL:
   - **Using the Home Assistant Add-on:** keep `http://127.0.0.1:8088` and leave **API Token** empty. *(Tip: set `mqtt_auto: false` in the add-on so entities aren't duplicated.)*
   - **Running on a separate PC / Docker host:** enter `http://<BRIDGE_IP>:8088` and paste your **API Token**.
4. Done! One single device (**"Câmera 3 Lentes IPC365"**) automatically registers **31 native entities** — including all **3 live camera streams** (`Lente Principal (PTZ)`, `Lente 2`, `Lente 3`) with HA's built-in streaming/WebRTC + snapshots, plus all PTZ, LED, IR, IR-Cut, motion, and telemetry entities!

### Option B — MQTT Auto-Discovery + Manual Video Streams (Zero Custom Component)
#### Step 1 — Controls & Sensors via MQTT Auto-Discovery (Zero YAML!)
1. Open **`http://localhost:8088/`** on the bridge host.
2. In the **Home Assistant, MQTT & Security** card:
   - Enter your Mosquitto Broker IP (usually your Home Assistant IP), port (`1883`), username, and password.
   - Check **Ativar MQTT** and click **Salvar & Conectar MQTT**.
3. The device **"Câmera 3 Lentes IPC365"** automatically appears under **Settings → Devices & Services → MQTT** with **28 native entities**:
   - **Light (0–100% dimmer):** White LED (`PWM9`)
   - **Switch:** Infrared LED (`GPIO 234`)
   - **Select:** IR-Cut Filter (`Dia (Colorido)` / `Noite (IR)`)
   - **Buttons:** PTZ Up, Down, Left, Right, Stop, Restart `zrt_app`, Reconnect ADB
   - **Numbers:** PTZ Steps (`50–1000`), PTZ Speed (`1–10`)
   - **Sensors & Binary Sensors:** Motion / Alarm (`zrt_app` log), Last Motion Event, LDR Light Level, SoC Temperature, Available RAM, RAM Usage %, CPU Load, SD Usage %, FPS (Cam 0 / 1 / 2), Video Transport, Uptime, Camera Online, Stream Active, Dark Environment (`LDR < 900`).

### Step 2 — 3× Live Video Streams
Click **Copiar `cam0.ts` / `cam1.ts` / `cam2.ts`** in the dashboard (URLs come pre-filled with your LAN IP and API Token):

- **Home Assistant built-in `go2rtc` / WebRTC Camera:**
  ```yaml
  streams:
    cam_rua_0:
      - http://<BRIDGE_IP>:8088/stream/cam0.ts?token=<API_TOKEN>
      - ffmpeg:http://<BRIDGE_IP>:8088/stream/audio.alaw?token=<API_TOKEN>#input=alaw#raw=-ar 8000 -ac 1#audio=pcma
    cam_rua_1:
      - http://<BRIDGE_IP>:8088/stream/cam1.ts?token=<API_TOKEN>
    cam_rua_2:
      - http://<BRIDGE_IP>:8088/stream/cam2.ts?token=<API_TOKEN>
  ```
- **Home Assistant Generic Camera (no add-on required):**
  Use `http://<BRIDGE_IP>:8088/stream/cam0.ts?token=<API_TOKEN>` (or `rtsp://<BRIDGE_IP>:8554/cam0` if running `go2rtc`).
- See [config/homeassistant_example.yaml](config/homeassistant_example.yaml) for a ready-to-paste **Lovelace Dashboard Card** (3 live lenses + PTZ pad + controls) and a **REST-only** alternative if you don't use MQTT.

---

## Security Model

1. **Camera TCP `:9000` IP-Lock (Automatic):** `bridge.py` automatically detects its own LAN IP facing the camera and starts `/tmp/cam_tcp_stream 9000 <BRIDGE_LAN_IP>`. Any connection attempt from another LAN device is immediately rejected without disrupting the active stream.
2. **Automatic API Token (`bridge_config.json`):** A random 32-hex API token is generated automatically on first launch.
   - Requests from `localhost` (`127.0.0.1` / `::1`) work directly without friction.
   - All remote LAN requests must provide `Authorization: Bearer <token>`, `X-API-Key: <token>`, or `?token=<token>` (returns `401 Unauthorized` otherwise).
3. **Optional IP Allowlist (`allow_ips`):** In `bridge_config.json`, you may restrict access to specific IPs or CIDRs (e.g., `["192.168.1.10"]` for Home Assistant only).
4. **Hardware Guards:** `GPIO 139` (Wi-Fi power/enable) is permanently blocked; raw `/api/gpio` is blocked for remote clients by default; PTZ commands are serialized with a mutex and 250 ms rate limit.
5. **Network Best Practices:** Assign static DHCP leases to both the camera and bridge host, keep them on your private/IoT VLAN, and **never** port-forward ports `5555` (ADB), `8088`, or `9000` to the internet.

---

## REST API Reference

| Endpoint | Method | Description |
| :--- | :---: | :--- |
| `/` | `GET` | Interactive WebCodecs dashboard (3× live video + controls + sensors + MQTT config) |
| `/health` | `GET` | Lightweight health check JSON (unauthenticated for uptime monitors) |
| `/api/sensors` | `GET` | Full camera telemetry (LDR, PWM9, GPIOs, temps, RAM, CPU, SD, streams, ADB, MQTT) |
| `/api/streams` | `GET` | Per-channel FPS, bitrate, keyframes, active transport mode |
| `/api/ha_info` | `GET` | Ready-to-copy LAN URLs, security info & MQTT status |
| `/stream/cam0.ts` (`cam1`, `cam2`) | `GET` | Live 1080p H.264 inside MPEG-TS (`video/mp2t` — works without FFmpeg!) |
| `/stream/cam0.h264` (`cam1`, `cam2`) | `GET` | Raw H.264 Annex-B 1080p stream with AUD framing |
| `/stream/audio.alaw` | `GET` | Raw G.711 A-law audio stream (`8 kHz`, mono) |
| `/mjpeg/cam0` (`cam1`, `cam2`) | `GET` | MJPEG stream (requires optional `ffmpeg` on host) |
| `/snapshot/cam0.jpg` (`cam1`, `cam2`) | `GET` | JPEG snapshot from latest keyframe (requires optional `ffmpeg` on host) |
| `/api/led` | `POST` | `{"percent": 0..100}` — White LED dimmer (`PWM9`) |
| `/api/ir` | `POST` | `{"on": true\|false}` — Infrared LED (`GPIO 234`) |
| `/api/ircut` | `POST` | `{"day": true\|false}` — IR-Cut mechanical filter (`GPIO 130/138`) |
| `/api/ptz` | `POST` | `{"dir": "up\|down\|left\|right\|stop", "steps": 200, "speed": 4, "hold": false}` (`hold: true` has 5s auto-stop safety) |
| `/api/adb/reconnect` | `POST` | `{"target": "IP:5555", "hard": false}` — Force ADB reconnect / server reset |
| `/api/camera/restart_app` | `POST` | Restarts `zrt_app` cleanly without rebooting camera |
| `/api/camera/reboot` | `POST` | `{"confirm": "yes"}` — Reboots camera |

---

## Rebuilding `cam_tcp_stream` from Source (Optional)

A pre-compiled 33 KB static ARMv7 binary is already included in `camera_agent/cam_tcp_stream`. To rebuild it yourself using Docker:

```bash
docker run --rm --platform linux/arm/v7 \
  -v "$(pwd)/ipc365_bridge/camera_agent:/work" -w /work alpine:3.20 \
  sh -c "apk add --no-cache gcc musl-dev && gcc -O2 -static -s cam_tcp_stream.c -o cam_tcp_stream"
```

---

## Troubleshooting

- **No video / 0 fps:** Make sure a formatted microSD card is inserted and recording is active on the camera (`/media/202*/*.264` growing).
- **Lower FPS at night (~5–6 fps):** The stock firmware sets `super_Starlight_NightVision.limit_fps 5` in `/config/cfg.txt` when dark; daytime runs at full native FPS (~12–15 fps per lens).
- **Latency:** Because `zrt_app` flushes `.264` data in 128 KB blocks, the physical latency floor is ~1.5–2.5 seconds (compared to ~10+ seconds over raw ADB shell). Keep **0-Buffer** checked in the web dashboard for minimum delay.
- **PTZ axes inverted on another board revision:** Use the **Inverter Pan/Tilt** checkbox or check the register mapping in `build_ptz_spi_command()` inside `bridge.py`.

---
---

# 🇧🇷 Português (Brasil)

## Escolha seu Modo de Uso (2 Opções)

| | ⭐ Opção 1: **Custom Firmware Nativo (`IPC365-CFW`)** *(Recomendado)* | Opção 2: **Ponte Externa (`ipc365_bridge`)** |
| :--- | :--- | :--- |
| **Onde roda** | **Direto dentro da câmera** (zero PC ligado, zero Add-on!) | Add-on no Home Assistant, PC Windows, Linux ou Docker |
| **Risco de Brick** | **Zero risco de brick** — inicia pelo `/media/debug.sh` no cartão SD (tirou o SD = volta 100% original!) | Zero alteração na flash (agente só em `/tmp/`) |
| **Vídeo e Player** | **RTSP nativo (`:554`)** com frame pacing suave, **ONVIF Profile S + PTZ + Presets**, **Ao Vivo HTML5 fMP4** no site, **Player e Download MP4 de gravações** | HTTP MPEG-TS (`.ts`), H.264 bruto, MJPEG via FFmpeg |
| **Recursos Extras** | Login Web + Senha RTSP, Botões `?` de Ajuda, **Áudio ao Vivo HTTP + Interfone + Volume**, **12 Presets PTZ de Alta Precisão + Calibração Física**, **Inverter 180° / WDR / Anti-Flicker 60 Hz / Modo Enxuto `zrt_app`**, **Recuperação Wi-Fi 100% Offline (Hotspot `IPC365-CFW-Setup` + `wifi.txt`)**, **GitHub Auto-Update (desativável)** + OTA Web | Painel WebCodecs, ponte ADB multi-câmera |
| **Home Assistant** | **100% Nativo** (integração **ONVIF** + **MQTT Auto-Discovery** + **Generic Camera / go2rtc** — sem precisar de HACS!) | Loja de Aplicativos (Add-on) + Integração no Marketplace |
| **Documentação** | 👉 **[firmware/README.md](firmware/README.md)** e **[docs/SETUP_HOME_ASSISTANT.md](docs/SETUP_HOME_ASSISTANT.md)** | Veja a seção *Opção 2 — Ponte Externa* abaixo |

## Capturas de Tela (`IPC365-CFW v1.0.0`)

| 1. Visão Geral (3 Lentes Ao Vivo, PTZ & Iluminação) | 2. Gráficos em Tempo Real (Temp, FPS, CPU %, RAM & Logs) |
| :---: | :---: |
| ![Visão Geral e PTZ](docs/screenshots/01-live-ptz.jpg) | ![Gráficos e Logs](docs/screenshots/02-charts-logs.jpg) |

| 3. Calendário de Gravações, Player MP4 & Privacidade | 4. Segurança, GitHub OTA, Modo Enxuto, Imagem & Wi-Fi |
| :---: | :---: |
| ![Gravações e SD](docs/screenshots/03-recordings-calendar.jpg) | ![Segurança e Integrações](docs/screenshots/04-security-integrations.jpg) |

<details>
<summary><b>5. Guia Home Assistant Integrado & Referência API/ONVIF</b> (clique para abrir)</summary>

![Guia Home Assistant e API](docs/screenshots/05-home-assistant-guide.jpg)

</details>

> ⭐ **Recomendação:** Escolha a **Opção 1 (`IPC365-CFW`)**! Além de não depender de PC ligado ou da rede do VirtualBox/Docker, ela reduz em até 66% o tráfego Wi-Fi da câmera (só transmite a lente aberta) e entrega RTSP, ONVIF, Sirene, Movimento, Gráficos e Player de Gravações MP4 direto de `http://<IP_DA_CAMERA>/`.

---

## Opção 1 — Custom Firmware Nativo (`IPC365-CFW v1.0.0`) ⭐ Recomendado

```powershell
# 1. Compilar os binários ARMv7 (musl 1.1.24 exato da câmera via Docker)
.\firmware\build.ps1

# 2. Instalar na câmera + boot automático seguro no cartão SD (/media/debug.sh)
.\firmware\deploy.ps1 -Target 192.168.3.23:5555 -InstallBoot
```

* Acesse **`http://<IP_DA_CAMERA>/`** (login padrão inicial: `admin` / `ipc365`).
* **Guia completo do firmware + Setup no Home Assistant (ONVIF, MQTT, go2rtc e Card Lovelace):**
  * 📘 [firmware/README.md](firmware/README.md)
  * 🏠 [docs/SETUP_HOME_ASSISTANT.md](docs/SETUP_HOME_ASSISTANT.md)

---

## Opção 2 — Ponte Externa (`ipc365_bridge` — Legado / Alternativa sem `/media/debug.sh`)

## Visão Geral

Muitas câmeras Wi-Fi PTZ baratas de **3 lentes** baseadas no processador **Allwinner V851SE** (vendidas com apps como *IPC365*, *Puwell*, placa `PC305-B10Y15`, rodando `zrt_app` / `Daemon_app` em Tina Linux) prendem o usuário à nuvem proprietária — elas **não possuem servidor RTSP nem ONVIF** compilado no firmware e revertem alterações manuais no `/config/cfg.txt` por validação de MD5.

Por outro lado, essas câmeras deixam o **ADB aberto na rede (`porta 5555`)** e gravam continuamente as **3 lentes 1080p H.264 + áudio G.711 A-law** sem criptografia no cartão SD dentro de um container `.264` multiplexado.

**Este projeto libera 100% da câmera localmente para o Home Assistant — sem modificar a memória flash e sem risco de brick:**

- **Zero alteração na flash:** O agente em C (`cam_tcp_stream`, binário ARMv7 estático de 33 KB) roda apenas na **RAM (`/tmp/`)** da câmera (`< 200 KB` RAM e `< 0,5%` CPU) e desaparece limpo se a câmera reiniciar (o bridge reenvia automaticamente ao reconectar).
- **Streaming direto TCP LAN (`:9000`):** Elimina o gargalo de 4 KB do ADB (~15 ms por bloco de 128 KB em vez de ~517 ms), com fallback automático para `ADB sync:RECV` se necessário.
- **Zero dependências Python:** Apenas biblioteca padrão do Python 3 — já inclui **muxer MPEG-TS nativo** (`/stream/cam0..2.ts`, funciona no `go2rtc`/VLC/Home Assistant **sem precisar de FFmpeg**), cliente **MQTT 3.1.1 com Auto-Discovery para Home Assistant** (**28 entidades nativas**, incluindo sensor de movimento do `zrt_app`) e painel web **WebCodecs 0-Buffer** com **áudio ao vivo (WebAudio)**, **tela cheia (`⛶`)** e **PTZ segurar-para-mover** (com trava de segurança de 5s).
- **Controle completo de hardware local:** PTZ nativo via SPI (`TMI8150B` em `/dev/spidev3.0`), LED Branco dimmer (`PWM9`), LED Infravermelho (`GPIO 234`), filtro IR-Cut (`GPIO 130/138`) e telemetria completa (LDR, temperatura do SoC, RAM, CPU Load, cartão SD, processos).
- **Blindado para rodar 24/7 na LAN:** Porta `9000` da câmera travada automaticamente apenas para o IP do PC do bridge; acessos HTTP externos exigem Token de API gerado automaticamente (`localhost` liberado no seu PC); rate-limit no motor PTZ, proteção permanente do `GPIO 139` (Wi-Fi), reconexão automática ADB 24/7 e logs rotativos.

---

## Hardware Compatível e Pré-requisitos

Testado e validado em:
- **SoC / OS:** Allwinner `V851SE` (ARMv7 Cortex-A7, Tina Linux / OpenWrt musl, Kernel `4.9.191`)
- **Placa / Firmware:** `PC305-B10Y15` / `IPC365` / Puwell (`zrt_app` + `Daemon_app`)
- **Vídeo:** 3 lentes 1080p H.264 (3× sensores H63P) + áudio G.711 A-law 8 kHz mono
- **Motor PTZ:** Driver duplo de passo `TMI8150B` em `/dev/spidev3.0`
- **Requisitos:**
  1. Câmera no Wi-Fi com **ADB acessível na porta `5555`** (`adb connect <IP_DA_CAMERA>:5555`).
  2. **Cartão microSD inserido** com gravação ativa na câmera (o bridge lê ao vivo do arquivo `.264` em gravação).
  3. **Python 3.8+** e **ADB** (`Minimal ADB and Fastboot` / `platform-tools` no Windows, ou `android-tools-adb` no Linux).

> Todos os detalhes técnicos da engenharia reversa (formato binário do `.264`, registradores SPI do `TMI8150B`, GPIOs, bloqueio do ONVIF) estão em [docs/HARDWARE_NOTES.md](docs/HARDWARE_NOTES.md).

---

## Como Usar (Início Rápido)

### Opção 1 — Add-on do Home Assistant (1 Clique, Recomendado — Sem precisar de PC ligado!)
Rode o bridge **direto dentro do Home Assistant OS / Supervised 24/7**:

1. No Home Assistant, vá em **Configurações → Add-ons → Loja de Add-ons → ⋮ (canto superior direito) → Repositórios**.
2. Cole a URL deste repositório no GitHub (`https://github.com/pedruhb/ipc365-v851se-ha-bridge`) e clique em **Adicionar**.
3. Atualize a loja, clique em **IPC365 3-Lens Camera Bridge** e clique em **Instalar**.
4. Na aba **Configuração**, adicione sua(s) câmera(s) na lista **`cameras`** (`name` + `target`, ex.: `192.168.1.50:5555` — múltiplas câmeras recebem portas automáticas `8088`, `8089`, `8090`, ... com ADB e MQTT isolados) e clique em **Salvar**.
   - Se você usa o add-on oficial **Mosquitto broker**, o MQTT é configurado **automaticamente** (`mqtt_auto: true`) e todas as **28 entidades** aparecem sozinhas!
5. Clique em **Iniciar** e ative **Mostrar na barra lateral** para abrir o painel das 3 lentes + PTZ + áudio direto dentro do Home Assistant!
6. Adicione os 3 streams localmente via `http://127.0.0.1:8088/stream/cam0.ts` (`cam1.ts`, `cam2.ts`) e snapshots em `http://127.0.0.1:8088/snapshot/cam0.jpg`.

### Opção 2 — Windows (Nativo)
1. Garanta que o ADB esteja instalado (`Minimal ADB and Fastboot` ou `platform-tools` — detectado automaticamente).
2. Conecte uma vez na câmera:
   ```cmd
   adb connect 192.168.1.50:5555
   ```
3. Execute **`start.bat`** (ou passe o IP: `start.bat 192.168.1.50`).
4. Abra **`http://localhost:8088/`** no Chrome ou Edge — as 3 câmeras já abrem ao vivo em **WebCodecs H.264 (`0-Buffer`)**.
5. *(Opcional — RTSP/WebRTC/Snapshots no Windows sem FFmpeg)*: Execute **`scripts\install_go2rtc.bat`** (baixa o `go2rtc.exe` oficial em 1 clique) — o `start.bat` inicia ele automaticamente usando `config/go2rtc.yaml` (`rtsp://<IP_DO_PC>:8554/cam0..2`).
6. *(Opcional — Rodar 24/7 automático ao ligar o Windows)*: Execute **`scripts\install_autostart.bat`**. Para remover depois, execute `scripts\uninstall_autostart.bat`.

### Linux / macOS
```bash
sudo apt install -y adb python3
chmod +x start.sh
./start.sh 192.168.1.50:5555
```

### Docker (Host Linux)
```bash
cd docker
# Edite CAMERA_ADB em docker-compose.yml com o IP:5555 da câmera
mkdir -p data && cp ../bridge_config.example.json data/bridge_config.json
docker compose up -d --build
```

---

## Integração com o Home Assistant

> 📖 **Guia Completo Passo a Passo de Setup no Home Assistant (Add-on + HACS + Múltiplas Câmeras + Card Lovelace + Solução de Problemas):** [docs/SETUP_HOME_ASSISTANT.md](docs/SETUP_HOME_ASSISTANT.md)

### Opção A — Integração Nativa (Marketplace / Manual — Cria automaticamente as 3 Câmeras ao Vivo + 28 Controles/Sensores no MESMO dispositivo!)
Sem precisar de broker MQTT nem configurar Generic Camera manualmente:
1. Instale via **Marketplace de Integrações** adicionando o repositório `https://github.com/pedruhb/ipc365-v851se-ha-bridge` (ou copie manualmente a pasta `custom_components/ipc365_bridge` para `/config/custom_components/ipc365_bridge` e reinicie o Home Assistant).
2. Vá em **Configurações → Dispositivos e Serviços → Adicionar Integração → IPC365 3-Lens Camera Bridge**.
3. Informe o endereço do bridge:
   - **Rodando como Add-on no Home Assistant:** mantenha `http://127.0.0.1:8088` e deixe o **Token de API** em branco. *(Dica: desative `mqtt_auto: false` no Add-on para não duplicar controles/sensores.)*
   - **Rodando no PC / Docker separado:** informe `http://<IP_DO_PC>:8088` e cole o **Token de API**.
4. Pronto! Um único dispositivo (**"Câmera 3 Lentes IPC365"**) cria automaticamente **31 entidades nativas** — incluindo as **3 câmeras ao vivo** (`Lente Principal (PTZ)`, `Lente 2`, `Lente 3`) com streaming/WebRTC nativo do HA + snapshots, junto com todos os botões PTZ, LED, IR, IR-Cut, movimento e telemetria!

### Opção B — MQTT Auto-Discovery + Vídeo Manual (Sem Custom Component)
#### Passo 1 — Controles e Sensores via MQTT Auto-Discovery (Sem escrever YAML!)
1. Abra **`http://localhost:8088/`** no PC onde roda o bridge.
2. No card **Home Assistant, MQTT & Segurança**:
   - Informe o IP do seu broker Mosquitto (normalmente o mesmo IP do Home Assistant), porta (`1883`), usuário e senha.
   - Marque **Ativar MQTT** e clique em **Salvar & Conectar MQTT**.
3. O dispositivo **"Câmera 3 Lentes IPC365"** aparece automaticamente em **Configurações → Dispositivos e Serviços → MQTT** com **28 entidades prontas**:
   - **Luz (dimmer 0–100%):** LED Branco (`PWM9`)
   - **Switch:** LED Infravermelho (`GPIO 234`)
   - **Select:** Filtro IR-Cut (`Dia (Colorido)` / `Noite (IR)`)
   - **Botões:** PTZ Cima, Baixo, Esquerda, Direita, Parar, Reiniciar `zrt_app`, Reconectar ADB
   - **Números:** PTZ Passos (`50–1000`), PTZ Velocidade (`1–10`)
   - **Sensores & Binários:** Movimento / Alarme (`zrt_app`), Último Evento de Movimento, Luminosidade LDR, Temperatura SoC, RAM Disponível, Uso de RAM %, CPU Load, SD Usado %, FPS (Cam 0 / 1 / 2), Transporte de Vídeo, Uptime, Câmera Online, Stream Ativo, Ambiente Escuro (`LDR < 900`).

### Passo 2 — Vídeo das 3 Lentes no Home Assistant
No mesmo card do painel, clique para copiar **`cam0.ts` / `cam1.ts` / `cam2.ts`** (já vêm com o IP do seu PC e o Token):

- **No `go2rtc` do Home Assistant (ou WebRTC Camera):**
  ```yaml
  streams:
    cam_rua_0:
      - http://<IP_DO_PC>:8088/stream/cam0.ts?token=<SEU_TOKEN>
      - ffmpeg:http://<IP_DO_PC>:8088/stream/audio.alaw?token=<SEU_TOKEN>#input=alaw#raw=-ar 8000 -ac 1#audio=pcma
    cam_rua_1:
      - http://<IP_DO_PC>:8088/stream/cam1.ts?token=<SEU_TOKEN>
    cam_rua_2:
      - http://<IP_DO_PC>:8088/stream/cam2.ts?token=<SEU_TOKEN>
  ```
- **Ou direto em Generic Camera (sem add-on extra):**
  Use `http://<IP_DO_PC>:8088/stream/cam0.ts?token=<SEU_TOKEN>` (ou `rtsp://<IP_DO_PC>:8554/cam0` se rodar `go2rtc`).
- Veja em [config/homeassistant_example.yaml](config/homeassistant_example.yaml) um **Card Lovelace pronto** (3 câmeras + controle PTZ + LED/IR/sensores) e a alternativa via REST caso não use MQTT.

---

## Segurança e Recomendações de Rede

1. **Bloqueio automático por IP na câmera (`:9000`):** O `bridge.py` detecta sozinho o IP do PC na LAN e inicia `/tmp/cam_tcp_stream 9000 <IP_DO_PC>`. Qualquer outro dispositivo tentando conectar na porta `9000` é recusado sem interromper o stream.
2. **Token de API automático (`bridge_config.json`):** Gerado na primeira execução.
   - Acessos via `localhost` no PC do bridge são liberados automaticamente.
   - Acessos externos na LAN exigem `Authorization: Bearer <token>`, `X-API-Key: <token>` ou `?token=<token>`.
3. **Allowlist opcional (`allow_ips`):** Você pode listar apenas o IP do Home Assistant em `bridge_config.json` (ex.: `["192.168.1.10"]`).
4. **Proteções de hardware:** `GPIO 139` (Wi-Fi) bloqueado permanentemente; `/api/gpio` cru bloqueado para acessos remotos; PTZ com mutex e intervalo mínimo de 250 ms.
5. **Boas práticas no roteador:** Fixe o IP da câmera e do PC por reserva DHCP e **nunca** exponha as portas `5555` (ADB), `8088` ou `9000` para a internet.

---

## Solução de Problemas

- **Sem imagem / 0 fps:** Confirme se há um cartão microSD inserido e gravando arquivos `.264` em `/media/202*`.
- **FPS menor à noite (~5–6 fps):** O firmware original ativa `super_Starlight_NightVision.limit_fps 5` no escuro; de dia o FPS volta ao normal (~12–15 fps por lente).
- **Atraso (delay):** Como o `zrt_app` grava no cartão SD em blocos de 128 KB, o piso físico de latência é ~1,5–2,5 s. Deixe a opção **0-Buffer** marcada no painel web para o menor atraso possível.
- **Eixos PTZ invertidos em outra revisão de placa:** Use a opção **Inverter Pan/Tilt** ou ajuste o mapeamento em `build_ptz_spi_command()` no `bridge.py`.

---

## License / Licença

Released under the [MIT License](LICENSE). Contributions and PRs for other Allwinner / Puwell / IPC365 board revisions are welcome!
