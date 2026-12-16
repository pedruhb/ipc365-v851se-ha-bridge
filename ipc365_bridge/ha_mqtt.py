"""
Zero-dependency MQTT 3.1.1 client with Home Assistant MQTT Auto-Discovery.

Automatically registers the IPC365 / Allwinner V851SE 3-lens camera as a native
Home Assistant Device with:
- Light (dimmable 0-100% white LED PWM9)
- Switch (IR LED GPIO 234)
- Select (IR-Cut filter: Dia / Noite)
- Numbers (PTZ Passos, PTZ Velocidade)
- Buttons (PTZ Cima/Baixo/Esquerda/Direita/Parar, Reiniciar zrt_app, Reconectar ADB)
- Sensors (LDR, Temperatura SoC, RAM, CPU Load, SD %, FPS Cam0/1/2, Transporte, Uptime)
- Binary Sensors (Camera Online, Stream Ativo, Modo Noturno)
- LWT availability tracking + auto-republish on homeassistant/status=online
"""

import json
import socket
import struct
import sys
import threading
import time


def _encode_rem_len(n: int) -> bytes:
    out = bytearray()
    while True:
        byte = n % 128
        n //= 128
        if n > 0:
            byte |= 0x80
        out.append(byte)
        if n == 0:
            break
    return bytes(out)


def _encode_str(s: str) -> bytes:
    b = s.encode("utf-8")
    return struct.pack(">H", len(b)) + b


def _recv_exact(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("MQTT socket closed")
        buf.extend(chunk)
    return bytes(buf)


def _recv_rem_len(sock: socket.socket) -> int:
    mult = 1
    val = 0
    for _ in range(4):
        b = _recv_exact(sock, 1)[0]
        val += (b & 0x7F) * mult
        if (b & 0x80) == 0:
            return val
        mult *= 128
    raise ValueError("Invalid MQTT remaining length")


class HAMqttClient:
    def __init__(self, cfg: dict, on_command):
        self.cfg = cfg or {}
        self.on_command = on_command
        self.enabled = bool(self.cfg.get("enabled", False)) and bool(self.cfg.get("host", "").strip())
        self.host = str(self.cfg.get("host", "")).strip()
        self.port = int(self.cfg.get("port", 1883) or 1883)
        self.username = str(self.cfg.get("username", "") or "")
        self.password = str(self.cfg.get("password", "") or "")
        self.base_topic = str(self.cfg.get("base_topic", "ipc365_cam") or "ipc365_cam").strip("/")
        self.discovery_prefix = str(self.cfg.get("discovery_prefix", "homeassistant") or "homeassistant").strip("/")
        self.node_id = str(self.cfg.get("node_id", "ipc365_3lens") or "ipc365_3lens")
        self.device_name = str(self.cfg.get("device_name", "Câmera 3 Lentes IPC365") or "Câmera 3 Lentes IPC365")
        self.client_id = f"{self.node_id}_bridge_{int(time.time()) % 10000}"

        self.ptz_steps = 200
        self.ptz_speed = 4

        self.running = False
        self.connected = False
        self.last_error = ""
        self.entities_count = 0
        self._sock = None
        self._send_lock = threading.Lock()
        self._thread = None
        self._pkt_id = 1
        self._last_sensors = None

    def start(self):
        if not self.enabled:
            return
        self.running = True
        self._thread = threading.Thread(target=self._loop, name="ha-mqtt", daemon=True)
        self._thread.start()

    def stop(self):
        self.running = False
        try:
            if self._sock and self.connected:
                self._publish(f"{self.base_topic}/status", "offline", retain=True)
                self._raw_send(b"\xE0\x00")  # DISCONNECT
        except Exception:
            pass
        self._close_sock()

    def _close_sock(self):
        self.connected = False
        s = self._sock
        self._sock = None
        if s:
            try:
                s.close()
            except Exception:
                pass

    def _raw_send(self, data: bytes):
        with self._send_lock:
            if not self._sock:
                raise ConnectionError("MQTT not connected")
            self._sock.sendall(data)

    def _connect(self):
        sock = socket.create_connection((self.host, self.port), timeout=6.0)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        sock.settimeout(5.0)

        will_topic = f"{self.base_topic}/status"
        will_msg = "offline"
        flags = 0x02 | 0x04 | 0x20  # CleanSession | WillFlag | WillRetain
        if self.username:
            flags |= 0x80
        if self.password:
            flags |= 0x40

        var_hdr = _encode_str("MQTT") + bytes((4, flags)) + struct.pack(">H", 30)
        payload = _encode_str(self.client_id) + _encode_str(will_topic) + _encode_str(will_msg)
        if self.username:
            payload += _encode_str(self.username)
        if self.password:
            payload += _encode_str(self.password)

        pkt = b"\x10" + _encode_rem_len(len(var_hdr) + len(payload)) + var_hdr + payload
        sock.sendall(pkt)

        hdr = _recv_exact(sock, 2)
        if hdr[0] != 0x20:
            sock.close()
            raise RuntimeError(f"MQTT CONNACK invalido: {hdr!r}")
        rem = hdr[1]
        body = _recv_exact(sock, rem)
        if len(body) < 2 or body[1] != 0:
            code = body[1] if len(body) >= 2 else -1
            sock.close()
            raise RuntimeError(f"MQTT recusado pelo broker (code={code})")

        self._sock = sock
        self.connected = True
        self.last_error = ""
        sys.stderr.write(f"[MQTT] Conectado em {self.host}:{self.port} (prefix={self.base_topic})\n")

    def _publish(self, topic: str, payload, retain: bool = False):
        if not self.connected or not self._sock:
            return
        if isinstance(payload, (dict, list)):
            pbytes = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        elif isinstance(payload, bytes):
            pbytes = payload
        else:
            pbytes = str(payload).encode("utf-8")
        hdr_byte = 0x30 | (0x01 if retain else 0x00)
        body = _encode_str(topic) + pbytes
        self._raw_send(bytes((hdr_byte,)) + _encode_rem_len(len(body)) + body)

    def _subscribe(self, topics: list):
        self._pkt_id = (self._pkt_id % 65535) + 1
        body = struct.pack(">H", self._pkt_id)
        for t in topics:
            body += _encode_str(t) + b"\x00"
        self._raw_send(b"\x82" + _encode_rem_len(len(body)) + body)

    def _device_block(self) -> dict:
        return {
            "identifiers": [self.node_id],
            "name": self.device_name,
            "manufacturer": "Allwinner V851SE / Puwell IPC365",
            "model": "PC305-B10Y15 (3 Lentes)",
            "sw_version": "camera-bridge-tcp9000",
        }

    def publish_discovery(self):
        if not self.connected:
            return
        dev = self._device_block()
        avail = f"{self.base_topic}/status"
        st = f"{self.base_topic}/state"
        cmd = f"{self.base_topic}/cmd"
        count = 0

        def reg(comp: str, obj_id: str, cfg: dict):
            nonlocal count
            base = {
                "unique_id": f"{self.node_id}_{obj_id}",
                "device": dev,
                "availability_topic": avail,
                "payload_available": "online",
                "payload_not_available": "offline",
            }
            base.update(cfg)
            self._publish(f"{self.discovery_prefix}/{comp}/{self.node_id}/{obj_id}/config", base, retain=True)
            count += 1

        # 1) Controls
        reg("light", "white_led", {
            "name": "LED Branco",
            "schema": "basic",
            "state_topic": f"{st}/led_state",
            "command_topic": f"{cmd}/led_state",
            "brightness_state_topic": f"{st}/led_brightness",
            "brightness_command_topic": f"{cmd}/led_brightness",
            "brightness_scale": 100,
            "on_command_type": "brightness",
            "icon": "mdi:spotlight-beam",
        })
        reg("switch", "ir_led", {
            "name": "LED Infravermelho (IR)",
            "state_topic": f"{st}/ir",
            "command_topic": f"{cmd}/ir",
            "payload_on": "ON",
            "payload_off": "OFF",
            "icon": "mdi:led-on",
        })
        reg("select", "ircut", {
            "name": "Filtro IR-Cut",
            "state_topic": f"{st}/ircut",
            "command_topic": f"{cmd}/ircut",
            "options": ["Dia (Colorido)", "Noite (IR)"],
            "icon": "mdi:theme-light-dark",
        })
        reg("number", "ptz_steps", {
            "name": "PTZ Passos",
            "state_topic": f"{st}/ptz_steps",
            "command_topic": f"{cmd}/ptz_steps",
            "min": 50,
            "max": 1000,
            "step": 25,
            "icon": "mdi:ruler",
            "entity_category": "config",
        })
        reg("number", "ptz_speed", {
            "name": "PTZ Velocidade",
            "state_topic": f"{st}/ptz_speed",
            "command_topic": f"{cmd}/ptz_speed",
            "min": 1,
            "max": 10,
            "step": 1,
            "icon": "mdi:speedometer",
            "entity_category": "config",
        })

        for obj_id, label, icon, payload in [
            ("ptz_up", "PTZ Cima", "mdi:arrow-up-bold", "up"),
            ("ptz_down", "PTZ Baixo", "mdi:arrow-down-bold", "down"),
            ("ptz_left", "PTZ Esquerda", "mdi:arrow-left-bold", "left"),
            ("ptz_right", "PTZ Direita", "mdi:arrow-right-bold", "right"),
            ("ptz_stop", "PTZ Parar", "mdi:stop-circle", "stop"),
        ]:
            reg("button", obj_id, {
                "name": label,
                "command_topic": f"{cmd}/ptz",
                "payload_press": payload,
                "icon": icon,
            })

        reg("button", "restart_app", {
            "name": "Reiniciar zrt_app",
            "command_topic": f"{cmd}/system",
            "payload_press": "restart_app",
            "icon": "mdi:restart",
            "entity_category": "diagnostic",
        })
        reg("button", "reconnect_adb", {
            "name": "Reconectar ADB",
            "command_topic": f"{cmd}/system",
            "payload_press": "reconnect_adb",
            "icon": "mdi:lan-connect",
            "entity_category": "diagnostic",
        })

        # 2) Sensors (all read from single JSON state topic for low overhead)
        json_topic = f"{st}/telemetry"
        sensors = [
            ("ldr", "Luminosidade LDR", "{{ value_json.ldr }}", "raw", None, "mdi:brightness-6", None),
            ("temp_soc", "Temperatura SoC", "{{ value_json.temp_c }}", "°C", "temperature", None, "diagnostic"),
            ("ram_avail", "RAM Disponível", "{{ value_json.ram_avail_mb }}", "MB", None, "mdi:memory", "diagnostic"),
            ("ram_used_pct", "Uso de RAM", "{{ value_json.ram_used_pct }}", "%", None, "mdi:memory", "diagnostic"),
            ("cpu_load", "CPU Load (1m)", "{{ value_json.cpu_load_1m }}", None, None, "mdi:cpu-32-bit", "diagnostic"),
            ("sd_used_pct", "Cartão SD Usado", "{{ value_json.sd_used_pct }}", "%", None, "mdi:micro-sd", "diagnostic"),
            ("fps_cam0", "FPS Câmera 0 (PTZ)", "{{ value_json.fps_cam0 }}", "fps", None, "mdi:cctv", "diagnostic"),
            ("fps_cam1", "FPS Câmera 1", "{{ value_json.fps_cam1 }}", "fps", None, "mdi:cctv", "diagnostic"),
            ("fps_cam2", "FPS Câmera 2", "{{ value_json.fps_cam2 }}", "fps", None, "mdi:cctv", "diagnostic"),
            ("transport", "Transporte de Vídeo", "{{ value_json.transport }}", None, None, "mdi:lan", "diagnostic"),
            ("uptime_s", "Uptime Câmera", "{{ value_json.uptime_s }}", "s", "duration", "mdi:clock-outline", "diagnostic"),
        ]
        for obj_id, name, tmpl, unit, dclass, icon, cat in sensors:
            c = {"name": name, "state_topic": json_topic, "value_template": tmpl}
            if unit:
                c["unit_of_measurement"] = unit
            if dclass:
                c["device_class"] = dclass
            if icon:
                c["icon"] = icon
            if cat:
                c["entity_category"] = cat
            reg("sensor", obj_id, c)

        # 3) Binary Sensors
        reg("binary_sensor", "online", {
            "name": "Câmera Conectada (ADB)",
            "state_topic": json_topic,
            "value_template": "{{ 'ON' if value_json.connected else 'OFF' }}",
            "device_class": "connectivity",
        })
        reg("binary_sensor", "stream_active", {
            "name": "Stream de Vídeo Ativo",
            "state_topic": json_topic,
            "value_template": "{{ 'ON' if value_json.stream_active else 'OFF' }}",
            "device_class": "running",
        })
        reg("binary_sensor", "night_mode", {
            "name": "Ambiente Escuro (LDR)",
            "state_topic": json_topic,
            "value_template": "{{ 'ON' if value_json.is_dark else 'OFF' }}",
            "device_class": "light",
            "icon": "mdi:weather-night",
        })
        reg("binary_sensor", "motion", {
            "name": "Movimento / Alarme (zrt_app)",
            "state_topic": json_topic,
            "value_template": "{{ 'ON' if value_json.motion_detected else 'OFF' }}",
            "device_class": "motion",
        })
        reg("sensor", "last_motion_event", {
            "name": "Último Evento Movimento",
            "state_topic": json_topic,
            "value_template": "{{ value_json.motion_last_event }}",
            "icon": "mdi:motion-sensor",
            "entity_category": "diagnostic",
        })

        self.entities_count = count
        self._publish(f"{st}/ptz_steps", str(self.ptz_steps), retain=True)
        self._publish(f"{st}/ptz_speed", str(self.ptz_speed), retain=True)
        self._publish(avail, "online", retain=True)

    def publish_state(self, sensors_data: dict):
        self._last_sensors = sensors_data
        if not self.connected:
            return
        try:
            st = f"{self.base_topic}/state"
            pwm = sensors_data.get("pwm9_white_led", {})
            led_pct = int(round(float(pwm.get("percent", 0) or 0)))
            self._publish(f"{st}/led_state", "ON" if led_pct > 0 else "OFF", retain=True)
            self._publish(f"{st}/led_brightness", str(led_pct), retain=True)
            self._publish(f"{st}/ir", "ON" if sensors_data.get("ir_led") else "OFF", retain=True)

            irc = sensors_data.get("ircut", {})
            irc_label = "Dia (Colorido)" if irc.get("gpio130") == 1 else "Noite (IR)"
            self._publish(f"{st}/ircut", irc_label, retain=True)

            temps = list((sensors_data.get("thermal_c") or {}).values())
            temp_c = round(max(temps), 1) if temps else None
            mem = sensors_data.get("memory_kb", {})
            ram_avail_mb = round(mem["MemAvailable"] / 1024.0, 1) if "MemAvailable" in mem else None
            load = sensors_data.get("cpu_load") or []
            sd = (sensors_data.get("storage") or {}).get("/media", {})
            sd_pct = int(str(sd.get("use_pct", "0")).replace("%", "") or 0) if sd else None
            streams = sensors_data.get("streams", {})
            chs = streams.get("channels", {})
            ldr_raw = (sensors_data.get("ldr") or {}).get("raw")
            motion = sensors_data.get("motion") or {}

            telemetry = {
                "connected": bool(sensors_data.get("connected")),
                "stream_active": str(streams.get("status", "")).startswith("streaming"),
                "transport": streams.get("transport", "none"),
                "ldr": ldr_raw,
                "is_dark": (ldr_raw is not None and ldr_raw < 900),
                "motion_detected": bool(motion.get("detected", False)),
                "motion_last_event": str(motion.get("last_event") or "nenhum")[:100],
                "temp_c": temp_c,
                "ram_avail_mb": ram_avail_mb,
                "ram_used_pct": mem.get("UsedPercent"),
                "cpu_load_1m": float(load[0]) if load else None,
                "sd_used_pct": sd_pct,
                "fps_cam0": (chs.get("cam0") or {}).get("fps", 0),
                "fps_cam1": (chs.get("cam1") or {}).get("fps", 0),
                "fps_cam2": (chs.get("cam2") or {}).get("fps", 0),
                "uptime_s": sensors_data.get("uptime_s"),
            }
            self._publish(f"{st}/telemetry", telemetry, retain=False)
        except Exception as exc:
            self.last_error = str(exc)
            self._close_sock()

    def _handle_incoming(self, topic: str, payload: str):
        if topic == f"{self.discovery_prefix}/status" and payload.lower() == "online":
            self.publish_discovery()
            if self._last_sensors:
                self.publish_state(self._last_sensors)
            return

        prefix = f"{self.base_topic}/cmd/"
        if not topic.startswith(prefix):
            return
        action = topic[len(prefix):]
        st = f"{self.base_topic}/state"
        try:
            if action == "ptz_steps":
                self.ptz_steps = max(50, min(1000, int(float(payload))))
                self._publish(f"{st}/ptz_steps", str(self.ptz_steps), retain=True)
            elif action == "ptz_speed":
                self.ptz_speed = max(1, min(10, int(float(payload))))
                self._publish(f"{st}/ptz_speed", str(self.ptz_speed), retain=True)
            elif action == "led_state":
                pct = 100 if payload.upper() == "ON" else 0
                self.on_command("led", {"percent": pct})
            elif action == "led_brightness":
                pct = max(0, min(100, int(float(payload))))
                self.on_command("led", {"percent": pct})
            elif action == "ir":
                self.on_command("ir", {"on": payload.upper() == "ON"})
            elif action == "ircut":
                self.on_command("ircut", {"day": "dia" in payload.lower()})
            elif action == "ptz":
                self.on_command("ptz", {"dir": payload.lower(), "steps": self.ptz_steps, "speed": self.ptz_speed})
            elif action == "system":
                self.on_command("system", {"action": payload.lower()})
        except Exception as exc:
            sys.stderr.write(f"[MQTT] Erro ao processar comando {action}={payload}: {exc}\n")

    def _loop(self):
        backoff = 2.0
        while self.running:
            try:
                self._connect()
                backoff = 2.0
                self._subscribe([
                    f"{self.base_topic}/cmd/#",
                    f"{self.discovery_prefix}/status",
                ])
                self.publish_discovery()
                if self._last_sensors:
                    self.publish_state(self._last_sensors)

                self._sock.settimeout(2.0)
                last_ping = time.monotonic()

                while self.running and self.connected:
                    now = time.monotonic()
                    if now - last_ping >= 20.0:
                        self._raw_send(b"\xC0\x00")  # PINGREQ
                        last_ping = now
                    try:
                        first = self._sock.recv(1)
                    except socket.timeout:
                        continue
                    if not first:
                        raise ConnectionError("MQTT EOF")
                    ptype = first[0] >> 4
                    flags = first[0] & 0x0F
                    rem_len = _recv_rem_len(self._sock)
                    body = _recv_exact(self._sock, rem_len) if rem_len > 0 else b""
                    if ptype == 3:  # PUBLISH
                        tlen = struct.unpack(">H", body[:2])[0]
                        topic = body[2 : 2 + tlen].decode("utf-8", errors="replace")
                        pos = 2 + tlen
                        qos = (flags >> 1) & 0x03
                        if qos > 0:
                            pos += 2
                        payload = body[pos:].decode("utf-8", errors="replace").strip()
                        threading.Thread(
                            target=self._handle_incoming, args=(topic, payload), daemon=True
                        ).start()
            except Exception as exc:
                self.last_error = str(exc)
                self._close_sock()
                if self.running:
                    time.sleep(backoff)
                    backoff = min(30.0, backoff * 1.5)

    def status_dict(self) -> dict:
        return {
            "enabled": self.enabled,
            "connected": self.connected,
            "host": self.host,
            "port": self.port,
            "base_topic": self.base_topic,
            "entities": self.entities_count,
            "last_error": self.last_error,
        }
