"""Number platform for IPC365 3-Lens Camera Bridge (PTZ steps & speed)."""

from __future__ import annotations

from homeassistant.components.number import NumberEntity, NumberMode
from homeassistant.config_entries import ConfigEntry
from homeassistant.const import EntityCategory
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
    """Set up PTZ configuration numbers."""
    coordinator: IPC365Coordinator = hass.data[DOMAIN][entry.entry_id]
    async_add_entities(
        [
            IPC365PtzStepsNumber(coordinator),
            IPC365PtzSpeedNumber(coordinator),
        ]
    )


class IPC365PtzStepsNumber(IPC365Entity, NumberEntity):
    """Configurable PTZ step count per button press."""

    _attr_name = "PTZ Passos"
    _attr_icon = "mdi:ruler"
    _attr_entity_category = EntityCategory.CONFIG
    _attr_native_min_value = 50
    _attr_native_max_value = 1000
    _attr_native_step = 25
    _attr_mode = NumberMode.SLIDER

    def __init__(self, coordinator: IPC365Coordinator) -> None:
        super().__init__(coordinator, "ptz_steps")

    @property
    def native_value(self) -> float:
        return float(self.coordinator.ptz_steps)

    async def async_set_native_value(self, value: float) -> None:
        self.coordinator.ptz_steps = max(50, min(1000, int(round(value))))
        self.async_write_ha_state()


class IPC365PtzSpeedNumber(IPC365Entity, NumberEntity):
    """Configurable PTZ stepper speed (1..10)."""

    _attr_name = "PTZ Velocidade"
    _attr_icon = "mdi:speedometer"
    _attr_entity_category = EntityCategory.CONFIG
    _attr_native_min_value = 1
    _attr_native_max_value = 10
    _attr_native_step = 1
    _attr_mode = NumberMode.SLIDER

    def __init__(self, coordinator: IPC365Coordinator) -> None:
        super().__init__(coordinator, "ptz_speed")

    @property
    def native_value(self) -> float:
        return float(self.coordinator.ptz_speed)

    async def async_set_native_value(self, value: float) -> None:
        self.coordinator.ptz_speed = max(1, min(10, int(round(value))))
        self.async_write_ha_state()
