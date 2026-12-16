"""Base entity for IPC365 3-Lens Camera Bridge."""

from __future__ import annotations

from homeassistant.helpers.device_registry import DeviceInfo
from homeassistant.helpers.update_coordinator import CoordinatorEntity

from .coordinator import IPC365Coordinator


class IPC365Entity(CoordinatorEntity[IPC365Coordinator]):
    """Common base class for IPC365 entities."""

    _attr_has_entity_name = True

    def __init__(self, coordinator: IPC365Coordinator, key: str) -> None:
        super().__init__(coordinator)
        self._attr_unique_id = f"{coordinator.entry.entry_id}_{key}"

    @property
    def device_info(self) -> DeviceInfo:
        return self.coordinator.device_info
