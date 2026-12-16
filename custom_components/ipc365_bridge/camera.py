"""Camera platform for IPC365 3-Lens Camera Bridge."""

from __future__ import annotations

from typing import Any

import aiohttp
from aiohttp import web

from homeassistant.components.camera import Camera, CameraEntityFeature
from homeassistant.config_entries import ConfigEntry
from homeassistant.core import HomeAssistant, callback
from homeassistant.helpers.aiohttp_client import (
    async_aiohttp_proxy_web,
    async_get_clientsession,
)
from homeassistant.helpers.entity_platform import AddEntitiesCallback

from .const import (
    CONF_STREAM_MODE,
    DEFAULT_STREAM_MODE,
    DOMAIN,
    STREAM_MODE_MJPEG,
)
from .coordinator import IPC365Coordinator
from .entity import IPC365Entity

LENSES: tuple[tuple[int, str], ...] = (
    (0, "Lente Principal (PTZ)"),
    (1, "Lente 2"),
    (2, "Lente 3"),
)


async def async_setup_entry(
    hass: HomeAssistant,
    entry: ConfigEntry,
    async_add_entities: AddEntitiesCallback,
) -> None:
    """Set up the 3 IPC365 live camera lenses."""
    coordinator: IPC365Coordinator = hass.data[DOMAIN][entry.entry_id]
    async_add_entities(
        IPC365Camera(coordinator, cam_idx, label) for cam_idx, label in LENSES
    )


class IPC365Camera(IPC365Entity, Camera):
    """Representation of one live lens of the IPC365 3-lens camera."""

    _attr_frame_interval = 1.0
    _attr_brand = "Allwinner V851SE / Puwell IPC365"
    _attr_model = "PC305-B10Y15 (3 Lentes)"

    def __init__(
        self,
        coordinator: IPC365Coordinator,
        cam_idx: int,
        label: str,
    ) -> None:
        Camera.__init__(self)
        IPC365Entity.__init__(self, coordinator, f"cam{cam_idx}")
        self._cam_idx = cam_idx
        self._chan_key = f"cam{cam_idx}"
        self._attr_name = label
        self._stream_mode = str(
            coordinator.entry.options.get(
                CONF_STREAM_MODE,
                coordinator.entry.data.get(CONF_STREAM_MODE, DEFAULT_STREAM_MODE),
            )
        )
        self._attr_supported_features = (
            CameraEntityFeature(0)
            if self._stream_mode == STREAM_MODE_MJPEG
            else CameraEntityFeature.STREAM
        )
        self._sync_streaming_state()

    def _sync_streaming_state(self) -> None:
        data = self.coordinator.data or {}
        streams = data.get("streams") or {}
        streaming = str(streams.get("status", "")).startswith("streaming")
        self._attr_is_streaming = streaming

    @callback
    def _handle_coordinator_update(self) -> None:
        self._sync_streaming_state()
        super()._handle_coordinator_update()

    @property
    def use_stream_for_stills(self) -> bool:
        """Fall back to stream frames when host bridge does not have FFmpeg."""
        data = self.coordinator.data or {}
        return not bool(data.get("ffmpeg_available", True))

    @property
    def extra_state_attributes(self) -> dict[str, Any]:
        """Expose live stream stats for this lens."""
        data = self.coordinator.data or {}
        streams = data.get("streams") or {}
        ch = (streams.get("channels") or {}).get(self._chan_key) or {}
        return {
            "channel": self._chan_key,
            "transport": streams.get("transport", "none"),
            "fps": ch.get("fps", 0),
            "kbps": ch.get("kbps", 0),
            "keyframes": ch.get("keyframes", 0),
        }

    async def stream_source(self) -> str | None:
        """Return the live MPEG-TS stream URL consumed by HA stream / go2rtc."""
        if self._stream_mode == STREAM_MODE_MJPEG:
            return None
        return self.coordinator.client.stream_url(self._cam_idx)

    async def async_camera_image(
        self,
        width: int | None = None,
        height: int | None = None,
    ) -> bytes | None:
        """Return a JPEG snapshot from the latest H.264 keyframe."""
        return await self.coordinator.client.async_get_snapshot(self._cam_idx)

    async def handle_async_mjpeg_stream(
        self, request: web.Request
    ) -> web.StreamResponse | None:
        """Proxy live MJPEG stream from the bridge when FFmpeg is available."""
        data = self.coordinator.data or {}
        if not data.get("ffmpeg_available", False):
            return await super().handle_async_mjpeg_stream(request)

        websession = async_get_clientsession(self.hass)
        stream_coro = websession.get(
            self.coordinator.client.mjpeg_url(self._cam_idx),
            headers=self.coordinator.client.auth_headers(),
            timeout=aiohttp.ClientTimeout(total=None, sock_connect=10),
        )
        return await async_aiohttp_proxy_web(self.hass, request, stream_coro)
