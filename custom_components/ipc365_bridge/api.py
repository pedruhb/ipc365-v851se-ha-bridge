"""Async HTTP client for the IPC365 3-Lens Camera Bridge."""

from __future__ import annotations

import asyncio
from typing import Any
from urllib.parse import quote

import aiohttp


class IPC365BridgeError(Exception):
    """Base exception for bridge errors."""


class IPC365ConnectionError(IPC365BridgeError):
    """Raised when the bridge cannot be reached."""


class IPC365AuthError(IPC365BridgeError):
    """Raised when API token authentication fails."""


def normalize_base_url(url: str) -> str:
    """Normalize bridge base URL."""
    cleaned = (url or "").strip().rstrip("/")
    if cleaned and not cleaned.startswith(("http://", "https://")):
        cleaned = f"http://{cleaned}"
    return cleaned


class IPC365BridgeClient:
    """Client to communicate with the IPC365 Camera Bridge HTTP API."""

    def __init__(
        self,
        session: aiohttp.ClientSession,
        base_url: str,
        api_token: str = "",
    ) -> None:
        self._session = session
        self.base_url = normalize_base_url(base_url)
        self.api_token = (api_token or "").strip()

    def auth_headers(self) -> dict[str, str]:
        """Return Authorization header dict if an API token is configured."""
        if self.api_token:
            return {"Authorization": f"Bearer {self.api_token}"}
        return {}

    def _headers(self) -> dict[str, str]:
        return self.auth_headers()

    def stream_url(self, cam_idx: int) -> str:
        """Return the live MPEG-TS stream URL for a camera lens."""
        url = f"{self.base_url}/stream/cam{cam_idx}.ts"
        if self.api_token:
            return f"{url}?token={quote(self.api_token, safe='')}"
        return url

    def mjpeg_url(self, cam_idx: int) -> str:
        """Return the live MJPEG stream URL for a camera lens."""
        return f"{self.base_url}/mjpeg/cam{cam_idx}"

    def snapshot_url(self, cam_idx: int) -> str:
        """Return the JPEG snapshot URL for a camera lens."""
        return f"{self.base_url}/snapshot/cam{cam_idx}.jpg"

    async def _request_json(
        self,
        method: str,
        path: str,
        payload: dict[str, Any] | None = None,
        timeout: float = 10.0,
    ) -> dict[str, Any]:
        url = f"{self.base_url}{path}"
        req_timeout = aiohttp.ClientTimeout(total=timeout)
        try:
            async with self._session.request(
                method,
                url,
                json=payload,
                headers=self._headers(),
                timeout=req_timeout,
            ) as resp:
                if resp.status in (401, 403):
                    raise IPC365AuthError(f"Authentication failed ({resp.status})")
                if resp.status >= 400:
                    text = await resp.text()
                    raise IPC365BridgeError(f"HTTP {resp.status}: {text[:200]}")
                return await resp.json(content_type=None)
        except IPC365BridgeError:
            raise
        except (aiohttp.ClientError, asyncio.TimeoutError, OSError) as err:
            raise IPC365ConnectionError(f"Error communicating with bridge: {err}") from err

    async def async_get_sensors(self) -> dict[str, Any]:
        """Fetch full camera telemetry and state."""
        return await self._request_json("GET", "/api/sensors", timeout=8.0)

    async def async_get_snapshot(self, cam_idx: int) -> bytes | None:
        """Fetch JPEG snapshot for cam0..2. Returns None if unavailable."""
        url = self.snapshot_url(cam_idx)
        req_timeout = aiohttp.ClientTimeout(total=6.0)
        try:
            async with self._session.get(
                url,
                headers=self._headers(),
                timeout=req_timeout,
            ) as resp:
                if resp.status == 200:
                    data = await resp.read()
                    return data if data else None
                return None
        except (aiohttp.ClientError, asyncio.TimeoutError, OSError):
            return None

    async def async_set_led(self, percent: float) -> dict[str, Any]:
        """Set white LED dimmer brightness (0..100)."""
        return await self._request_json("POST", "/api/led", {"percent": percent})

    async def async_set_ir(self, on: bool) -> dict[str, Any]:
        """Toggle infrared LED (GPIO 234)."""
        return await self._request_json("POST", "/api/ir", {"on": bool(on)})

    async def async_set_ircut(self, day: bool) -> dict[str, Any]:
        """Set mechanical IR-Cut filter (day=True -> color, day=False -> night/IR)."""
        return await self._request_json("POST", "/api/ircut", {"day": bool(day)})

    async def async_move_ptz(
        self,
        direction: str,
        steps: int = 200,
        speed: int = 4,
    ) -> dict[str, Any]:
        """Move PTZ stepper motor via SPI."""
        return await self._request_json(
            "POST",
            "/api/ptz",
            {"dir": direction, "steps": int(steps), "speed": int(speed)},
            timeout=12.0,
        )

    async def async_restart_app(self) -> dict[str, Any]:
        """Restart camera zrt_app process."""
        return await self._request_json("POST", "/api/camera/restart_app")

    async def async_reconnect_adb(self) -> dict[str, Any]:
        """Force ADB reconnect on the bridge."""
        return await self._request_json("POST", "/api/adb/reconnect", timeout=15.0)
