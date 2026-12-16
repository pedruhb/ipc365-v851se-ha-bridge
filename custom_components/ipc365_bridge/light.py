"""Light platform for IPC365 3-Lens Camera Bridge (White LED PWM9)."""

from __future__ import annotations

from typing import Any

from homeassistant.components.light import ATTR_BRIGHTNESS, ColorMode, LightEntity
from homeassistant.config_entries import ConfigEntry
from homeassistant.core import HomeAssistant
from homeassistant.helpers.entity_platform import AddEntitiesCallback

from .const import DOMAIN
from .coordinator import IPC365Coordinator
from .entity import IPC365Entity


async def async_setup_entry(
    hass: HomeAssistant,
    entry: ConfigEntry,
    async_add_entities: AddEntitiesCallback,
) -> None:
    """Set up the White LED light entity."""
    coordinator: IPC365Coordinator = hass.data[DOMAIN][entry.entry_id]
    async_add_entities([IPC365WhiteLedLight(coordinator)])


class IPC365WhiteLedLight(IPC365Entity, LightEntity):
    """Dimmable White LED (PWM9) light entity."""

    _attr_name = "LED Branco"
    _attr_icon = "mdi:spotlight-beam"
    _attr_color_mode = ColorMode.BRIGHTNESS
    _attr_supported_color_modes = {ColorMode.BRIGHTNESS}

    def __init__(self, coordinator: IPC365Coordinator) -> None:
        super().__init__(coordinator, "white_led")

    def _percent(self) -> float:
        pwm = (self.coordinator.data or {}).get("pwm9_white_led") or {}
        try:
            return float(pwm.get("percent", 0) or 0)
        except (TypeError, ValueError):
            return 0.0

    @property
    def is_on(self) -> bool:
        return self._percent() > 0.0

    @property
    def brightness(self) -> int:
        pct = max(0.0, min(100.0, self._percent()))
        return int(round((pct / 100.0) * 255))

    async def async_turn_on(self, **kwargs: Any) -> None:
        if ATTR_BRIGHTNESS in kwargs:
            brightness = int(kwargs[ATTR_BRIGHTNESS])
            pct = max(1, min(100, int(round((brightness / 255.0) * 100))))
        else:
            pct = 100
        await self.coordinator.client.async_set_led(pct)
        await self.coordinator.async_request_refresh()

    async def async_turn_off(self, **kwargs: Any) -> None:
        await self.coordinator.client.async_set_led(0)
        await self.coordinator.async_request_refresh()
