#!/usr/bin/env python3
"""
Allwinner V851SE / IPC365 (zrt_app) -> Home Assistant & go2rtc Bridge
---------------------------------------------------------------------
Optimized for low latency, smooth playback, and 24/7 stability:
- Auto-deploys ultra-lightweight static ARMv7 TCP streamer (/tmp/cam_tcp_stream)
  onto camera RAM and streams directly over LAN TCP :9000 (bypasses ADB 4KB
  window bottleneck: ~15ms per 128KB instead of ~517ms, <200KB RAM on camera)
- Automatic fallback to incremental raw-binary ADB `sync:RECV` if TCP :9000
  is unavailable
- Direct TCP communication with local ADB server (127.0.0.1:5037) with 24/7
  auto-reconnect, IP persistence, and zombie recovery
- Appends H.264 AUD (00 00 00 01 09 F0) after every access unit so WebCodecs,
  go2rtc, and FFmpeg decode the final frame of each burst immediately (0ms wait)
- Dedicated background sensor poller thread (HTTP /api/sensors answers in <1ms)
- Native TMI8150B SPI PTZ control + 1-click SPI kernel diagnostic
"""

import argparse
from datetime import datetime
import hashlib
import hmac
import ipaddress
import json
import logging
from logging.handlers import RotatingFileHandler
import os
import queue
import re
import secrets
import select
import shutil
import signal
import socket
import socketserver
import struct
import subprocess
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, HTTPServer
from urllib.parse import parse_qs, urlparse

from ts_muxer import MpegTsMuxer
from ha_mqtt import HAMqttClient

logger = logging.getLogger("camera_bridge")


def setup_logging(base_dir: str):
    log_path = os.path.join(base_dir, "bridge.log")
    logger.setLevel(logging.INFO)
    if not logger.handlers:
        fmt = logging.Formatter("[%(asctime)s] %(levelname)s %(message)s", "%Y-%m-%d %H:%M:%S")
        fh = RotatingFileHandler(log_path, maxBytes=2 * 1024 * 1024, backupCount=3, encoding="utf-8")
        fh.setFormatter(fmt)
        logger.addHandler(fh)


def log_info(msg: str):
    sys.stderr.write(msg + "\n")
    try:
        logger.info(msg)
    except Exception:
        pass


def get_local_ip_for(peer_ip: str = "8.8.8.8", peer_port: int = 5555) -> str:
    """Detects this host's LAN IPv4 address used to reach peer_ip (no packets sent)."""
    s = None
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect((peer_ip, peer_port))
        ip = s.getsockname()[0]
        if ip and not ip.startswith("127."):
            return ip
    except Exception:
        pass
    finally:
        if s:
            try:
                s.close()
            except Exception:
                pass
    return ""


def default_config() -> dict:
    return {
        "camera_target": "",
        "port": 8088,
        "tcp_port": 9000,
        "security": {
            "require_token_remote": True,
            "api_token": secrets.token_hex(16),
            "allow_ips": [],
            "allow_remote_gpio": False,
            "ptz_min_interval_ms": 250,
        },
        "mqtt": {
            "enabled": False,
            "host": "",
            "port": 1883,
            "username": "",
            "password": "",
            "base_topic": "ipc365_cam",
            "discovery_prefix": "homeassistant",
            "node_id": "ipc365_3lens",
            "device_name": "Câmera 3 Lentes IPC365",
        },
    }


def load_or_create_config(cfg_path: str) -> dict:
    base = default_config()
    changed = False
    if os.path.isfile(cfg_path):
        try:
            with open(cfg_path, "r", encoding="utf-8") as fh:
                loaded = json.load(fh)
            if isinstance(loaded, dict):
                for k in ("camera_target", "port", "tcp_port"):
                    if k in loaded:
                        base[k] = loaded[k]
                if isinstance(loaded.get("security"), dict):
                    base["security"].update(loaded["security"])
                if isinstance(loaded.get("mqtt"), dict):
                    base["mqtt"].update(loaded["mqtt"])
        except Exception as exc:
            log_info(f"[CFG] Erro ao ler {cfg_path}: {exc}")
    else:
        changed = True

    if not base["security"].get("api_token"):
        base["security"]["api_token"] = secrets.token_hex(16)
        changed = True

    if changed:
        save_config(cfg_path, base)
    return base


def save_config(cfg_path: str, cfg: dict):
    try:
        tmp = cfg_path + ".tmp"
        with open(tmp, "w", encoding="utf-8") as fh:
            json.dump(cfg, fh, indent=2, ensure_ascii=False)
        os.replace(tmp, cfg_path)
    except Exception as exc:
        log_info(f"[CFG] Erro ao salvar {cfg_path}: {exc}")

# Safe GPIO pins that can be toggled via /api/gpio (excludes GPIO 139 Wi-Fi enable!)
SAFE_GPIO_PINS = {68, 69, 128, 130, 132, 138, 234}

PWM_BASE = "/sys/class/pwm/pwmchip0/pwm9"
PWM_PERIOD_DEFAULT = 50000

# Standard H.264 Access Unit Delimiter (forces decoders to output the frame immediately)
H264_AUD = b"\x00\x00\x00\x01\x09\xf0"

# Zero-CPU camera-side chunker:
# - Starts at last 128KB of active .264 file (aligned to 4096)
# - Polls every 50ms for newly flushed data
# - Copies up to 256KB (64 x 4KB) into /tmp/.cam_chunk (takes ~2ms in RAM)
# - Auto-catches up only if > 2MB behind live edge (prevents daytime GOP drops!)
CAMERA_CHUNK_SCRIPT = (
    'F=""; OFF=0; '
    'while true; do '
    'N=$(ls /media/202*/*.264 2>/dev/null | tail -n 1); '
    'if [ -z "$N" ]; then sleep 1; continue; fi; '
    'if [ "$N" != "$F" ]; then '
    'F="$N"; SZ=$(stat -c %s "$F" 2>/dev/null || echo 0); '
    'if [ "$OFF" -eq 0 ] && [ "$SZ" -gt 131072 ]; then '
    'BLOCKS=$(( (SZ - 131072) / 4096 )); OFF=$(( BLOCKS * 4096 )); '
    'else OFF=0; fi; fi; '
    'SZ=$(stat -c %s "$F" 2>/dev/null || echo 0); '
    'if [ $((SZ - OFF)) -gt 2097152 ]; then '
    'BLOCKS=$(( (SZ - 262144) / 4096 )); OFF=$(( BLOCKS * 4096 )); fi; '
    'if [ "$SZ" -gt "$OFF" ]; then '
    'SKIP=$(( OFF / 4096 )); CNT=$(( (SZ - OFF) / 4096 )); '
    'if [ "$CNT" -gt 64 ]; then CNT=64; fi; '
    'if [ "$CNT" -gt 0 ]; then '
    'dd if="$F" bs=4096 skip=$SKIP count=$CNT of=/tmp/.cam_chunk 2>/dev/null; '
    'OFF=$(( OFF + CNT * 4096 )); '
    'echo "CHUNK $((CNT * 4096))"; '
    'read _ack || break; fi; '
    'else usleep 50000 2>/dev/null || sleep 1; fi; '
    'done; rm -f /tmp/.cam_chunk'
)

CAMERA_SENSORS_SCRIPT = (
    'echo "===LDR==="; cat /sys/class/gpadc/data 2>/dev/null; '
    'echo "===PWM9==="; '
    'for k in period duty_cycle enable polarity; do printf "%s=%s\\n" "$k" "$(cat /sys/class/pwm/pwmchip0/pwm9/$k 2>/dev/null)"; done; '
    'echo "===GPIO==="; '
    'for p in 234 130 138 68 69 128 132 139; do '
    'if [ -d "/sys/class/gpio/gpio$p" ]; then '
    'printf "%s=%s:%s\\n" "$p" "$(cat /sys/class/gpio/gpio$p/direction 2>/dev/null)" "$(cat /sys/class/gpio/gpio$p/value 2>/dev/null)"; fi; done; '
    'echo "===THERMAL==="; '
    'for t in /sys/class/thermal/thermal_zone*/temp; do [ -r "$t" ] && printf "%s=%s\\n" "$t" "$(cat "$t" 2>/dev/null)"; done; '
    'echo "===MEM==="; grep -E "MemTotal|MemFree|MemAvailable|Buffers|Cached" /proc/meminfo 2>/dev/null; '
    'echo "===LOAD==="; cat /proc/loadavg 2>/dev/null; '
    'echo "===UPTIME==="; cat /proc/uptime 2>/dev/null; '
    'echo "===WIFI==="; cat /proc/net/wireless 2>/dev/null; '
    'echo "===NET==="; ifconfig wlan0 2>/dev/null | grep -E "inet |HWaddr"; ifconfig eth0 2>/dev/null | grep -E "inet |HWaddr"; '
    'echo "===DF==="; df -k /media /config /log 2>/dev/null; '
    'echo "===PROCS==="; for p in zrt_app Daemon_app allwin_fuse adbd cam_tcp_stream; do printf "%s=%s\\n" "$p" "$(pidof $p 2>/dev/null)"; done; '
    'echo "===LAST264==="; F=$(ls /media/202*/*.264 2>/dev/null | tail -n 1); [ -n "$F" ] && printf "%s|%s\\n" "$F" "$(stat -c %s "$F" 2>/dev/null)"; '
    'echo "===CFG==="; grep -E "^(nightScenes\\.|led_info\\.|alarm_mode\\.|audio_volume\\.|guardconfig\\.(h|v)_resetdegree|abnormalreset\\.|devName\\.|wifi\\.Ssid)" /config/cfg.txt 2>/dev/null; '
    'echo "===MOTION==="; tail -n 120 /var/log/host.log 2>/dev/null | grep -iE "\\[alarm\\] alarm_type=|alarm->alarm_type|VAS_ALARM|human_detect|motion_detect" | tail -n 1; '
    'echo "===NOW==="; date "+%Y-%m-%d %H:%M:%S" 2>/dev/null; '
    'echo "===PTZ_DEV==="; [ -e /dev/spidev3.0 ] && echo "/dev/spidev3.0" || echo "none"'
)


def find_adb(explicit_path: str = "") -> str:
    candidates = []
    if explicit_path:
        candidates.append(explicit_path)
    env_adb = os.environ.get("ADB_PATH")
    if env_adb:
        candidates.append(env_adb)
    which_adb = shutil.which("adb")
    if which_adb:
        candidates.append(which_adb)
    candidates.extend([
        r"C:\Program Files (x86)\Minimal ADB and Fastboot\adb.exe",
        r"C:\Program Files\Minimal ADB and Fastboot\adb.exe",
        r"C:\platform-tools\adb.exe",
        "/usr/bin/adb",
        "/usr/local/bin/adb",
    ])
    for path in candidates:
        if path and os.path.isfile(path):
            return path
    return "adb"


def find_ffmpeg() -> str:
    return shutil.which("ffmpeg") or ""


def tmi8150_write_cmd(reg: int, val: int) -> str:
    b0 = 0x80 | (reg & 0x7F)
    b1 = val & 0xFF
    return f"printf '\\{b0:03o}\\{b1:03o}' > /dev/spidev3.0"


def build_ptz_spi_command(
    direction: str,
    steps: int = 250,
    speed: int = 4,
    swap_axes: bool = False,
    mode: str = "manual",
    hold: bool = False,
) -> str:
    if direction == "stop":
        return " 2>&1; ".join([
            tmi8150_write_cmd(0x05, 0x60),
            tmi8150_write_cmd(0x04, 0x07),
            tmi8150_write_cmd(0x15, 0x60),
            tmi8150_write_cmd(0x14, 0x07),
            "echo OK_STOP",
        ])

    # Clock divider (prediv=0, div=5..24 -> datasheet default is 0x07 = ~213 steps/s @ 1/64)
    clk_reg = max(4, min(31, (11 - speed) * 2 + 3))
    dur_us = max(100000, min(4000000, steps * 3500))

    # Calibrated PCB mapping for PC305-B10Y15 / V851SE:
    #   Tilt (up/down)    -> CH12 (0x04..0x06): up=0x05, down=0x0A
    #   Pan  (left/right) -> CH34 (0x14..0x16): left=0x0A, right=0x05
    is_vert = direction in ("up", "down")
    use_ch12 = (not is_vert) if swap_axes else is_vert

    if use_ch12:
        r_ctrl, r_set, r_clk = 0x04, 0x05, 0x06
        r_pcntl, r_ccntl, r_ccnth, r_psetl, r_csetl, r_cseth = 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C
    else:
        r_ctrl, r_set, r_clk = 0x14, 0x15, 0x16
        r_pcntl, r_ccntl, r_ccnth, r_psetl, r_csetl, r_cseth = 0x17, 0x18, 0x19, 0x1A, 0x1B, 0x1C

    dir_bits = 0x05 if direction in ("up", "right") else 0x0A
    drive = (0x70 | dir_bits) if mode == "auto" else (0x60 | dir_bits)

    mode_map = {
        "manual":  0x87,  # CH_EN=1, MODE=111 (confirmado funcional nesta placa!)
        "phase12": 0x82,  # CH_EN=1, MODE=010 (1-2 phase)
        "phase22": 0x83,  # CH_EN=1, MODE=011 (2-2 phase)
        "auto":    0x86,  # CH_EN=1, MODE=110 (auto step/cycle)
    }
    ctrl_on = mode_map.get(mode, 0x87)

    cmds = [
        tmi8150_write_cmd(0x02, 0x89),  # GRESET=1 | GENABLE=1 | CLK_RDY=1 (HABILITA MOTOR!)
        tmi8150_write_cmd(r_clk, clk_reg),
    ]

    if hold:
        # Press-and-hold continuous mode: starts motor cleanly; caller/safety timer sends stop
        cmds.extend([
            tmi8150_write_cmd(r_set, drive),
            tmi8150_write_cmd(r_ctrl, ctrl_on),
        ])
    elif mode == "auto":
        cyc = max(2, min(2000, steps // 2))
        cmds.extend([
            tmi8150_write_cmd(r_ctrl, 0x06),
            tmi8150_write_cmd(r_pcntl, 0x00),
            tmi8150_write_cmd(r_ccntl, 0x00),
            tmi8150_write_cmd(r_ccnth, 0x00),
            tmi8150_write_cmd(r_psetl, 0x00),
            tmi8150_write_cmd(r_csetl, cyc & 0xFF),
            tmi8150_write_cmd(r_cseth, (cyc >> 8) & 0x1F),
            tmi8150_write_cmd(r_set, drive),
            tmi8150_write_cmd(r_ctrl, ctrl_on),
        ])
    else:
        cmds.extend([
            tmi8150_write_cmd(r_set, drive),
            tmi8150_write_cmd(r_ctrl, ctrl_on),
            f"usleep {dur_us}",
            tmi8150_write_cmd(r_set, 0x60),
            tmi8150_write_cmd(r_ctrl, ctrl_on & 0x7F),
        ])

    cmds.append("echo OK_SPI_EXIT=$?")
    return " 2>&1; ".join(cmds)


def _recv_exact(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("ADB socket fechado inesperadamente")
        buf.extend(chunk)
    return bytes(buf)


def _adb_wire_cmd(sock: socket.socket, cmd: str):
    payload = cmd.encode("utf-8")
    sock.sendall(f"{len(payload):04x}".encode("ascii") + payload)
    status = _recv_exact(sock, 4)
    if status == b"OKAY":
        return
    if status == b"FAIL":
        elen = int(_recv_exact(sock, 4).decode("ascii"), 16)
        emsg = _recv_exact(sock, elen).decode("utf-8", errors="replace")
        raise RuntimeError(f"ADB FAIL ({cmd[:32]}): {emsg}")
    raise RuntimeError(f"ADB resposta inesperada: {status!r}")


class ADBClient:
    """
    Self-healing ADB client for 24/7 Wi-Fi camera operation:
    - Communicates directly with local ADB server (127.0.0.1:5037) over TCP
    - Auto-discovers and persists the camera IP:5555 into bridge_state.json
    - Handles zombie 'offline' states (disconnect -> connect) and wedged ADB server
      (kill-server -> start-server -> connect) with smart backoff
    - Fast TCP reachability probe on camera:5555 before spawning adb connect
    """

    def __init__(
        self,
        adb_path: str,
        target: str = "",
        state_file: str = "",
        adb_host: str = "127.0.0.1",
        adb_port: int = 5037,
    ):
        self.adb_path = adb_path
        self.state_file = state_file
        self.adb_host = adb_host
        self.adb_port = adb_port
        self.ctrl_lock = threading.Lock()
        self.reconnect_lock = threading.Lock()

        self.target = self._normalize_target(target)
        if not self.target:
            self.target = self._load_saved_target()

        self.connected = False
        self.state = "initializing"
        self.last_error = ""
        self.reconnect_count = 0
        self.consecutive_failures = 0
        self.last_connected_ts = 0.0
        self.last_reconnect_attempt = 0.0
        self.started_ts = time.time()

    @staticmethod
    def _normalize_target(t: str) -> str:
        t = (t or "").strip()
        if not t:
            return ""
        if ":" not in t and re.match(r"^\d+\.\d+\.\d+\.\d+$", t):
            return f"{t}:5555"
        return t

    def _load_saved_target(self) -> str:
        if not self.state_file or not os.path.isfile(self.state_file):
            return ""
        try:
            with open(self.state_file, "r", encoding="utf-8") as fh:
                data = json.load(fh)
            return self._normalize_target(data.get("target", ""))
        except Exception:
            return ""

    def _save_target(self, target: str):
        if not self.state_file or not target:
            return
        try:
            with open(self.state_file, "w", encoding="utf-8") as fh:
                json.dump({"target": target, "updated_ts": int(time.time())}, fh, indent=2)
        except Exception:
            pass

    def set_target(self, new_target: str):
        norm = self._normalize_target(new_target)
        if norm and norm != self.target:
            self.target = norm
            self._save_target(norm)

    def _probe_tcp_target(self, timeout: float = 2.0) -> bool:
        if not self.target or ":" not in self.target:
            return True
        host, port_s = self.target.rsplit(":", 1)
        try:
            port = int(port_s)
        except ValueError:
            return True
        try:
            with socket.create_connection((host, port), timeout=timeout):
                return True
        except OSError:
            return False

    def _run_adb(self, args: list, timeout: float = 8.0) -> str:
        cmd = [self.adb_path]
        if self.adb_port and self.adb_port != 5037:
            cmd.extend(["-P", str(self.adb_port)])
        cmd.extend(args)
        res = subprocess.run(
            cmd,
            capture_output=True,
            text=True,
            timeout=timeout,
        )
        return (res.stdout + " " + res.stderr).strip()

    def _discover_active_target(self):
        """If running without explicit target, learn the active TCP IP:5555 from `adb devices`."""
        try:
            out = self._run_adb(["devices"], timeout=5.0)
            for line in out.splitlines()[1:]:
                parts = line.strip().split()
                if len(parts) >= 2 and parts[1] == "device":
                    serial = parts[0]
                    if ":" in serial:
                        self.set_target(serial)
                    return serial
        except Exception:
            pass
        return ""

    def _open_transport(self, timeout: float = 8.0) -> socket.socket:
        sock = socket.create_connection((self.adb_host, self.adb_port), timeout=timeout)
        try:
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
        except Exception:
            pass
        if self.target:
            _adb_wire_cmd(sock, f"host:transport:{self.target}")
        else:
            _adb_wire_cmd(sock, "host:transport-any")
        return sock

    def _verify_live_echo(self) -> bool:
        """Verifies the camera actually responds on shell (catches half-open zombie ADB links)."""
        sock = None
        try:
            sock = self._open_transport(timeout=3.0)
            _adb_wire_cmd(sock, "shell:echo OK_PING")
            data = sock.recv(64)
            return b"OK_PING" in data
        except Exception:
            return False
        finally:
            if sock:
                try:
                    sock.close()
                except Exception:
                    pass

    def ensure_connected(self, force_reconnect: bool = False, hard_reset: bool = False) -> bool:
        # Fast path: transport already live and responsive
        if not force_reconnect and not hard_reset:
            if self._verify_live_echo():
                if not self.target:
                    self._discover_active_target()
                self.connected = True
                self.state = "online"
                self.consecutive_failures = 0
                self.last_connected_ts = time.time()
                self.last_error = ""
                return True

        with self.reconnect_lock:
            # Double-check inside lock in case another thread just recovered
            if not force_reconnect and not hard_reset and self._verify_live_echo():
                self.connected = True
                self.state = "online"
                self.consecutive_failures = 0
                self.last_connected_ts = time.time()
                self.last_error = ""
                return True

            self.connected = False
            self.state = "reconnecting"
            self.last_reconnect_attempt = time.time()
            self.consecutive_failures += 1

            try:
                # Start/restart local ADB server if requested or after repeated failures
                if hard_reset or (self.consecutive_failures > 0 and self.consecutive_failures % 6 == 0):
                    sys.stderr.write("[ADB] Reiniciando servidor ADB local (kill-server -> start-server)...\n")
                    try:
                        self._run_adb(["kill-server"], timeout=5.0)
                    except Exception:
                        pass
                    time.sleep(0.6)
                    self._run_adb(["start-server"], timeout=10.0)
                else:
                    # Ensure local ADB server is running
                    try:
                        with socket.create_connection((self.adb_host, self.adb_port), timeout=1.0):
                            pass
                    except OSError:
                        self._run_adb(["start-server"], timeout=10.0)

                if not self.target:
                    discovered = self._discover_active_target()
                    if not discovered and not self.target:
                        self.state = "offline"
                        self.last_error = "Nenhum alvo ADB definido. Informe o IP:5555 no painel ou rode adb connect."
                        return False

                if self.target:
                    # Fast TCP probe before calling adb connect (prevents 15s adb hang on dead IP)
                    if not self._probe_tcp_target(timeout=2.0):
                        self.state = "offline"
                        self.last_error = f"Camera {self.target} inacessivel via TCP (reiniciando ou fora do Wi-Fi)"
                        return False

                    # Always disconnect first when forcing or recovering from zombie/offline state
                    try:
                        self._run_adb(["disconnect", self.target], timeout=4.0)
                    except Exception:
                        pass

                    out = self._run_adb(["connect", self.target], timeout=6.0)
                    ok = ("connected" in out.lower()) and ("unable" not in out.lower()) and ("failed" not in out.lower())
                    if ok and self._verify_live_echo():
                        self.connected = True
                        self.state = "online"
                        self.reconnect_count += 1
                        self.consecutive_failures = 0
                        self.last_connected_ts = time.time()
                        self.last_error = ""
                        self._save_target(self.target)
                        sys.stderr.write(f"[ADB] Reconectado com sucesso em {self.target} (total={self.reconnect_count})\n")
                        return True
                    self.state = "offline"
                    self.last_error = out or f"Falha ao conectar em {self.target}"
                    return False

                # Non-TCP USB/auto device fallback
                if self._verify_live_echo():
                    self.connected = True
                    self.state = "online"
                    self.reconnect_count += 1
                    self.consecutive_failures = 0
                    self.last_connected_ts = time.time()
                    self.last_error = ""
                    return True

                self.state = "offline"
                self.last_error = "Dispositivo ADB nao respondeu"
                return False
            except Exception as exc:
                self.state = "offline"
                self.last_error = str(exc)
                return False

    def backoff_seconds(self) -> float:
        schedule = (1.5, 2.5, 4.0, 6.0, 8.0, 10.0)
        idx = min(max(0, self.consecutive_failures - 1), len(schedule) - 1)
        return schedule[idx]

    def status_dict(self) -> dict:
        return {
            "connected": self.connected,
            "state": self.state,
            "target": self.target or "auto",
            "reconnect_count": self.reconnect_count,
            "consecutive_failures": self.consecutive_failures,
            "last_connected_ts": int(self.last_connected_ts) if self.last_connected_ts else None,
            "last_error": self.last_error,
            "bridge_uptime_s": int(time.time() - self.started_ts),
        }

    def shell(self, command: str, timeout: float = 8.0, retry: bool = True) -> str:
        """Executes shell via direct 127.0.0.1:5037 socket, auto-reconnecting once on error."""
        last_exc = None
        attempts = 2 if retry else 1
        for attempt in range(attempts):
            with self.ctrl_lock:
                sock = None
                try:
                    sock = self._open_transport(timeout=timeout)
                    _adb_wire_cmd(sock, f"shell:{command}")
                    chunks = []
                    while True:
                        data = sock.recv(16384)
                        if not data:
                            break
                        chunks.append(data)
                    self.connected = True
                    self.state = "online"
                    self.last_connected_ts = time.time()
                    self.last_error = ""
                    return b"".join(chunks).decode("utf-8", errors="replace").replace("\r\n", "\n")
                except Exception as exc:
                    last_exc = exc
                    self.last_error = str(exc)
                    self.connected = False
                    self.state = "reconnecting"
                finally:
                    if sock:
                        try:
                            sock.close()
                        except Exception:
                            pass
            if attempt + 1 < attempts:
                if not self.ensure_connected(force_reconnect=True):
                    break
        raise RuntimeError(str(last_exc))

    def open_interactive_shell(self, command: str, timeout: float = 12.0) -> socket.socket:
        sock = self._open_transport(timeout=timeout)
        _adb_wire_cmd(sock, f"shell:{command}")
        return sock

    def open_sync(self, timeout: float = 12.0) -> socket.socket:
        sock = self._open_transport(timeout=timeout)
        _adb_wire_cmd(sock, "sync:")
        return sock

    def open_tcp_tunnel(self, port: int, timeout: float = 8.0) -> socket.socket:
        """Opens a direct TCP stream to 127.0.0.1:<port> on the camera tunneled over ADB."""
        sock = self._open_transport(timeout=timeout)
        _adb_wire_cmd(sock, f"tcp:{int(port)}")
        return sock

    def get_camera_ip(self) -> str:
        """Returns the IPv4 address of the camera if known from target."""
        if self.target and ":" in self.target:
            host = self.target.rsplit(":", 1)[0].strip()
            if re.match(r"^\d+\.\d+\.\d+\.\d+$", host):
                return host
        return ""

    def push_file(self, local_path: str, remote_path: str, mode: int = 0o755, timeout: float = 15.0):
        """Pushes a local file directly to the camera via ADB `sync:SEND` (no adb.exe spawn)."""
        with open(local_path, "rb") as fh:
            data = fh.read()
        mtime = int(os.path.getmtime(local_path))
        spec = f"{remote_path},{0o100000 | (mode & 0o777)}".encode("utf-8")
        sock = None
        try:
            sock = self.open_sync(timeout=timeout)
            sock.sendall(b"SEND" + struct.pack("<I", len(spec)) + spec)
            chunk_sz = 16384
            for off in range(0, len(data), chunk_sz):
                part = data[off : off + chunk_sz]
                sock.sendall(b"DATA" + struct.pack("<I", len(part)) + part)
            sock.sendall(b"DONE" + struct.pack("<I", mtime))
            hdr = _recv_exact(sock, 8)
            tag = hdr[:4]
            val = struct.unpack("<I", hdr[4:8])[0]
            if tag == b"OKAY":
                return
            if tag == b"FAIL":
                emsg = _recv_exact(sock, val).decode("utf-8", errors="replace")
                raise RuntimeError(f"ADB sync SEND FAIL: {emsg}")
            raise RuntimeError(f"ADB sync SEND resposta inesperada: {tag!r}")
        finally:
            if sock:
                try:
                    sock.close()
                except Exception:
                    pass

    def ensure_tcp_binary(self, local_bin: str) -> str:
        """
        Ensures /tmp/cam_tcp_stream is deployed and executable on the camera.
        Returns the camera IPv4 address.
        """
        if not local_bin or not os.path.isfile(local_bin):
            raise FileNotFoundError(f"Binario nao encontrado: {local_bin}")

        cam_ip = self.get_camera_ip()
        if not cam_ip:
            self._discover_active_target()
            cam_ip = self.get_camera_ip()
        if not cam_ip:
            net_out = self.shell("ifconfig wlan0 2>/dev/null | grep 'inet addr'", timeout=4.0)
            m = re.search(r"inet addr:([0-9.]+)", net_out)
            if m:
                cam_ip = m.group(1)
                self.set_target(f"{cam_ip}:5555")
        if not cam_ip:
            raise RuntimeError("IP da camera ainda desconhecido para TCP LAN")

        with open(local_bin, "rb") as fh:
            local_bytes = fh.read()
        local_md5 = hashlib.md5(local_bytes).hexdigest()
        remote_bin = "/tmp/cam_tcp_stream"
        check = self.shell(
            f"md5sum {remote_bin} 2>/dev/null | cut -d' ' -f1",
            timeout=5.0,
        ).strip()
        remote_md5 = check.splitlines()[-1].strip() if check else ""

        if remote_md5 != local_md5:
            sys.stderr.write(f"[TCP] Enviando cam_tcp_stream ({len(local_bytes)} bytes, md5={local_md5[:8]}) para {remote_bin}...\n")
            tmp_remote = remote_bin + ".new"
            self.push_file(local_bin, tmp_remote, mode=0o755)
            self.shell(
                f"killall cam_tcp_stream 2>/dev/null; "
                f"mv -f {tmp_remote} {remote_bin}; "
                f"chmod 755 {remote_bin}",
                timeout=6.0,
            )

        return cam_ip


class ChannelHub:
    """
    Thread-safe GOP-aware pub/sub hub:
    - Caches the complete current intact GOP (keyframe + sequential P-frames) so new clients
      never receive a stale keyframe followed by mismatched later P-frames (prevents smearing!).
    - Tracks per-subscriber wait_kf gate: if a slow client ever overflows its queue, all
      subsequent P-frames are skipped until the next clean IDR keyframe arrives.
    """

    def __init__(self, name: str, is_video: bool = True):
        self.name = name
        self.is_video = is_video
        self.lock = threading.Lock()
        self.subscribers = {}  # queue.Queue -> {"wait_kf": bool}
        self.last_keyframe = b""
        self.current_gop = []
        self.total_frames = 0
        self.total_keyframes = 0
        self.total_bytes = 0
        self.last_frame_ts = 0.0
        self.cam_ts = 0
        self._win = []

    def publish(self, data: bytes, is_keyframe: bool, cam_ts: int):
        now = time.monotonic()
        # Append H.264 AUD so every downstream decoder flushes the frame immediately
        wire_data = (data + H264_AUD) if self.is_video else data
        with self.lock:
            self.total_frames += 1
            self.total_bytes += len(data)
            self.last_frame_ts = time.time()
            self.cam_ts = cam_ts
            if self.is_video:
                if is_keyframe:
                    self.total_keyframes += 1
                    self.last_keyframe = wire_data
                    self.current_gop = [wire_data]
                elif self.current_gop and len(self.current_gop) < 150:
                    self.current_gop.append(wire_data)
                elif self.current_gop:
                    # GOP grew unexpectedly long; clear cache so new subscribers wait for next IDR
                    self.current_gop = []

            self._win.append((now, len(data)))
            cutoff = now - 5.0
            while self._win and self._win[0][0] < cutoff:
                self._win.pop(0)

            dead = []
            for q, state in self.subscribers.items():
                if self.is_video and state["wait_kf"]:
                    if not is_keyframe:
                        continue
                    state["wait_kf"] = False
                try:
                    q.put_nowait(wire_data)
                except queue.Full:
                    if self.is_video:
                        if is_keyframe:
                            try:
                                while True:
                                    q.get_nowait()
                            except queue.Empty:
                                pass
                            try:
                                q.put_nowait(wire_data)
                                state["wait_kf"] = False
                            except Exception:
                                dead.append(q)
                        else:
                            # Dropped a P-frame -> GOP reference chain broken; wait cleanly for next IDR!
                            state["wait_kf"] = True
            for q in dead:
                self.subscribers.pop(q, None)

    def subscribe(self) -> queue.Queue:
        q = queue.Queue(maxsize=180)
        with self.lock:
            wait_kf = False
            if self.is_video:
                if self.current_gop and len(self.current_gop) <= 150:
                    for frame in self.current_gop:
                        try:
                            q.put_nowait(frame)
                        except queue.Full:
                            wait_kf = True
                            break
                else:
                    if self.last_keyframe:
                        try:
                            q.put_nowait(self.last_keyframe)
                        except queue.Full:
                            pass
                    wait_kf = True
            self.subscribers[q] = {"wait_kf": wait_kf}
        return q

    def unsubscribe(self, q: queue.Queue):
        with self.lock:
            self.subscribers.pop(q, None)

    def stats(self) -> dict:
        now = time.monotonic()
        with self.lock:
            cutoff = now - 5.0
            while self._win and self._win[0][0] < cutoff:
                self._win.pop(0)
            if len(self._win) >= 2:
                dt = max(0.5, now - self._win[0][0])
                fps = round(len(self._win) / dt, 1)
                kbps = round((sum(x[1] for x in self._win) * 8.0) / (dt * 1000.0), 1)
            else:
                fps = 0.0
                kbps = 0.0
            return {
                "name": self.name,
                "fps": fps,
                "kbps": kbps,
                "frames": self.total_frames,
                "keyframes": self.total_keyframes,
                "has_keyframe": len(self.last_keyframe) > 0,
                "clients": len(self.subscribers),
                "last_ts": self.cam_ts,
                "age_s": round(time.time() - self.last_frame_ts, 1) if self.last_frame_ts else None,
            }


class StreamDemuxer:
    """
    Demuxes the Puwell/ZRT multiplexed .264 container incrementally.
    Primary transport: direct LAN TCP stream from /tmp/cam_tcp_stream (:9000)
    on the camera (bypasses ADB 4KB window limit, ~15ms per 128KB).
    Automatic fallback: incremental raw-binary ADB `sync:RECV`.
    Includes a 12s stall watchdog with auto-reconnect.
    """

    def __init__(
        self,
        adb: ADBClient,
        demo_file: str = "",
        tcp_bin: str = "",
        tcp_port: int = 9000,
        tcp_host_override: str = "",
    ):
        self.adb = adb
        self.demo_file = demo_file
        self.tcp_bin = tcp_bin
        self.tcp_port = tcp_port
        self.tcp_host_override = tcp_host_override
        self.channels = {
            0: ChannelHub("cam0", is_video=True),
            1: ChannelHub("cam1", is_video=True),
            2: ChannelHub("cam2", is_video=True),
        }
        self.audio = ChannelHub("audio", is_video=False)
        self.running = False
        self.status = "stopped"
        self.transport_mode = "none"
        self.camera_allow_ip = ""
        self.resyncs = 0
        self.bytes_in = 0
        self.last_data_monotonic = 0.0
        self._thread = None
        self._buf = bytearray()
        self._synced = False
        self._ch_wait_kf = {0: True, 1: True, 2: True}
        self._force_restart = threading.Event()

    def _reset_stream_state(self):
        self._buf.clear()
        self._synced = False
        self._ch_wait_kf = {0: True, 1: True, 2: True}

    def start(self):
        self.running = True
        self._thread = threading.Thread(target=self._run_loop, name="demuxer", daemon=True)
        self._thread.start()

    def stop(self):
        self.running = False
        self._force_restart.set()

    def request_reconnect(self):
        """Immediately aborts the current stream session so _run_loop reconnects."""
        self._force_restart.set()

    @staticmethod
    def _is_valid_header(buf: bytearray, pos: int) -> bool:
        if pos + 18 > len(buf):
            return False
        ptype, plen, pts = struct.unpack_from("<III", buf, pos)
        if ptype not in (0, 1, 3):
            return False
        if plen < 16 or plen > 600000:
            return False
        if pts < 1500000000 or pts > 2200000000:
            return False
        if ptype in (0, 1):
            if buf[pos + 12 : pos + 18] != b"\x00\x00\x00\x01\x06\xf0":
                return False
        elif ptype == 3:
            if plen > 4096:
                return False
        return True

    def _find_sync(self, buf: bytearray) -> int:
        idx = buf.find(b"\x78\x56\x34\x12H264")
        if idx != -1 and idx + 16 + 18 <= len(buf):
            if self._is_valid_header(buf, idx + 16):
                return idx + 16

        search_from = 12
        while True:
            sei = buf.find(b"\x00\x00\x00\x01\x06\xf0", search_from)
            if sei == -1:
                return -1
            cand = sei - 12
            if self._is_valid_header(buf, cand):
                _, plen, _ = struct.unpack_from("<III", buf, cand)
                nxt = cand + 12 + plen
                if nxt + 18 <= len(buf):
                    if self._is_valid_header(buf, nxt) or buf[nxt : nxt + 8] == b"\x78\x56\x34\x12H264":
                        return cand
                else:
                    return -2
            search_from = sei + 6

    def _dispatch_packet(self, ptype: int, payload: bytes, pts: int):
        if ptype == 0 and len(payload) > 200:
            ch = (payload[21] >> 6) & 0x03
            sps_idx = payload.find(b"\x00\x00\x00\x01\x67", 0, min(320, len(payload)))
            if sps_idx != -1 and ch in self.channels:
                self._ch_wait_kf[ch] = False
                self.channels[ch].publish(payload[sps_idx:], is_keyframe=True, cam_ts=pts)
        elif ptype == 1 and len(payload) > 28:
            ch = payload[11] & 0x07
            if ch not in self.channels or self._ch_wait_kf.get(ch, True):
                return
            slice_idx = payload.find(b"\x00\x00\x00\x01", 16, min(64, len(payload)))
            if slice_idx == -1:
                return
            self.channels[ch].publish(payload[slice_idx:], is_keyframe=False, cam_ts=pts)
        elif ptype == 3:
            self.audio.publish(payload, is_keyframe=False, cam_ts=pts)

    def feed_bytes(self, data: bytes, pace_demo: bool = False):
        """Incrementally parses bytes and dispatches complete, boundary-verified frames."""
        if not data:
            return
        self.bytes_in += len(data)
        self.last_data_monotonic = time.monotonic()
        buf = self._buf
        buf.extend(data)

        while True:
            if not self._synced:
                pos = self._find_sync(buf)
                if pos == -2:
                    break
                if pos == -1:
                    if len(buf) > 32768:
                        del buf[:-64]
                    break
                if pos > 0:
                    del buf[:pos]
                self._synced = True
                self._ch_wait_kf = {0: True, 1: True, 2: True}
                self.resyncs += 1

            if len(buf) >= 16 and buf[:8] == b"\x78\x56\x34\x12H264":
                del buf[:16]
                self._ch_wait_kf = {0: True, 1: True, 2: True}
                continue

            if len(buf) < 18:
                break

            if not self._is_valid_header(buf, 0):
                self._synced = False
                self._ch_wait_kf = {0: True, 1: True, 2: True}
                del buf[:1]
                continue

            ptype, plen, pts = struct.unpack_from("<III", buf, 0)
            total_needed = 12 + plen
            # Wait for next packet's 18-byte header so truncated/spliced packets are NEVER emitted
            if len(buf) < total_needed + 18:
                break

            next_ok = (
                self._is_valid_header(buf, total_needed)
                or buf[total_needed : total_needed + 8] == b"\x78\x56\x34\x12H264"
            )
            if not next_ok:
                self._synced = False
                self._ch_wait_kf = {0: True, 1: True, 2: True}
                del buf[:1]
                continue

            payload = bytes(buf[12:total_needed])
            del buf[:total_needed]
            self._dispatch_packet(ptype, payload, pts)
            if pace_demo and ptype in (0, 1):
                time.sleep(0.03)

    def _stream_sync_file_incremental(self, sync_sock: socket.socket, remote_path: str):
        """
        Pulls remote_path over persistent ADB `sync:` and feeds EVERY incoming DATA
        packet (4KB-16KB) immediately into feed_bytes() — zero wait for full 128KB!
        """
        pbytes = remote_path.encode("utf-8")
        sync_sock.sendall(b"RECV" + struct.pack("<I", len(pbytes)) + pbytes)
        while self.running:
            hdr = _recv_exact(sync_sock, 8)
            tag = hdr[:4]
            size = struct.unpack("<I", hdr[4:8])[0]
            if tag == b"DATA":
                rem = size
                while rem > 0:
                    chunk = sync_sock.recv(min(rem, 16384))
                    if not chunk:
                        raise ConnectionError("ADB sync DATA interrompido")
                    rem -= len(chunk)
                    self.feed_bytes(chunk)
            elif tag == b"DONE":
                return
            elif tag == b"FAIL":
                emsg = _recv_exact(sync_sock, size).decode("utf-8", errors="replace")
                raise RuntimeError(f"ADB sync RECV FAIL: {emsg}")
            else:
                raise RuntimeError(f"ADB sync tag invalida: {tag!r}")

    def _stream_direct_tcp(
        self,
        host: str,
        port: int,
        connect_retries: int = 1,
        holder_sock: socket.socket = None,
    ):
        """Streams raw multiplexed .264 directly over LAN TCP from cam_tcp_stream."""
        sock = None
        last_err = None
        try:
            for attempt in range(max(1, connect_retries)):
                if not self.running or self._force_restart.is_set():
                    return
                if holder_sock is not None:
                    r, _, _ = select.select([holder_sock], [], [], 0)
                    if r:
                        msg = holder_sock.recv(512).decode("utf-8", errors="replace").strip()
                        raise RuntimeError(f"cam_tcp_stream encerrou: {msg or 'EOF'}")
                try:
                    sock = socket.create_connection((host, port), timeout=2.5)
                    break
                except OSError as exc:
                    last_err = exc
                    if attempt + 1 < connect_retries:
                        time.sleep(0.25)
            if sock is None:
                raise ConnectionError(f"Nao conectou em {host}:{port} ({last_err})")

            try:
                sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                sock.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
            except Exception:
                pass
            sock.settimeout(3.0)
            self.transport_mode = "tcp_lan"
            self.status = f"streaming (TCP LAN {host}:{port})"
            self.last_data_monotonic = time.monotonic()
            sys.stderr.write(f"[TCP] Streaming direto ativo em {host}:{port}!\n")

            while self.running and not self._force_restart.is_set():
                try:
                    chunk = sock.recv(32768)
                except socket.timeout:
                    if time.monotonic() - self.last_data_monotonic > 12.0:
                        raise TimeoutError("Watchdog TCP: 12s sem dados de video")
                    continue
                if not chunk:
                    raise ConnectionError("TCP streamer encerrou (EOF)")
                self.feed_bytes(chunk)
        finally:
            if sock:
                try:
                    sock.close()
                except Exception:
                    pass

    def _stream_adb_tcp_tunnel(
        self,
        port: int,
        connect_retries: int = 8,
        holder_sock: socket.socket = None,
    ):
        """Streams cam_tcp_stream (127.0.0.1:<port>) tunneled over ADB :5555 (bypasses LAN/VM TCP issues)."""
        sock = None
        last_err = None
        try:
            for attempt in range(max(1, connect_retries)):
                if not self.running or self._force_restart.is_set():
                    return
                if holder_sock is not None:
                    r, _, _ = select.select([holder_sock], [], [], 0)
                    if r:
                        msg = holder_sock.recv(512).decode("utf-8", errors="replace").strip()
                        raise RuntimeError(f"cam_tcp_stream encerrou: {msg or 'EOF'}")
                try:
                    sock = self.adb.open_tcp_tunnel(port, timeout=4.0)
                    break
                except Exception as exc:
                    last_err = exc
                    if attempt + 1 < connect_retries:
                        time.sleep(0.25)
            if sock is None:
                raise ConnectionError(f"Nao abriu tunel ADB tcp:{port} ({last_err})")

            sock.settimeout(3.0)
            self.transport_mode = "adb_tcp_tunnel"
            self.status = f"streaming (ADB tunnel :{port})"
            self.last_data_monotonic = time.monotonic()
            log_info(f"[TCP-TUNNEL] Streaming ativo via tunel ADB tcp:{port}!")

            while self.running and not self._force_restart.is_set():
                try:
                    chunk = sock.recv(32768)
                except socket.timeout:
                    if time.monotonic() - self.last_data_monotonic > 12.0:
                        raise TimeoutError("Watchdog ADB tunnel: 12s sem dados de video")
                    continue
                if not chunk:
                    raise ConnectionError("ADB TCP tunnel encerrou (EOF)")
                self.feed_bytes(chunk)
        finally:
            if sock:
                try:
                    sock.close()
                except Exception:
                    pass

    def _run_loop(self):
        if self.demo_file:
            self.transport_mode = "demo"
            self.status = f"demo:{os.path.basename(self.demo_file)}"
            while self.running:
                self._reset_stream_state()
                try:
                    with open(self.demo_file, "rb") as fh:
                        while self.running:
                            chunk = fh.read(16384)
                            if not chunk:
                                break
                            self.feed_bytes(chunk, pace_demo=True)
                except Exception as exc:
                    self.status = f"demo_error: {exc}"
                    time.sleep(2)
            return

        tcp_consecutive_fails = 0

        while self.running:
            self._force_restart.clear()

            # 1) Direct LAN TCP fast-path (if host override or cam_tcp_stream binary enabled)
            if self.tcp_port > 0 and (self.tcp_host_override or (self.tcp_bin and os.path.isfile(self.tcp_bin))):
                if self.tcp_host_override:
                    self._reset_stream_state()
                    try:
                        self._stream_direct_tcp(self.tcp_host_override, self.tcp_port, connect_retries=2)
                    except Exception as exc:
                        self.status = f"reconnecting TCP ({exc})"
                        self._force_restart.wait(timeout=1.5)
                    continue

                if tcp_consecutive_fails < 3:
                    if not self.adb.ensure_connected():
                        wait_s = self.adb.backoff_seconds()
                        self.status = f"waiting_adb ({wait_s:.0f}s): {self.adb.last_error}"
                        self._force_restart.wait(timeout=wait_s)
                        continue
                    holder_sock = None
                    try:
                        self.status = f"iniciando cam_tcp_stream (:{self.tcp_port})..."
                        cam_ip = self.adb.ensure_tcp_binary(self.tcp_bin)
                        local_ip = get_local_ip_for(cam_ip, 5555)
                        self.camera_allow_ip = local_ip or "*"
                        allow_arg = f" {local_ip}" if local_ip else ""
                        log_info(
                            f"[TCP] Iniciando /tmp/cam_tcp_stream porta {self.tcp_port} ({cam_ip}, allow={self.camera_allow_ip})..."
                        )
                        holder_sock = self.adb.open_interactive_shell(
                            f"killall cam_tcp_stream 2>/dev/null; exec /tmp/cam_tcp_stream {self.tcp_port}{allow_arg} 2>&1",
                            timeout=8.0,
                        )
                        time.sleep(0.2)
                        self._reset_stream_state()
                        self._stream_direct_tcp(cam_ip, self.tcp_port, connect_retries=10, holder_sock=holder_sock)
                        tcp_consecutive_fails = 0
                        if self.running:
                            self._force_restart.wait(timeout=0.5)
                        continue
                    except Exception as exc:
                        tcp_consecutive_fails += 1
                        cam_log = ""
                        try:
                            cam_log = self.adb.shell("tail -n 6 /tmp/cam_tcp.log 2>/dev/null", timeout=3.0, retry=False).strip()
                        except Exception:
                            pass
                        log_info(f"[TCP] Falha ({tcp_consecutive_fails}/3): {exc}")
                        if cam_log:
                            log_info(f"[TCP] Log da camera (/tmp/cam_tcp.log):\n{cam_log}")
                        self.status = f"tcp_retry ({exc})"
                        if tcp_consecutive_fails < 3:
                            self._force_restart.wait(timeout=1.5)
                            continue
                        log_info("[TCP] Alternando para fallback ADB (tunel tcp:9000 -> sync)...")
                    finally:
                        if holder_sock:
                            try:
                                holder_sock.close()
                            except Exception:
                                pass

            # 1b) ADB TCP tunnel fast-fallback (only when tcp_port > 0 failed on LAN)
            if self.tcp_port > 0 and self.tcp_bin and os.path.isfile(self.tcp_bin) and not self.tcp_host_override:
                if self.adb.ensure_connected():
                    tunnel_port = self.tcp_port
                    holder_sock = None
                    try:
                        self.status = f"iniciando tunel ADB (:{tunnel_port})..."
                        self.adb.ensure_tcp_binary(self.tcp_bin)
                        self.camera_allow_ip = "127.0.0.1 (ADB)"
                        log_info(f"[TCP-TUNNEL] Iniciando /tmp/cam_tcp_stream {tunnel_port} 127.0.0.1 via tunel ADB...")
                        holder_sock = self.adb.open_interactive_shell(
                            f"killall cam_tcp_stream 2>/dev/null; exec /tmp/cam_tcp_stream {tunnel_port} 127.0.0.1 2>&1",
                            timeout=8.0,
                        )
                        time.sleep(0.25)
                        self._reset_stream_state()
                        self._stream_adb_tcp_tunnel(tunnel_port, connect_retries=8, holder_sock=holder_sock)
                        if self.running:
                            self._force_restart.wait(timeout=0.5)
                        continue
                    except Exception as exc:
                        cam_log = ""
                        try:
                            cam_log = self.adb.shell("tail -n 6 /tmp/cam_tcp.log 2>/dev/null", timeout=3.0, retry=False).strip()
                        except Exception:
                            pass
                        log_info(f"[TCP-TUNNEL] Falha ({exc}), usando fallback ADB raw sync...")
                        if cam_log:
                            log_info(f"[TCP-TUNNEL] Log da camera (/tmp/cam_tcp.log):\n{cam_log}")
                    finally:
                        if holder_sock:
                            try:
                                holder_sock.close()
                            except Exception:
                                pass

            # 2) Fallback: incremental ADB raw sync
            if not self.adb.ensure_connected():
                wait_s = self.adb.backoff_seconds()
                self.status = f"waiting_adb ({wait_s:.0f}s): {self.adb.last_error}"
                self._force_restart.wait(timeout=wait_s)
                continue

            self._reset_stream_state()
            sync_sock = None
            shell_sock = None
            fallback_start = time.monotonic()
            try:
                sync_sock = self.adb.open_sync(timeout=10.0)
                shell_sock = self.adb.open_interactive_shell(CAMERA_CHUNK_SCRIPT, timeout=10.0)
                shell_sock.settimeout(4.0)
                shell_file = shell_sock.makefile("rb", buffering=0)
                self.transport_mode = "adb_sync"
                self.status = "streaming (ADB raw sync)"
                self.last_data_monotonic = time.monotonic()

                while self.running and not self._force_restart.is_set():
                    if self.tcp_port > 0 and self.tcp_bin and os.path.isfile(self.tcp_bin):
                        if time.monotonic() - fallback_start > 60.0:
                            log_info("[TCP] Tentando retornar do fallback ADB para TCP LAN...")
                            tcp_consecutive_fails = 0
                            break
                    try:
                        line = shell_file.readline()
                    except socket.timeout:
                        if time.monotonic() - self.last_data_monotonic > 12.0:
                            raise TimeoutError("Watchdog: 12s sem dados de video")
                        continue
                    if not line:
                        raise ConnectionError("shell chunker encerrou (EOF)")
                    text = line.decode("utf-8", errors="replace").strip()
                    if text.startswith("CHUNK "):
                        self._stream_sync_file_incremental(sync_sock, "/tmp/.cam_chunk")
                        shell_sock.sendall(b"ok\n")
            except Exception as exc:
                self.status = f"reconnecting ({exc})"
                self.adb.connected = False
                self.adb.state = "reconnecting"
                tcp_consecutive_fails = 0
            finally:
                for s in (shell_sock, sync_sock):
                    if s:
                        try:
                            s.close()
                        except Exception:
                            pass
            if self.running:
                wait_s = 1.0 if self._force_restart.is_set() else self.adb.backoff_seconds()
                self._force_restart.wait(timeout=wait_s)

    def summary(self) -> dict:
        return {
            "status": self.status,
            "transport": self.transport_mode,
            "tcp_port": self.tcp_port,
            "camera_allow_ip": self.camera_allow_ip,
            "bytes_in": self.bytes_in,
            "resyncs": self.resyncs,
            "channels": {
                "cam0": self.channels[0].stats(),
                "cam1": self.channels[1].stats(),
                "cam2": self.channels[2].stats(),
                "audio": self.audio.stats(),
            },
        }


class SensorPoller:
    """Dedicated background thread polling camera sensors via direct ADB TCP socket."""

    def __init__(self, adb: ADBClient, demuxer: StreamDemuxer, interval: float = 5.0, on_update=None):
        self.adb = adb
        self.demuxer = demuxer
        self.interval = interval
        self.on_update = on_update
        self.lock = threading.Lock()
        self.last_data = {"connected": False, "error": "Inicializando..."}
        self.running = False
        self._wake = threading.Event()
        self._thread = None

    def start(self):
        self.running = True
        self._thread = threading.Thread(target=self._loop, name="sensor-poller", daemon=True)
        self._thread.start()

    def stop(self):
        self.running = False
        self._wake.set()

    def trigger_refresh(self):
        self._wake.set()

    def get_cached(self) -> dict:
        with self.lock:
            out = dict(self.last_data)
        out["adb"] = self.adb.status_dict()
        out["streams"] = self.demuxer.summary()
        return out

    def _poll_once(self):
        if self.demuxer.demo_file:
            with self.lock:
                self.last_data = {
                    "connected": False,
                    "mode": "demo",
                    "error": "Modo demo offline (usando sample.264)",
                    "timestamp": int(time.time()),
                }
            return

        try:
            raw = self.adb.shell(CAMERA_SENSORS_SCRIPT, timeout=6.0)
            parsed = self._parse(raw)
            parsed["connected"] = True
            parsed["error"] = ""
            # Learn camera wlan0 IP if target wasn't explicitly set yet
            ips = parsed.get("network", {}).get("ips", [])
            if ips and not self.adb.target:
                self.adb.set_target(ips[0])
        except Exception as exc:
            parsed = {"connected": False, "error": str(exc)}
        parsed["timestamp"] = int(time.time())
        with self.lock:
            self.last_data = parsed
        if self.on_update:
            try:
                self.on_update(self.get_cached())
            except Exception:
                pass

    def _loop(self):
        while self.running:
            self._wake.clear()
            self._poll_once()
            self._wake.wait(timeout=self.interval)

    @staticmethod
    def _parse(raw: str) -> dict:
        sections = {}
        cur = None
        for line in raw.splitlines():
            m = re.match(r"^===([A-Z0-9_]+)===$", line.strip())
            if m:
                cur = m.group(1)
                sections[cur] = []
            elif cur is not None:
                sections[cur].append(line)

        ldr_val = None
        ldr_lines = [l.strip() for l in sections.get("LDR", []) if l.strip()]
        if ldr_lines and ldr_lines[0].isdigit():
            ldr_val = int(ldr_lines[0])
        ldr_state = "desconhecido"
        if ldr_val is not None:
            if ldr_val < 900:
                ldr_state = "<900"
            elif ldr_val > 1600:
                ldr_state = ">1600"
            else:
                ldr_state = "900-1600"

        pwm = {}
        for l in sections.get("PWM9", []):
            if "=" in l:
                k, v = l.split("=", 1)
                pwm[k.strip()] = v.strip()
        period = int(pwm.get("period", PWM_PERIOD_DEFAULT) or PWM_PERIOD_DEFAULT)
        duty = int(pwm.get("duty_cycle", 0) or 0)
        led_percent = round((duty * 100.0) / max(1, period), 1)
        pwm_info = {
            "period": period,
            "duty_cycle": duty,
            "enable": pwm.get("enable") == "1",
            "polarity": pwm.get("polarity", ""),
            "percent": led_percent,
        }

        gpios = {}
        for l in sections.get("GPIO", []):
            if "=" in l and ":" in l:
                pin, rest = l.split("=", 1)
                direction, val = rest.split(":", 1)
                gpios[pin.strip()] = {
                    "direction": direction.strip(),
                    "value": int(val.strip()) if val.strip().isdigit() else val.strip(),
                }

        thermal = {}
        for l in sections.get("THERMAL", []):
            if "=" in l:
                k, v = l.split("=", 1)
                name = os.path.basename(os.path.dirname(k.strip()))
                try:
                    iv = int(v.strip())
                    thermal[name] = round(iv / 1000.0, 1) if iv > 200 else iv
                except ValueError:
                    pass

        mem = {}
        for l in sections.get("MEM", []):
            m = re.match(r"^(\w+):\s+(\d+)\s+kB", l.strip())
            if m:
                mem[m.group(1)] = int(m.group(2))
        if "MemTotal" in mem and "MemAvailable" in mem:
            mem["UsedPercent"] = round(
                (1.0 - (mem["MemAvailable"] / max(1, mem["MemTotal"]))) * 100.0, 1
            )

        load_parts = " ".join(sections.get("LOAD", [])).strip().split()
        uptime_s = None
        up_str = " ".join(sections.get("UPTIME", [])).strip()
        if up_str:
            try:
                uptime_s = int(float(up_str.split()[0]))
            except ValueError:
                pass

        wifi = {}
        for l in sections.get("WIFI", []):
            if ":" in l and not l.strip().startswith("Inter-") and not l.strip().startswith("face"):
                iface, vals = l.split(":", 1)
                parts = vals.split()
                if len(parts) >= 4:
                    wifi = {
                        "interface": iface.strip(),
                        "link_quality": parts[1].rstrip("."),
                        "signal_dbm": parts[2].rstrip("."),
                        "noise_dbm": parts[3].rstrip("."),
                    }

        net_ips = []
        net_mac = ""
        for l in sections.get("NET", []):
            m_ip = re.search(r"inet addr:([0-9.]+)", l)
            if m_ip:
                net_ips.append(m_ip.group(1))
            m_mac = re.search(r"HWaddr\s+([0-9A-Fa-f:]+)", l)
            if m_mac and not net_mac:
                net_mac = m_mac.group(1)

        storage = {}
        for l in sections.get("DF", []):
            parts = l.split()
            if len(parts) >= 6 and parts[1].isdigit():
                mnt = parts[5]
                storage[mnt] = {
                    "total_mb": round(int(parts[1]) / 1024.0, 1),
                    "used_mb": round(int(parts[2]) / 1024.0, 1),
                    "avail_mb": round(int(parts[3]) / 1024.0, 1),
                    "use_pct": parts[4],
                }

        procs = {}
        for l in sections.get("PROCS", []):
            if "=" in l:
                k, v = l.split("=", 1)
                procs[k.strip()] = v.strip()

        last_rec = {}
        for l in sections.get("LAST264", []):
            if "|" in l:
                f, sz = l.split("|", 1)
                last_rec = {
                    "file": f.strip(),
                    "size_mb": round(int(sz.strip()) / (1024 * 1024), 2) if sz.strip().isdigit() else 0,
                }

        cfg = {}
        for l in sections.get("CFG", []):
            parts = l.strip().split(None, 1)
            if len(parts) == 2:
                cfg[parts[0]] = parts[1].strip()

        motion_lines = [l.strip() for l in sections.get("MOTION", []) if l.strip()]
        now_lines = [l.strip() for l in sections.get("NOW", []) if l.strip()]
        motion_info = {"detected": False, "last_event": "", "age_s": None, "alarm_type": None}
        if motion_lines:
            ml = motion_lines[-1]
            motion_info["last_event"] = ml[-120:]
            m_type = re.search(r"alarm_type[=\[](\d+)", ml)
            if m_type:
                motion_info["alarm_type"] = int(m_type.group(1))
            m_ts = re.search(r"(\d{4}-\d{2}-\d{2}\s+\d{2}:\d{2}:\d{2})", ml)
            if m_ts and now_lines:
                try:
                    ev_dt = datetime.strptime(m_ts.group(1), "%Y-%m-%d %H:%M:%S")
                    now_dt = datetime.strptime(now_lines[0], "%Y-%m-%d %H:%M:%S")
                    age = int((now_dt - ev_dt).total_seconds())
                    motion_info["age_s"] = max(0, age)
                    motion_info["detected"] = (0 <= age <= 20)
                except Exception:
                    pass

        ptz_dev = "".join(sections.get("PTZ_DEV", [])).strip() or "none"

        return {
            "ldr": {"raw": ldr_val, "state": ldr_state, "day2night": 900, "night2day": 1600},
            "pwm9_white_led": pwm_info,
            "ir_led": gpios.get("234", {}).get("value") == 1,
            "ircut": {
                "gpio130": gpios.get("130", {}).get("value"),
                "gpio138": gpios.get("138", {}).get("value"),
            },
            "gpios": gpios,
            "thermal_c": thermal,
            "memory_kb": mem,
            "cpu_load": load_parts[:3] if load_parts else [],
            "uptime_s": uptime_s,
            "wifi": wifi,
            "network": {"ips": net_ips, "mac": net_mac},
            "storage": storage,
            "processes": procs,
            "recording": last_rec,
            "cfg": cfg,
            "motion": motion_info,
            "ptz_helper": f"SPI nativo ({ptz_dev})" if ptz_dev != "none" else "none",
        }


class ControlService:
    """Shared control layer for both HTTP REST and Home Assistant MQTT commands."""

    def __init__(self, adb: ADBClient, demuxer: StreamDemuxer, sensors: SensorPoller, cfg: dict):
        self.adb = adb
        self.demuxer = demuxer
        self.sensors = sensors
        self.cfg = cfg
        self._ptz_lock = threading.Lock()
        self._last_ptz_ts = 0.0
        self._ptz_stop_timer = None

    def _cancel_ptz_timer(self):
        t = self._ptz_stop_timer
        self._ptz_stop_timer = None
        if t:
            try:
                t.cancel()
            except Exception:
                pass

    def _safety_stop_ptz(self):
        try:
            self.move_ptz("stop")
            log_info("[PTZ] Auto-stop de seguranca acionado (5s hold max)")
        except Exception:
            pass

    def set_led(self, percent: float) -> dict:
        pct = max(0.0, min(100.0, float(percent)))
        duty = int(round((pct / 100.0) * PWM_PERIOD_DEFAULT))
        self.adb.shell(f"echo 1 > {PWM_BASE}/enable; echo {duty} > {PWM_BASE}/duty_cycle")
        self.sensors.trigger_refresh()
        return {"ok": True, "percent": pct, "duty_cycle": duty}

    def set_ir(self, on: bool) -> dict:
        val = 1 if on else 0
        self.adb.shell(f"echo {val} > /sys/class/gpio/gpio234/value")
        self.sensors.trigger_refresh()
        return {"ok": True, "ir_led": bool(val), "gpio234": val}

    def set_ircut(self, day: bool = True, g130=None, g138=None) -> dict:
        if g130 is not None or g138 is not None:
            v130 = 1 if str(g130 or 0) in ("1", "true", "True") else 0
            v138 = 1 if str(g138 or 0) in ("1", "true", "True") else 0
        else:
            v130, v138 = (1, 0) if day else (0, 1)
        self.adb.shell(
            f"echo {v130} > /sys/class/gpio/gpio130/value; "
            f"echo {v138} > /sys/class/gpio/gpio138/value"
        )
        self.sensors.trigger_refresh()
        return {"ok": True, "gpio130": v130, "gpio138": v138}

    def move_ptz(
        self,
        direction: str,
        steps: int = 200,
        speed: int = 4,
        swap_axes: bool = False,
        mode: str = "manual",
        hold: bool = False,
    ) -> dict:
        direction = str(direction or "stop").lower()
        if direction not in ("left", "right", "up", "down", "stop"):
            raise ValueError("Direcao invalida (left|right|up|down|stop)")
        steps = max(10, min(4000, int(steps)))
        speed = max(1, min(10, int(speed)))
        mode = str(mode or "manual").lower()

        min_iv = max(0, int(self.cfg.get("security", {}).get("ptz_min_interval_ms", 250))) / 1000.0
        with self._ptz_lock:
            now = time.monotonic()
            if direction != "stop" and not hold and (now - self._last_ptz_ts) < min_iv:
                return {"ok": True, "throttled": True, "dir": direction}
            self._cancel_ptz_timer()
            self._last_ptz_ts = now
            spi_cmd = build_ptz_spi_command(
                direction, steps=steps, speed=speed, swap_axes=swap_axes, mode=mode, hold=hold
            )
            out = self.adb.shell(spi_cmd, timeout=10.0).strip()
            if hold and direction != "stop":
                # Safety watchdog: guarantees motor stops after 5s even if browser disconnects
                self._ptz_stop_timer = threading.Timer(5.0, self._safety_stop_ptz)
                self._ptz_stop_timer.daemon = True
                self._ptz_stop_timer.start()
        return {
            "ok": True,
            "mode": mode,
            "dir": direction,
            "hold": hold,
            "steps": steps,
            "speed": speed,
            "swap_axes": swap_axes,
            "shell_out": out,
        }

    def handle_mqtt_command(self, kind: str, params: dict):
        if self.demuxer.demo_file:
            return
        if kind == "led":
            self.set_led(params.get("percent", 0))
        elif kind == "ir":
            self.set_ir(bool(params.get("on", False)))
        elif kind == "ircut":
            self.set_ircut(day=bool(params.get("day", True)))
        elif kind == "ptz":
            self.move_ptz(
                params.get("dir", "stop"),
                steps=params.get("steps", 200),
                speed=params.get("speed", 4),
            )
        elif kind == "system":
            act = params.get("action", "")
            if act == "restart_app":
                self.adb.shell("start-stop-daemon -S -b -x /bin/sh -- /usr/bin/restart_app.sh", timeout=5.0)
                self.demuxer.request_reconnect()
            elif act == "reconnect_adb":
                self.adb.ensure_connected(force_reconnect=True)
                self.demuxer.request_reconnect()
                self.sensors.trigger_refresh()


class ThreadingHTTPServer(socketserver.ThreadingMixIn, HTTPServer):
    daemon_threads = True
    allow_reuse_address = True


def _is_ip_in_allowlist(client_ip: str, allow_ips: list) -> bool:
    if not allow_ips:
        return True
    try:
        addr = ipaddress.ip_address(client_ip)
        if addr.is_loopback:
            return True
        for rule in allow_ips:
            rule = str(rule).strip()
            if not rule:
                continue
            try:
                if "/" in rule:
                    if addr in ipaddress.ip_network(rule, strict=False):
                        return True
                elif addr == ipaddress.ip_address(rule):
                    return True
            except ValueError:
                continue
        return False
    except ValueError:
        return False


def make_handler(
    adb: ADBClient,
    demuxer: StreamDemuxer,
    sensors: SensorPoller,
    controls: ControlService,
    mqtt_holder: dict,
    cfg: dict,
    cfg_path: str,
    ffmpeg_path: str,
    base_dir: str,
    http_port: int,
):
    index_path = os.path.join(base_dir, "index.html")
    cfg_lock = threading.Lock()

    class BridgeHandler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def setup(self):
            super().setup()
            try:
                self.connection.settimeout(15.0)
                self.connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            except Exception:
                pass

        def _client_ip(self) -> str:
            return self.client_address[0] if self.client_address else ""

        def _is_localhost(self) -> bool:
            ip = self._client_ip()
            # Trust Home Assistant Supervisor Ingress proxy (172.30.32.2) when X-Ingress-Path is present
            if ip == "172.30.32.2" and self.headers.get("X-Ingress-Path"):
                return True
            try:
                return ipaddress.ip_address(ip).is_loopback
            except ValueError:
                return ip in ("127.0.0.1", "::1")

        def _extract_token(self, query_str: str) -> str:
            auth = self.headers.get("Authorization", "")
            if auth.lower().startswith("bearer "):
                return auth[7:].strip()
            xkey = self.headers.get("X-API-Key", "").strip()
            if xkey:
                return xkey
            qs = parse_qs(query_str)
            toks = qs.get("token")
            return toks[0].strip() if toks else ""

        def _check_access(self, query_str: str = "") -> bool:
            sec = cfg.get("security", {})
            allow_ips = sec.get("allow_ips") or []
            if not _is_ip_in_allowlist(self._client_ip(), allow_ips):
                self._send_json({"ok": False, "error": "IP nao autorizado (allow_ips)"}, 403)
                return False

            if self._is_localhost():
                return True

            if sec.get("require_token_remote", True):
                expected = str(sec.get("api_token") or "")
                provided = self._extract_token(query_str)
                if expected and not hmac.compare_digest(provided, expected):
                    self._send_json(
                        {"ok": False, "error": "Token de API obrigatorio para acesso remoto (Bearer, X-API-Key ou ?token=)"},
                        401,
                    )
                    return False
            return True

        def log_message(self, fmt, *args):
            if args and isinstance(args[0], str) and ("/api/sensors" in args[0] or "/health" in args[0]):
                return
            log_info("[%s] %s %s" % (self.log_date_time_string(), self._client_ip(), fmt % args))

        def _send_json(self, obj: dict, code: int = 200):
            body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
            try:
                self.send_response(code)
                self.send_header("Content-Type", "application/json; charset=utf-8")
                self.send_header("Content-Length", str(len(body)))
                origin = self.headers.get("Origin", "")
                if origin:
                    self.send_header("Access-Control-Allow-Origin", origin)
                    self.send_header("Vary", "Origin")
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(body)
                self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError, OSError):
                pass

        def _read_params(self, query_str: str) -> dict:
            params = {k: v[0] for k, v in parse_qs(query_str).items()}
            length = int(self.headers.get("Content-Length", "0") or "0")
            if length > 0:
                raw = self.rfile.read(min(length, 16384))
                try:
                    body = json.loads(raw.decode("utf-8"))
                    if isinstance(body, dict):
                        params.update(body)
                except Exception:
                    pass
            return params

        def do_OPTIONS(self):
            self.send_response(204)
            origin = self.headers.get("Origin", "*")
            self.send_header("Access-Control-Allow-Origin", origin)
            self.send_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
            self.send_header("Access-Control-Allow-Headers", "Content-Type, Authorization, X-API-Key")
            self.end_headers()

        def do_GET(self):
            parsed = urlparse(self.path)
            path = parsed.path

            if path == "/favicon.ico":
                self.send_response(204)
                self.end_headers()
                return

            if path == "/health":
                self._send_json({
                    "ok": adb.connected or bool(demuxer.demo_file),
                    "transport": demuxer.transport_mode,
                    "stream": demuxer.status,
                })
                return

            if path in ("/", "/index.html"):
                sec = cfg.get("security", {})
                if not _is_ip_in_allowlist(self._client_ip(), sec.get("allow_ips") or []):
                    self._send_json({"ok": False, "error": "IP nao autorizado"}, 403)
                    return
                if not os.path.isfile(index_path):
                    self._send_json({"error": "index.html not found"}, 404)
                    return
                with open(index_path, "rb") as fh:
                    html = fh.read()
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(html)))
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(html)
                return

            if not self._check_access(parsed.query):
                return

            if path == "/api/sensors":
                qs = parse_qs(parsed.query)
                if qs.get("force", ["0"])[0] == "1":
                    sensors.trigger_refresh()
                data = sensors.get_cached()
                data["ffmpeg_available"] = bool(ffmpeg_path)
                data["device_name"] = cfg.get("mqtt", {}).get("device_name", "")
                mqtt_cli = mqtt_holder.get("client")
                data["mqtt"] = mqtt_cli.status_dict() if mqtt_cli else {"enabled": False, "connected": False}
                self._send_json(data)
                return

            if path == "/api/streams":
                self._send_json(demuxer.summary())
                return

            if path == "/api/ha_info":
                cam_ip = adb.get_camera_ip() or "8.8.8.8"
                lan_ip = get_local_ip_for(cam_ip, 5555) or "127.0.0.1"
                sec = cfg.get("security", {})
                tok = sec.get("api_token", "") if sec.get("require_token_remote", True) else ""
                qtok = f"?token={tok}" if tok else ""
                mqtt_cli = mqtt_holder.get("client")
                mqtt_cfg = cfg.get("mqtt", {})
                self._send_json({
                    "ok": True,
                    "is_localhost": self._is_localhost(),
                    "host_lan_ip": lan_ip,
                    "http_port": http_port,
                    "camera_allow_ip": demuxer.camera_allow_ip or lan_ip,
                    "security": {
                        "require_token_remote": bool(sec.get("require_token_remote", True)),
                        "api_token": tok if self._is_localhost() else "***",
                        "allow_ips": sec.get("allow_ips", []),
                        "allow_remote_gpio": bool(sec.get("allow_remote_gpio", False)),
                    },
                    "mqtt": {
                        "config": {
                            "enabled": bool(mqtt_cfg.get("enabled", False)),
                            "host": mqtt_cfg.get("host", ""),
                            "port": mqtt_cfg.get("port", 1883),
                            "username": mqtt_cfg.get("username", ""),
                            "has_password": bool(mqtt_cfg.get("password")),
                            "base_topic": mqtt_cfg.get("base_topic", "ipc365_cam"),
                            "device_name": mqtt_cfg.get("device_name", "Câmera 3 Lentes IPC365"),
                        },
                        "status": mqtt_cli.status_dict() if mqtt_cli else {"enabled": False, "connected": False},
                    },
                    "urls": {
                        "cam0_ts": f"http://{lan_ip}:{http_port}/stream/cam0.ts{qtok}",
                        "cam1_ts": f"http://{lan_ip}:{http_port}/stream/cam1.ts{qtok}",
                        "cam2_ts": f"http://{lan_ip}:{http_port}/stream/cam2.ts{qtok}",
                        "cam0_h264": f"http://{lan_ip}:{http_port}/stream/cam0.h264{qtok}",
                        "cam1_h264": f"http://{lan_ip}:{http_port}/stream/cam1.h264{qtok}",
                        "cam2_h264": f"http://{lan_ip}:{http_port}/stream/cam2.h264{qtok}",
                        "audio_alaw": f"http://{lan_ip}:{http_port}/stream/audio.alaw{qtok}",
                        "rtsp_cam0": f"rtsp://{lan_ip}:8554/cam0",
                        "rtsp_cam1": f"rtsp://{lan_ip}:8554/cam1",
                        "rtsp_cam2": f"rtsp://{lan_ip}:8554/cam2",
                    },
                })
                return

            m_h264 = re.match(r"^/stream/cam([012])\.h264$", path)
            if m_h264:
                self._serve_raw_stream(demuxer.channels[int(m_h264.group(1))], "video/h264")
                return

            m_ts = re.match(r"^/stream/cam([012])\.ts$", path)
            if m_ts:
                self._serve_mpegts_stream(demuxer.channels[int(m_ts.group(1))])
                return

            if path == "/stream/audio.alaw":
                self._serve_raw_stream(demuxer.audio, "audio/PCMA")
                return

            m_snap = re.match(r"^/snapshot/cam([012])\.jpg$", path)
            if m_snap:
                self._serve_snapshot(demuxer.channels[int(m_snap.group(1))])
                return

            m_mjpg = re.match(r"^/mjpeg/cam([012])$", path)
            if m_mjpg:
                self._serve_mjpeg(demuxer.channels[int(m_mjpg.group(1))])
                return

            if path.startswith("/api/"):
                self._handle_control(path, self._read_params(parsed.query))
                return

            self._send_json({"error": f"Unknown endpoint: {path}"}, 404)

        def do_POST(self):
            parsed = urlparse(self.path)
            if not self._check_access(parsed.query):
                return
            self._handle_control(parsed.path, self._read_params(parsed.query))

        def _serve_raw_stream(self, hub: ChannelHub, content_type: str):
            self.connection.settimeout(None)
            self.send_response(200)
            self.send_header("Content-Type", content_type)
            self.send_header("Cache-Control", "no-store")
            self.send_header("Connection", "close")
            self.end_headers()
            q = hub.subscribe()
            try:
                while demuxer.running:
                    try:
                        chunk = q.get(timeout=5.0)
                    except queue.Empty:
                        continue
                    self.wfile.write(chunk)
                    self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError, OSError):
                pass
            finally:
                hub.unsubscribe(q)

        def _serve_mpegts_stream(self, hub: ChannelHub):
            """Live MPEG-TS stream: uses FFmpeg -c:v copy when available (100% PyAV/HA/go2rtc compatible), with pure-Python fallback."""
            qs = parse_qs(urlparse(self.path).query)
            force_py = qs.get("mux", [""])[0].lower() == "py"
            if ffmpeg_path and not force_py:
                self._serve_mpegts_ffmpeg(hub)
                return

            self.connection.settimeout(None)
            self.send_response(200)
            self.send_header("Content-Type", "video/mp2t")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Connection", "close")
            self.end_headers()
            st = hub.stats()
            fps_hint = st.get("fps") or 15.0
            mux = MpegTsMuxer(fps_hint=fps_hint)
            q = hub.subscribe()
            sent_kf = False
            try:
                while demuxer.running:
                    try:
                        chunk = q.get(timeout=2.0)
                    except queue.Empty:
                        continue
                    is_kf = b"\x00\x00\x00\x01\x67" in chunk[:64]
                    if not sent_kf and not is_kf:
                        continue
                    sent_kf = True
                    ts_bytes = mux.mux_frame(chunk, is_keyframe=is_kf)
                    if ts_bytes:
                        self.wfile.write(ts_bytes)
                        self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError, OSError):
                pass
            finally:
                hub.unsubscribe(q)

        def _serve_mpegts_ffmpeg(self, hub: ChannelHub):
            """Zero-transcode (-c:v copy) FFmpeg MPEG-TS muxer for rock-solid Home Assistant stream/go2rtc playback."""
            self.connection.settimeout(None)
            self.send_response(200)
            self.send_header("Content-Type", "video/mp2t")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Connection", "close")
            self.end_headers()

            st = hub.stats()
            fps_val = max(5, min(25, int(round(float(st.get("fps") or 15.0)))))
            proc = subprocess.Popen(
                [
                    ffmpeg_path, "-hide_banner", "-loglevel", "error",
                    "-probesize", "65536",
                    "-analyzeduration", "500000",
                    "-fflags", "+genpts+nobuffer+discardcorrupt",
                    "-flags", "low_delay",
                    "-r", str(fps_val),
                    "-f", "h264", "-i", "pipe:0",
                    "-c:v", "copy",
                    "-f", "mpegts",
                    "-mpegts_flags", "+resend_headers",
                    "-flush_packets", "1",
                    "pipe:1",
                ],
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                bufsize=0,
            )
            q = hub.subscribe()
            stop_ev = threading.Event()

            def log_stderr():
                try:
                    for raw in iter(proc.stderr.readline, b""):
                        msg = raw.decode("utf-8", errors="replace").strip()
                        if msg:
                            log_info(f"[MPEGTS-FFMPEG {hub.name}] {msg}")
                except Exception:
                    pass

            def feeder():
                sent_kf = False
                try:
                    while not stop_ev.is_set() and demuxer.running:
                        try:
                            pkt = q.get(timeout=2.0)
                        except queue.Empty:
                            continue
                        is_kf = b"\x00\x00\x00\x01\x67" in pkt[:64]
                        if not sent_kf and not is_kf:
                            continue
                        sent_kf = True
                        proc.stdin.write(pkt)
                        proc.stdin.flush()
                except Exception:
                    pass
                finally:
                    try:
                        proc.stdin.close()
                    except Exception:
                        pass

            t_err = threading.Thread(target=log_stderr, daemon=True)
            t_feed = threading.Thread(target=feeder, daemon=True)
            t_err.start()
            t_feed.start()
            try:
                while not stop_ev.is_set() and demuxer.running:
                    data = proc.stdout.read(4096)
                    if not data:
                        break
                    self.wfile.write(data)
                    self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError, OSError):
                pass
            finally:
                stop_ev.set()
                hub.unsubscribe(q)
                try:
                    proc.kill()
                    proc.wait(timeout=2.0)
                except Exception:
                    pass
                t_feed.join(timeout=1.0)
                t_err.join(timeout=0.5)

        def _serve_snapshot(self, hub: ChannelHub):
            if not ffmpeg_path:
                self._send_json({"error": "ffmpeg nao encontrado no host"}, 503)
                return
            kf = hub.last_keyframe
            if not kf:
                self._send_json({"error": "Aguardando primeiro keyframe..."}, 503)
                return
            try:
                proc = subprocess.run(
                    [
                        ffmpeg_path, "-hide_banner", "-loglevel", "error",
                        "-f", "h264", "-i", "pipe:0",
                        "-frames:v", "1", "-q:v", "5",
                        "-f", "image2pipe", "-vcodec", "mjpeg", "pipe:1",
                    ],
                    input=kf, capture_output=True, timeout=5,
                )
                if proc.returncode != 0 or not proc.stdout:
                    self._send_json({"error": "Falha ao decodificar keyframe"}, 500)
                    return
                self.send_response(200)
                self.send_header("Content-Type", "image/jpeg")
                self.send_header("Content-Length", str(len(proc.stdout)))
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(proc.stdout)
            except Exception as exc:
                self._send_json({"error": str(exc)}, 500)

        def _serve_mjpeg(self, hub: ChannelHub):
            if not ffmpeg_path:
                self._send_json({"error": "ffmpeg nao encontrado no host"}, 503)
                return
            self.connection.settimeout(None)
            boundary = b"frame"
            self.send_response(200)
            self.send_header("Content-Type", "multipart/x-mixed-replace; boundary=frame")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Connection", "close")
            self.end_headers()

            proc = subprocess.Popen(
                [
                    ffmpeg_path, "-hide_banner", "-loglevel", "error",
                    "-probesize", "65536", "-analyzeduration", "500000",
                    "-fflags", "nobuffer", "-flags", "low_delay",
                    "-f", "h264", "-i", "pipe:0",
                    "-vf", "scale=960:-2", "-r", "10", "-q:v", "7",
                    "-f", "mjpeg", "pipe:1",
                ],
                stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, bufsize=0,
            )
            q = hub.subscribe()
            stop_ev = threading.Event()

            def feeder():
                sent_kf = False
                try:
                    while not stop_ev.is_set() and demuxer.running:
                        try:
                            pkt = q.get(timeout=2.0)
                        except queue.Empty:
                            continue
                        is_kf = b"\x00\x00\x00\x01\x67" in pkt[:64]
                        if not sent_kf and not is_kf:
                            continue
                        sent_kf = True
                        proc.stdin.write(pkt)
                        proc.stdin.flush()
                except Exception:
                    pass
                finally:
                    try:
                        proc.stdin.close()
                    except Exception:
                        pass

            threading.Thread(target=feeder, daemon=True).start()
            buf = bytearray()
            try:
                while not stop_ev.is_set() and demuxer.running:
                    chunk = proc.stdout.read(8192)
                    if not chunk:
                        break
                    buf.extend(chunk)
                    while True:
                        soi = buf.find(b"\xff\xd8")
                        if soi == -1:
                            buf.clear()
                            break
                        if soi > 0:
                            del buf[:soi]
                        eoi = buf.find(b"\xff\xd9", 2)
                        if eoi == -1:
                            break
                        jpg = bytes(buf[: eoi + 2])
                        del buf[: eoi + 2]
                        header = (
                            b"--" + boundary + b"\r\n"
                            b"Content-Type: image/jpeg\r\n"
                            b"Content-Length: " + str(len(jpg)).encode() + b"\r\n\r\n"
                        )
                        self.wfile.write(header + jpg + b"\r\n")
                        self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError, OSError):
                pass
            finally:
                stop_ev.set()
                hub.unsubscribe(q)
                try:
                    proc.kill()
                    proc.wait(timeout=2.0)
                except Exception:
                    pass

        def _handle_control(self, path: str, params: dict):
            # Config endpoints work even in demo mode (localhost only)
            if path == "/api/config/mqtt":
                if not self._is_localhost():
                    self._send_json({"ok": False, "error": "Alteracao de MQTT permitida apenas via localhost"}, 403)
                    return
                with cfg_lock:
                    m = cfg.setdefault("mqtt", {})
                    if "enabled" in params:
                        m["enabled"] = str(params["enabled"]).lower() in ("1", "true", "on", "yes")
                    if "host" in params:
                        m["host"] = str(params["host"]).strip()
                    if "port" in params and str(params["port"]).strip().isdigit():
                        m["port"] = int(params["port"])
                    if "username" in params:
                        m["username"] = str(params["username"]).strip()
                    if "password" in params and str(params["password"]) != "__UNCHANGED__":
                        m["password"] = str(params["password"])
                    if "base_topic" in params and str(params["base_topic"]).strip():
                        m["base_topic"] = str(params["base_topic"]).strip()
                    if "device_name" in params and str(params["device_name"]).strip():
                        m["device_name"] = str(params["device_name"]).strip()
                    save_config(cfg_path, cfg)
                    old = mqtt_holder.get("client")
                    if old:
                        old.stop()
                    new_cli = HAMqttClient(m, controls.handle_mqtt_command)
                    mqtt_holder["client"] = new_cli
                    new_cli.start()
                self._send_json({"ok": True, "mqtt": new_cli.status_dict()})
                return

            if path == "/api/config/security":
                if not self._is_localhost():
                    self._send_json({"ok": False, "error": "Alteracao de seguranca permitida apenas via localhost"}, 403)
                    return
                with cfg_lock:
                    sec = cfg.setdefault("security", {})
                    if str(params.get("regenerate_token", "0")).lower() in ("1", "true"):
                        sec["api_token"] = secrets.token_hex(16)
                    if "require_token_remote" in params:
                        sec["require_token_remote"] = str(params["require_token_remote"]).lower() in ("1", "true", "on")
                    if "allow_ips" in params:
                        raw_ips = params["allow_ips"]
                        if isinstance(raw_ips, str):
                            sec["allow_ips"] = [x.strip() for x in raw_ips.split(",") if x.strip()]
                        elif isinstance(raw_ips, list):
                            sec["allow_ips"] = [str(x).strip() for x in raw_ips if str(x).strip()]
                    save_config(cfg_path, cfg)
                self._send_json({"ok": True, "security": cfg["security"]})
                return

            if demuxer.demo_file:
                self._send_json({"ok": False, "error": "Modo demo offline: controles desabilitados"}, 400)
                return
            try:
                if path == "/api/led":
                    res = controls.set_led(params.get("percent", params.get("level", 0)))
                    self._send_json(res)
                    return

                if path == "/api/ir":
                    on = str(params.get("on", "0")).lower() in ("1", "true", "on")
                    self._send_json(controls.set_ir(on))
                    return

                if path == "/api/ircut":
                    if "g130" in params or "g138" in params:
                        res = controls.set_ircut(g130=params.get("g130", 0), g138=params.get("g138", 0))
                    else:
                        day = str(params.get("day", "1")).lower() in ("1", "true", "day", "on")
                        res = controls.set_ircut(day=day)
                    self._send_json(res)
                    return

                if path == "/api/gpio":
                    if not self._is_localhost() and not cfg.get("security", {}).get("allow_remote_gpio", False):
                        self._send_json({"ok": False, "error": "GPIO direto bloqueado para acesso remoto"}, 403)
                        return
                    pin = int(params.get("pin", -1))
                    val = 1 if str(params.get("value", "0")) in ("1", "true", "on") else 0
                    if pin not in SAFE_GPIO_PINS:
                        self._send_json(
                            {"ok": False, "error": f"GPIO {pin} nao permitido (permitidos: {sorted(SAFE_GPIO_PINS)})"},
                            400,
                        )
                        return
                    adb.shell(f"echo {val} > /sys/class/gpio/gpio{pin}/value")
                    sensors.trigger_refresh()
                    self._send_json({"ok": True, "pin": pin, "value": val})
                    return

                if path == "/api/ptz/diag":
                    diag_cmd = (
                        "echo '---SPI_NODE---'; ls -l /dev/spidev* 2>&1; "
                        "echo '---PRINTF_BYTES---'; printf '\\202\\201' | hexdump -C; "
                        "echo '---WRITE_TEST---'; printf '\\202\\201' > /dev/spidev3.0 2>&1; echo EXIT=$?; "
                        "echo '---DMESG_SPI---'; dmesg | grep -iE 'spi|tmi|motor' | tail -n 10"
                    )
                    out = adb.shell(diag_cmd, timeout=8.0).strip()
                    self._send_json({"ok": True, "diag": out})
                    return

                if path == "/api/ptz":
                    try:
                        res = controls.move_ptz(
                            direction=str(params.get("dir", "stop")).lower(),
                            steps=int(params.get("steps", 250)),
                            speed=int(params.get("speed", 4)),
                            swap_axes=str(params.get("swap_axes", "0")).lower() in ("1", "true"),
                            mode=str(params.get("mode", "manual")).lower(),
                            hold=str(params.get("hold", "0")).lower() in ("1", "true"),
                        )
                        self._send_json(res)
                    except ValueError as ve:
                        self._send_json({"ok": False, "error": str(ve)}, 400)
                    return

                if path == "/api/adb/reconnect":
                    new_target = str(params.get("target", "")).strip()
                    hard = str(params.get("hard", "0")).lower() in ("1", "true")
                    if new_target:
                        adb.set_target(new_target)
                    ok = adb.ensure_connected(force_reconnect=True, hard_reset=hard)
                    demuxer.request_reconnect()
                    sensors.trigger_refresh()
                    self._send_json({"ok": ok, "adb": adb.status_dict()})
                    return

                if path == "/api/camera/restart_app":
                    adb.shell("start-stop-daemon -S -b -x /bin/sh -- /usr/bin/restart_app.sh", timeout=5.0)
                    demuxer.request_reconnect()
                    self._send_json({"ok": True, "action": "restart_app"})
                    return

                if path == "/api/camera/reboot":
                    if str(params.get("confirm", "")).lower() != "yes":
                        self._send_json({"ok": False, "error": "Passe confirm=yes para reiniciar"}, 400)
                        return
                    adb.shell("start-stop-daemon -S -b -x /bin/sh -- -c 'sleep 1; reboot'", timeout=5.0)
                    demuxer.request_reconnect()
                    self._send_json({"ok": True, "action": "reboot"})
                    return

                self._send_json({"ok": False, "error": f"Endpoint desconhecido: {path}"}, 404)
            except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
                return
            except Exception as exc:
                self._send_json({"ok": False, "error": str(exc)}, 500)

    return BridgeHandler


def main():
    parser = argparse.ArgumentParser(description="IPC365/V851SE Bridge (TCP LAN :9000 + Home Assistant Add-on & MQTT)")
    parser.add_argument("--host", default="0.0.0.0", help="IP para escuta HTTP (padrao: 0.0.0.0)")
    parser.add_argument("--port", type=int, default=0, help="Porta HTTP (padrao: bridge_config.json ou 8088)")
    parser.add_argument("--data-dir", default=os.environ.get("BRIDGE_DATA_DIR", ""), help="Diretorio para salvar config, state e logs")
    parser.add_argument("--target", default=os.environ.get("CAMERA_ADB", ""), help="IP:5555 da camera")
    parser.add_argument("--adb", default="", help="Caminho para o executavel adb")
    parser.add_argument("--adb-port", type=int, default=int(os.environ.get("ADB_SERVER_PORT", "5037") or 5037), help="Porta local do servidor ADB (padrao: 5037)")
    parser.add_argument("--tcp-port", type=int, default=-1, help="Porta TCP direta na camera (0 = desativar)")
    parser.add_argument("--no-tcp", action="store_true", help="Forca streaming via ADB raw sync")
    parser.add_argument("--tcp-host", default="", help="Host TCP direto para testes locais")
    parser.add_argument("--api-token", default=os.environ.get("BRIDGE_API_TOKEN", ""), help="Sobrescreve token de API")
    parser.add_argument("--require-token-remote", default=os.environ.get("BRIDGE_REQUIRE_TOKEN", ""), help="true/false para exigir token remoto")
    parser.add_argument("--mqtt-enable", default=os.environ.get("MQTT_ENABLED", ""), help="true/false para MQTT HA")
    parser.add_argument("--mqtt-host", default=os.environ.get("MQTT_HOST", ""), help="Host do broker MQTT")
    parser.add_argument("--mqtt-port", type=int, default=int(os.environ.get("MQTT_PORT", "0") or 0), help="Porta do broker MQTT")
    parser.add_argument("--mqtt-user", default=os.environ.get("MQTT_USER", ""), help="Usuario MQTT")
    parser.add_argument("--mqtt-pass", default=os.environ.get("MQTT_PASS", ""), help="Senha MQTT")
    parser.add_argument("--mqtt-topic", default=os.environ.get("MQTT_BASE_TOPIC", ""), help="Topico base MQTT")
    parser.add_argument("--mqtt-node-id", default=os.environ.get("MQTT_NODE_ID", ""), help="ID unico do no MQTT no HA")
    parser.add_argument("--device-name", default=os.environ.get("MQTT_DEVICE_NAME", ""), help="Nome do dispositivo no HA")
    parser.add_argument("--demo-file", default="", help="Arquivo .264 local para teste offline")
    args = parser.parse_args()

    base_dir = os.path.dirname(os.path.abspath(__file__))
    data_dir = os.path.abspath(args.data_dir) if args.data_dir else base_dir
    os.makedirs(data_dir, exist_ok=True)
    setup_logging(data_dir)
    cfg_path = os.path.join(data_dir, "bridge_config.json")
    state_file = os.path.join(data_dir, "bridge_state.json")
    cfg = load_or_create_config(cfg_path)

    cfg_dirty = False
    if args.api_token:
        cfg["security"]["api_token"] = args.api_token
        cfg_dirty = True
    if args.require_token_remote:
        cfg["security"]["require_token_remote"] = args.require_token_remote.lower() in ("1", "true", "yes", "on")
        cfg_dirty = True
    if args.mqtt_host:
        cfg["mqtt"]["host"] = args.mqtt_host
        cfg_dirty = True
    if args.mqtt_port > 0:
        cfg["mqtt"]["port"] = args.mqtt_port
        cfg_dirty = True
    if args.mqtt_user:
        cfg["mqtt"]["username"] = args.mqtt_user
        cfg_dirty = True
    if args.mqtt_pass:
        cfg["mqtt"]["password"] = args.mqtt_pass
        cfg_dirty = True
    if args.mqtt_topic:
        cfg["mqtt"]["base_topic"] = args.mqtt_topic
        cfg_dirty = True
    if args.mqtt_node_id:
        cfg["mqtt"]["node_id"] = args.mqtt_node_id
        cfg_dirty = True
    if args.device_name:
        cfg["mqtt"]["device_name"] = args.device_name
        cfg_dirty = True
    if args.mqtt_enable:
        cfg["mqtt"]["enabled"] = args.mqtt_enable.lower() in ("1", "true", "yes", "on")
        cfg_dirty = True
    if cfg_dirty:
        save_config(cfg_path, cfg)

    http_port = args.port if args.port > 0 else int(cfg.get("port", 8088))
    tcp_port = 0 if args.no_tcp else (args.tcp_port if args.tcp_port >= 0 else int(cfg.get("tcp_port", 9000)))
    target = args.target or cfg.get("camera_target", "")

    tcp_bin = os.path.join(base_dir, "camera_agent", "cam_tcp_stream")
    if not os.path.isfile(tcp_bin):
        tcp_bin = os.path.join(base_dir, "cam_tcp_stream")
    adb_path = find_adb(args.adb)
    ffmpeg_path = find_ffmpeg()

    adb = ADBClient(adb_path, target, state_file=state_file, adb_port=args.adb_port)
    has_tcp_bin = os.path.isfile(tcp_bin)
    lan_ip = get_local_ip_for(adb.get_camera_ip() or "8.8.8.8", 5555) or "127.0.0.1"
    sec = cfg.get("security", {})

    print("=== IPC365 / V851SE Camera Bridge (TCP LAN + Home Assistant + Security) ===")
    print(f"ADB      : {adb_path} (alvo: {adb.target or 'auto'})")
    print(f"TCP LAN  : {'ativo (porta ' + str(tcp_port) + ', IP-locked=' + lan_ip + ')' if (tcp_port and (has_tcp_bin or args.tcp_host)) else 'desativado (fallback ADB raw sync)'}")
    print(f"Seguranca: {'Token LAN obrigatorio (localhost livre)' if sec.get('require_token_remote', True) else 'Aberta na LAN'} | config: bridge_config.json")
    print(f"MQTT HA  : {'ativo (' + str(cfg['mqtt'].get('host')) + ':' + str(cfg['mqtt'].get('port', 1883)) + ')' if cfg['mqtt'].get('enabled') else 'desativado (configure no painel ou bridge_config.json)'}")
    print(f"Painel   : http://localhost:{http_port}/")
    print(f"MPEG-TS  : http://{lan_ip}:{http_port}/stream/cam0.ts (cam1.ts, cam2.ts — sem FFmpeg!)")
    print(f"H.264    : http://{lan_ip}:{http_port}/stream/cam0.h264 (cam1.h264, cam2.h264, audio.alaw)")
    log_info(f"Bridge iniciado na porta {http_port} (LAN={lan_ip}, alvo={adb.target or 'auto'})")

    mqtt_holder = {"client": None}
    demuxer = StreamDemuxer(
        adb,
        demo_file=args.demo_file,
        tcp_bin=tcp_bin,
        tcp_port=tcp_port,
        tcp_host_override=args.tcp_host,
    )

    def on_sensors_update(data: dict):
        cli = mqtt_holder.get("client")
        if cli:
            cli.publish_state(data)

    sensors = SensorPoller(adb, demuxer, interval=5.0, on_update=on_sensors_update)
    controls = ControlService(adb, demuxer, sensors, cfg)

    mqtt_client = HAMqttClient(cfg.get("mqtt", {}), controls.handle_mqtt_command)
    mqtt_holder["client"] = mqtt_client

    demuxer.start()
    sensors.start()
    mqtt_client.start()

    handler_cls = make_handler(
        adb, demuxer, sensors, controls, mqtt_holder, cfg, cfg_path, ffmpeg_path, base_dir, http_port
    )
    server = ThreadingHTTPServer((args.host, http_port), handler_cls)

    def _handle_sig(_signum, _frame):
        threading.Thread(target=server.shutdown, daemon=True).start()

    for sig in (signal.SIGINT, signal.SIGTERM):
        try:
            signal.signal(sig, _handle_sig)
        except Exception:
            pass

    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nEncerrando bridge...")
    finally:
        log_info("Encerrando bridge...")
        if mqtt_holder.get("client"):
            mqtt_holder["client"].stop()
        sensors.stop()
        demuxer.stop()
        server.server_close()


if __name__ == "__main__":
    main()
