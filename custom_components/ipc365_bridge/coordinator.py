"""DataUpdateCoordinator for the IPC365 3-Lens Camera Bridge."""

from __future__ import annotations

from datetime import timedelta
import logging
from typing import Any

from homeassistant.config_entries import ConfigEntry
from homeassistant.core import HomeAssistant
from homeassistant.helpers.device_registry import DeviceInfo
from homeassistant.helpers.update_coordinator import DataUpdateCoordinator, UpdateFailed

from .api import IPC365BridgeClient, IPC365BridgeError
from .const import (
    CONF_DEVICE_NAME,
    CONF_SCAN_INTERVAL,
    DEFAULT_DEVICE_NAME,
    DEFAULT_PTZ_SPEED,
    DEFAULT_PTZ_STEPS,
    DEFAULT_SCAN_INTERVAL,
    DOMAIN,
)

_LOGGER = logging.getLogger(__name__)


class IPC365Coordinator(DataUpdateCoordinator[dict[str, Any]]):
    """Manages polling telemetry from the IPC365 Camera Bridge."""

    def __init__(
        self,
        hass: HomeAssistant,
        entry: ConfigEntry,
        client: IPC365BridgeClient,
    ) -> None:
        self.entry = entry
        self.client = client
        self.ptz_steps: int = DEFAULT_PTZ_STEPS
        self.ptz_speed: int = DEFAULT_PTZ_SPEED

        scan_interval = int(
            entry.options.get(
                CONF_SCAN_INTERVAL,
                entry.data.get(CONF_SCAN_INTERVAL, DEFAULT_SCAN_INTERVAL),
            )
        )

        super().__init__(
            hass,
            _LOGGER,
            name=f"{DOMAIN}_{entry.entry_id}",
            update_interval=timedelta(seconds=max(2, scan_interval)),
        )

    @property
    def device_name(self) -> str:
        """Return configured device name."""
        return str(
            self.entry.data.get(CONF_DEVICE_NAME)
            or self.entry.title
            or DEFAULT_DEVICE_NAME
        )

    @property
    def device_info(self) -> DeviceInfo:
        """Return shared DeviceInfo linking all cameras, controls, and sensors."""
        return DeviceInfo(
            identifiers={(DOMAIN, self.entry.entry_id)},
            name=self.device_name,
            manufacturer="Allwinner V851SE / Puwell IPC365",
            model="PC305-B10Y15 (3 Lentes)",
            sw_version="camera-bridge-tcp9000",
            configuration_url=self.client.base_url,
        )

    async def _async_update_data(self) -> dict[str, Any]:
        try:
            return await self.client.async_get_sensors()
        except IPC365BridgeError as err:
            raise UpdateFailed(str(err)) from err
