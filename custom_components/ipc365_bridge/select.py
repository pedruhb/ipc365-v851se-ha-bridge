"""Select platform for IPC365 3-Lens Camera Bridge (IR-Cut filter)."""

from __future__ import annotations

from homeassistant.components.select import SelectEntity
from homeassistant.config_entries import ConfigEntry
from homeassistant.core import HomeAssistant
from homeassistant.helpers.entity_platform import AddEntitiesCallback

from .const import DOMAIN, IRCUT_DAY, IRCUT_NIGHT, IRCUT_OPTIONS
from .coordinator import IPC365Coordinator
from .entity import IPC365Entity


async def async_setup_entry(
    hass: HomeAssistant,
    entry: ConfigEntry,
    async_add_entities: AddEntitiesCallback,
) -> None:
    """Set up the IR-Cut filter select entity."""
    coordinator: IPC365Coordinator = hass.data[DOMAIN][entry.entry_id]
    async_add_entities([IPC365IrCutSelect(coordinator)])


class IPC365IrCutSelect(IPC365Entity, SelectEntity):
    """IR-Cut mechanical filter selector (Day/Night)."""

    _attr_name = "Filtro IR-Cut"
    _attr_icon = "mdi:theme-light-dark"
    _attr_options = IRCUT_OPTIONS

    def __init__(self, coordinator: IPC365Coordinator) -> None:
        super().__init__(coordinator, "ircut")

    @property
    def current_option(self) -> str:
        ircut = (self.coordinator.data or {}).get("ircut") or {}
        return IRCUT_DAY if ircut.get("gpio130") == 1 else IRCUT_NIGHT

    async def async_select_option(self, option: str) -> None:
        is_day = option == IRCUT_DAY
        await self.coordinator.client.async_set_ircut(day=is_day)
        await self.coordinator.async_request_refresh()
