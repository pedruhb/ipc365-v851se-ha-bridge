"""Switch platform for IPC365 3-Lens Camera Bridge (Infrared LED GPIO 234)."""

from __future__ import annotations

from typing import Any

from homeassistant.components.switch import SwitchEntity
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
    """Set up the Infrared LED switch."""
    coordinator: IPC365Coordinator = hass.data[DOMAIN][entry.entry_id]
    async_add_entities([IPC365InfraredSwitch(coordinator)])


class IPC365InfraredSwitch(IPC365Entity, SwitchEntity):
    """Infrared LED (GPIO 234) switch entity."""

    _attr_name = "LED Infravermelho (IR)"
    _attr_icon = "mdi:led-on"

    def __init__(self, coordinator: IPC365Coordinator) -> None:
        super().__init__(coordinator, "ir_led")

    @property
    def is_on(self) -> bool:
        return bool((self.coordinator.data or {}).get("ir_led", False))

    async def async_turn_on(self, **kwargs: Any) -> None:
        await self.coordinator.client.async_set_ir(True)
        await self.coordinator.async_request_refresh()

    async def async_turn_off(self, **kwargs: Any) -> None:
        await self.coordinator.client.async_set_ir(False)
        await self.coordinator.async_request_refresh()
