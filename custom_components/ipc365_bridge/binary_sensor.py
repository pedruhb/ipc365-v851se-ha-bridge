"""Binary sensor platform for IPC365 3-Lens Camera Bridge."""

from __future__ import annotations

from collections.abc import Callable
from dataclasses import dataclass
from typing import Any

from homeassistant.components.binary_sensor import (
    BinarySensorDeviceClass,
    BinarySensorEntity,
    BinarySensorEntityDescription,
)
from homeassistant.config_entries import ConfigEntry
from homeassistant.core import HomeAssistant
from homeassistant.helpers.entity_platform import AddEntitiesCallback

from .const import DOMAIN
from .coordinator import IPC365Coordinator
from .entity import IPC365Entity


def _is_dark(data: dict[str, Any]) -> bool:
    raw = (data.get("ldr") or {}).get("raw")
    return raw is not None and raw < 900


@dataclass(frozen=True, kw_only=True)
class IPC365BinarySensorDescription(BinarySensorEntityDescription):
    """Describes an IPC365 binary sensor."""

    is_on_fn: Callable[[dict[str, Any]], bool]


BINARY_SENSORS: tuple[IPC365BinarySensorDescription, ...] = (
    IPC365BinarySensorDescription(
        key="online",
        name="Câmera Conectada (ADB)",
        device_class=BinarySensorDeviceClass.CONNECTIVITY,
        is_on_fn=lambda d: bool(d.get("connected", False)),
    ),
    IPC365BinarySensorDescription(
        key="stream_active",
        name="Stream de Vídeo Ativo",
        device_class=BinarySensorDeviceClass.RUNNING,
        is_on_fn=lambda d: str((d.get("streams") or {}).get("status", "")).startswith(
            "streaming"
        ),
    ),
    IPC365BinarySensorDescription(
        key="night_mode",
        name="Ambiente Escuro (LDR)",
        icon="mdi:weather-night",
        is_on_fn=_is_dark,
    ),
    IPC365BinarySensorDescription(
        key="motion",
        name="Movimento / Alarme (zrt_app)",
        device_class=BinarySensorDeviceClass.MOTION,
        is_on_fn=lambda d: bool((d.get("motion") or {}).get("detected", False)),
    ),
)


async def async_setup_entry(
    hass: HomeAssistant,
    entry: ConfigEntry,
    async_add_entities: AddEntitiesCallback,
) -> None:
    """Set up IPC365 binary sensors."""
    coordinator: IPC365Coordinator = hass.data[DOMAIN][entry.entry_id]
    async_add_entities(
        IPC365BinarySensor(coordinator, description) for description in BINARY_SENSORS
    )


class IPC365BinarySensor(IPC365Entity, BinarySensorEntity):
    """Binary sensor for the IPC365 camera."""

    entity_description: IPC365BinarySensorDescription

    def __init__(
        self,
        coordinator: IPC365Coordinator,
        description: IPC365BinarySensorDescription,
    ) -> None:
        super().__init__(coordinator, description.key)
        self.entity_description = description

    @property
    def is_on(self) -> bool:
        return self.entity_description.is_on_fn(self.coordinator.data or {})
