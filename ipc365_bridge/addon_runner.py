#!/usr/bin/env python3
"""
Multi-camera process supervisor for the IPC365 Home Assistant Add-on.

- Backwards-compatible with single-camera `camera_target` configuration.
- Supports unlimited cameras via the `cameras` list in `/data/options.json`.
- Isolates each camera's HTTP port (8088, 8089, ...), ADB server port (5037,
  5038, ...), data directory, and MQTT topic/node_id so cameras never collide.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import signal
import subprocess
import sys
import threading
import time
import unicodedata
from typing import Any


def normalize_target(target: str) -> str:
    t = (target or "").strip()
    if not t:
        return ""
    if ":" not in t and re.match(r"^\d+\.\d+\.\d+\.\d+$", t):
        return f"{t}:5555"
    return t


def slugify(text: str, fallback: str) -> str:
    norm = unicodedata.normalize("NFKD", text or "")
    ascii_only = norm.encode("ascii", "ignore").decode("ascii").lower()
    slug = re.sub(r"[^a-z0-9]+", "_", ascii_only).strip("_")
    return (slug[:24] if slug else fallback) or fallback


def resolve_cameras(
    options: dict[str, Any],
    data_root: str = "/data",
) -> list[dict[str, Any]]:
    """Build normalized per-camera runtime configs from HA add-on options."""
    base_http_port = int(options.get("http_port") or 8088)
    default_tcp_port = int(options.get("tcp_port") if options.get("tcp_port") is not None else 9000)
    base_topic = str(options.get("mqtt_base_topic") or "ipc365_cam").strip("/") or "ipc365_cam"
    default_name = str(options.get("device_name") or "Câmera 3 Lentes IPC365").strip()
    primary_target = normalize_target(str(options.get("camera_target") or ""))

    raw_list = options.get("cameras")
    if not isinstance(raw_list, list):
        raw_list = []

    valid_list: list[dict[str, Any]] = []
    seen_targets: set[str] = set()
    for item in raw_list:
        if not isinstance(item, dict):
            continue
        tgt = normalize_target(str(item.get("target") or ""))
        if not tgt:
            continue
        valid_list.append(item)
        seen_targets.add(tgt)

    # Backwards compatibility: if `cameras` is empty, run legacy single camera
    if not valid_list:
        return [
            {
                "name": default_name,
                "slug": "primary",
                "target": primary_target,
                "http_port": base_http_port,
                "tcp_port": default_tcp_port,
                "adb_port": 5037,
                "data_dir": data_root,
                "mqtt_topic": base_topic,
                "mqtt_node_id": "ipc365_3lens",
            }
        ]

    resolved: list[dict[str, Any]] = []
    used_http_ports: set[int] = set()
    used_slugs: set[str] = set()
    next_adb_port = 5037

    def alloc_http_port(preferred: Any) -> int:
        if preferred is not None and str(preferred).strip() != "":
            try:
                p = int(preferred)
                if 1 <= p <= 65535 and p not in used_http_ports:
                    used_http_ports.add(p)
                    return p
            except (TypeError, ValueError):
                pass
        p = base_http_port
        while p in used_http_ports:
            p += 1
        used_http_ports.add(p)
        return p

    def alloc_slug(name: str, idx: int) -> str:
        base_s = slugify(name, f"cam{idx}")
        candidate = base_s
        n = 2
        while candidate in used_slugs:
            candidate = f"{base_s}_{n}"
            n += 1
        used_slugs.add(candidate)
        return candidate

    # If user already had `camera_target` set AND added extra cameras in `cameras`,
    # keep `camera_target` as the primary camera (port 8088, /data) unless already listed.
    if primary_target and primary_target not in seen_targets:
        used_http_ports.add(base_http_port)
        used_slugs.add("primary")
        resolved.append(
            {
                "name": default_name,
                "slug": "primary",
                "target": primary_target,
                "http_port": base_http_port,
                "tcp_port": default_tcp_port,
                "adb_port": next_adb_port,
                "data_dir": data_root,
                "mqtt_topic": base_topic,
                "mqtt_node_id": "ipc365_3lens",
            }
        )
        next_adb_port += 1

    for idx, item in enumerate(valid_list, start=len(resolved) + 1):
        name = str(item.get("name") or f"Câmera {idx}").strip()
        tgt = normalize_target(str(item.get("target") or ""))
        http_port = alloc_http_port(item.get("http_port"))
        raw_tcp = item.get("tcp_port")
        tcp_port = default_tcp_port if (raw_tcp is None or str(raw_tcp).strip() == "") else int(raw_tcp)
        slug = alloc_slug(name, idx)

        is_first = len(resolved) == 0
        data_dir = data_root if is_first else os.path.join(data_root, "cameras", slug)
        raw_topic = str(item.get("mqtt_base_topic") or "").strip("/")
        mqtt_topic = raw_topic or (base_topic if is_first else f"{base_topic}_{slug}")
        mqtt_node_id = "ipc365_3lens" if is_first else f"ipc365_{slug}"

        resolved.append(
            {
                "name": name,
                "slug": slug,
                "target": tgt,
                "http_port": http_port,
                "tcp_port": tcp_port,
                "adb_port": next_adb_port,
                "data_dir": data_dir,
                "mqtt_topic": mqtt_topic,
                "mqtt_node_id": mqtt_node_id,
            }
        )
        next_adb_port += 1

    return resolved


def resolve_mqtt_config(options: dict[str, Any]) -> dict[str, Any]:
    mqtt_auto = bool(options.get("mqtt_auto", True))
    host = str(options.get("mqtt_host") or "").strip()
    port = int(options.get("mqtt_port") or 1883)
    user = str(options.get("mqtt_username") or "")
    password = str(options.get("mqtt_password") or "")
    enabled = False

    if mqtt_auto and not host:
        auto_host = os.environ.get("AUTO_MQTT_HOST", "").strip()
        if auto_host:
            host = auto_host
            port = int(os.environ.get("AUTO_MQTT_PORT", "1883") or 1883)
            user = os.environ.get("AUTO_MQTT_USER", "")
            password = os.environ.get("AUTO_MQTT_PASS", "")
            enabled = True
    elif host:
        enabled = True

    return {
        "enabled": enabled,
        "host": host,
        "port": port,
        "username": user,
        "password": password,
    }


def build_bridge_command(
    cam: dict[str, Any],
    options: dict[str, Any],
    mqtt: dict[str, Any],
    bridge_script: str = "/app/bridge.py",
) -> list[str]:
    require_token = "true" if bool(options.get("require_token_remote", True)) else "false"
    api_token = str(options.get("api_token") or "").strip()

    cmd = [
        sys.executable,
        "-u",
        bridge_script,
        "--host",
        "0.0.0.0",
        "--port",
        str(cam["http_port"]),
        "--data-dir",
        cam["data_dir"],
        "--tcp-port",
        str(cam["tcp_port"]),
        "--adb-port",
        str(cam["adb_port"]),
        "--require-token-remote",
        require_token,
        "--mqtt-enable",
        "true" if mqtt["enabled"] else "false",
        "--mqtt-topic",
        cam["mqtt_topic"],
        "--mqtt-node-id",
        cam["mqtt_node_id"],
        "--device-name",
        cam["name"],
    ]

    if cam["target"]:
        cmd.extend(["--target", cam["target"]])
    if api_token:
        cmd.extend(["--api-token", api_token])
    if mqtt["host"]:
        cmd.extend(["--mqtt-host", mqtt["host"], "--mqtt-port", str(mqtt["port"])])
    if mqtt["username"]:
        cmd.extend(["--mqtt-user", mqtt["username"]])
    if mqtt["password"]:
        cmd.extend(["--mqtt-pass", mqtt["password"]])

    return cmd


def _pipe_output(stream, prefix: str):
    try:
        for line in iter(stream.readline, ""):
            if not line:
                break
            sys.stdout.write(f"{prefix}{line}")
            sys.stdout.flush()
    except Exception:
        pass


def main() -> int:
    parser = argparse.ArgumentParser(description="IPC365 Add-on Multi-Camera Runner")
    parser.add_argument("--options", default="/data/options.json", help="Path to HA options.json")
    parser.add_argument("--data-root", default="/data", help="Root data directory")
    parser.add_argument("--bridge-script", default="/app/bridge.py", help="Path to bridge.py")
    args = parser.parse_args()

    options: dict[str, Any] = {}
    if os.path.isfile(args.options):
        with open(args.options, "r", encoding="utf-8") as fh:
            options = json.load(fh) or {}

    cameras = resolve_cameras(options, data_root=args.data_root)
    mqtt = resolve_mqtt_config(options)

    print("====================================================================", flush=True)
    print(f"[ADDON] IPC365 3-Lens Camera Bridge — {len(cameras)} camera(s) configurada(s)", flush=True)
    print(
        f"[ADDON] MQTT: {'ativo (' + mqtt['host'] + ':' + str(mqtt['port']) + ')' if mqtt['enabled'] else 'desativado'}",
        flush=True,
    )
    for idx, cam in enumerate(cameras, start=1):
        print(
            f"[ADDON] #{idx} '{cam['name']}' | alvo={cam['target'] or 'auto'} "
            f"| URL Integracao=http://127.0.0.1:{cam['http_port']} "
            f"| ADB=:{cam['adb_port']} | MQTT={cam['mqtt_topic']}",
            flush=True,
        )
    print("====================================================================", flush=True)

    # Single camera fast path: replace process directly so signals & logs pass straight through
    if len(cameras) == 1:
        os.makedirs(cameras[0]["data_dir"], exist_ok=True)
        cmd = build_bridge_command(cameras[0], options, mqtt, bridge_script=args.bridge_script)
        os.execv(sys.executable, cmd)

    # Multi-camera supervisor: run each camera in an isolated subprocess and restart on crash
    stop_event = threading.Event()
    procs: dict[str, subprocess.Popen] = {}
    procs_lock = threading.Lock()

    def handle_signal(signum, _frame):
        print(f"[ADDON] Sinal {signum} recebido, encerrando todas as cameras...", flush=True)
        stop_event.set()
        with procs_lock:
            for p in procs.values():
                try:
                    p.terminate()
                except Exception:
                    pass

    signal.signal(signal.SIGTERM, handle_signal)
    signal.signal(signal.SIGINT, handle_signal)

    def supervise(cam: dict[str, Any]):
        os.makedirs(cam["data_dir"], exist_ok=True)
        cmd = build_bridge_command(cam, options, mqtt, bridge_script=args.bridge_script)
        prefix = f"[{cam['name']}:{cam['http_port']}] "
        while not stop_event.is_set():
            print(f"{prefix}Iniciando processo bridge...", flush=True)
            proc = subprocess.Popen(
                cmd,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                bufsize=1,
            )
            with procs_lock:
                procs[cam["slug"]] = proc
            t_out = threading.Thread(target=_pipe_output, args=(proc.stdout, prefix), daemon=True)
            t_out.start()
            rc = proc.wait()
            t_out.join(timeout=1.0)
            if stop_event.is_set():
                break
            print(f"{prefix}Processo encerrou (exit={rc}). Reiniciando em 3s...", flush=True)
            stop_event.wait(3.0)

    threads = []
    for cam in cameras:
        t = threading.Thread(target=supervise, args=(cam,), daemon=False)
        t.start()
        threads.append(t)
        time.sleep(0.3)

    while not stop_event.is_set():
        stop_event.wait(1.0)

    with procs_lock:
        for p in procs.values():
            try:
                p.wait(timeout=5.0)
            except Exception:
                try:
                    p.kill()
                except Exception:
                    pass

    for t in threads:
        t.join(timeout=3.0)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
