# Hardware & Firmware Reverse-Engineering Notes (Allwinner V851SE / IPC365 3-Lens)

Technical findings gathered from analyzing the Allwinner `V851SE` (`PC305-B10Y15` / Puwell / IPC365, Tina Linux kernel `4.9.191`, musl `armhf`) firmware.

---

## 1. Why ONVIF & RTSP Do Not Work Natively

- `/config/cfg.txt` contains keys like `onvif.onvif_enable 0`, but editing it manually reverts to `0` on startup: `libcommon.so` validates the configuration file MD5 and automatically restores `/default/default_cfg.txt` on mismatch.
- Binary string/symbol inspection of `/usr/bin/zrt_app` and `/usr/bin/Daemon_app` confirms **no ONVIF server (`GetStreamUri`, SOAP, port `8899`) and no RTSP server (port `554`)** are compiled in — only proprietary cloud/P2P protocols and local ADB (`5555`).

---

## 2. Multiplexed `.264` Recording Container Format

`zrt_app` writes all 3× 1080p H.264 lenses and G.711 A-law audio unencrypted into `/media/YYYY-MM-DD/HH-MM-SS(<uid>).264` (10-minute rolling files, flushed in 128 KB chunks):

- **Optional 16-byte file header:** `78 56 34 12 "H264" ...`
- **Per-packet 12-byte little-endian header:** `struct.unpack("<III", hdr)` → `(ptype, plen, unix_ts)`
  - `ptype == 0` (**H.264 Keyframe / IDR**):
    - Payload starts with a custom SEI NAL (`00 00 00 01 06 F0 ...`) followed by SPS (`00 00 00 01 67`), PPS (`00 00 00 01 68`), and IDR (`00 00 00 01 65`).
    - **Channel ID (`0`, `1`, `2`):** `(payload[21] >> 6) & 0x03`.
  - `ptype == 1` (**H.264 P-frame / Slice**):
    - Payload starts with a 24-byte SEI header (`00 00 00 01 06 F0 ...`) followed by the slice NAL (`00 00 00 01 41`/`61`).
    - **Channel ID (`0`, `1`, `2`):** `payload[11] & 0x07`.
  - `ptype == 3` (**Audio**):
    - Raw **G.711 A-law** (`8 kHz`, mono, typically `320 bytes` per packet).

---

## 3. Native PTZ Control (`TMI8150B` on `/dev/spidev3.0`)

The camera uses a **TMI8150B** dual stepper motor driver wired to `/dev/spidev3.0`. Raw 2-byte SPI register writes work directly via `/dev/spidev3.0` (`byte0 = 0x80 | (reg & 0x7F)`, `byte1 = value`):

- **Global Control Register (`0x02` — `GCTRL`):**
  - Must be set to **`0x89`** (`GRESET=1 | GENABLE=1 | CLK_RDY=1`).
  - **CRITICAL:** Never write `0x81` (`GENABLE=0`) when stopping motors! Disabling `GENABLE` globally causes `zrt_app`'s `_ConfigSEI` to fail and zero out SEI channel bits (mixing all 3 lenses into `cam0`).
- **Working Channel Mode:** `Manual (0x87)` (`CH_EN=1, MODE=111`), clock register (`0x06`/`0x16`) with `prediv=0` (`div = 4..31`).
- **Verified PCB Axis Mapping (`PC305-B10Y15`):**
  - **Tilt (Up / Down):** `CH12` (`CTRL=0x04`, `SET=0x05`, `CLK=0x06`) → `up = 0x65`, `down = 0x6A`.
  - **Pan (Left / Right):** `CH34` (`CTRL=0x14`, `SET=0x15`, `CLK=0x16`) → `left = 0x6A`, `right = 0x65`.
  - **Stop:** Write `0x60` to `SET` (`0x05`/`0x15`) and `0x07` to `CTRL` (`0x04`/`0x14`) — keeping `0x02 = 0x89` untouched.

---

## 4. Peripheral & Sensor Map

| Peripheral | Linux Sysfs Path | Notes |
| :--- | :--- | :--- |
| White LED (Dimmer) | `/sys/class/pwm/pwmchip0/pwm9` | `period=50000`, `enable=1`, `duty_cycle=0..50000` |
| Infrared LED | `/sys/class/gpio/gpio234/value` | `0` = Off, `1` = On |
| IR-Cut Filter | `/sys/class/gpio/gpio130` & `gpio138` | Day: `130=1, 138=0`; Night: `130=0, 138=1` |
| **Wi-Fi Enable** | `/sys/class/gpio/gpio139` | **DO NOT TOGGLE** (cuts Wi-Fi immediately!) |
| Light Sensor (LDR) | `/sys/class/gpadc/data` | Stock thresholds: `day2night=900`, `night2day=1600` |
| SoC Thermal | `/sys/class/thermal/thermal_zone0..2/temp` | Millidegrees Celsius (`÷ 1000`) |
| Board GPIOs | `gpio68`, `gpio69`, `gpio128`, `gpio132` | Exposed in sysfs |

---

## 5. Why `cam_tcp_stream` Uses `poll()` + `lseek()`

The stock kernel is **Linux `4.9.191`** (32-bit ARMv7, pre-5.1). Modern musl toolchains (1.2.x, 64-bit `time_t`) introduce `time64`/`statx` syscalls that can diverge from older kernels or FUSE mounts. `cam_tcp_stream.c` deliberately relies only on timeless kernel-agnostic syscalls (`socket`, `bind`, `listen`, `accept`, `poll` with `int` milliseconds, `open`, `lseek(SEEK_END)`, `read`, `send`, `opendir`, `readdir`), guaranteeing compatibility and `< 200 KB` RSS on the 60 MB RAM camera.
