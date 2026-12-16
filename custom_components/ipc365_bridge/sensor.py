"""Sensor platform for IPC365 3-Lens Camera Bridge."""

from __future__ import annotations

from collections.abc import Callable
from dataclasses import dataclass
from typing import Any

from homeassistant.components.sensor import (
    SensorDeviceClass,
    SensorEntity,
    SensorEntityDescription,
    SensorStateClass,
)
from homeassistant.config_entries import ConfigEntry
from homeassistant.const import (
    PERCENTAGE,
    EntityCategory,
    UnitOfInformation,
    UnitOfTemperature,
    UnitOfTime,
)
from homeassistant.core import HomeAssistant
from homeassistant.helpers.entity_platform import AddEntitiesCallback

from .const import DOMAIN
from .coordinator import IPC365Coordinator
from .entity import IPC365Entity


def _max_temp(data: dict[str, Any]) -> float | None:
    temps = list((data.get("thermal_c") or {}).values())
    if not temps:
        return None
    try:
        return round(max(float(v) for v in temps), 1)
    except (TypeError, ValueError):
        return None


def _ram_avail_mb(data: dict[str, Any]) -> float | None:
    mem = data.get("memory_kb") or {}
    if "MemAvailable" not in mem:
        return None
    try:
        return round(float(mem["MemAvailable"]) / 1024.0, 1)
    except (TypeError, ValueError):
        return None


def _cpu_load_1m(data: dict[str, Any]) -> float | None:
    load = data.get("cpu_load") or []
    if not load:
        return None
    try:
        return float(load[0])
    except (TypeError, ValueError):
        return None


def _sd_used_pct(data: dict[str, Any]) -> int | None:
    sd = (data.get("storage") or {}).get("/media") or {}
    raw = sd.get("use_pct")
    if raw is None:
        return None
    try:
        return int(str(raw).replace("%", "").strip())
    except (TypeError, ValueError):
        return None


def _cam_fps(data: dict[str, Any], chan: str) -> float | None:
    chs = (data.get("streams") or {}).get("channels") or {}
    val = (chs.get(chan) or {}).get("fps")
    return float(val) if val is not None else 0.0


@dataclass(frozen=True, kw_only=True)
class IPC365SensorDescription(SensorEntityDescription):
    """Describes an IPC365 telemetry sensor."""

    value_fn: Callable[[dict[str, Any]], Any]


SENSORS: tuple[IPC365SensorDescription, ...] = (
    IPC365SensorDescription(
        key="ldr",
        name="Luminosidade LDR",
        icon="mdi:brightness-6",
        native_unit_of_measurement="raw",
        state_class=SensorStateClass.MEASUREMENT,
        value_fn=lambda d: (d.get("ldr") or {}).get("raw"),
    ),
    IPC365SensorDescription(
        key="temp_soc",
        name="Temperatura SoC",
        device_class=SensorDeviceClass.TEMPERATURE,
        native_unit_of_measurement=UnitOfTemperature.CELSIUS,
        state_class=SensorStateClass.MEASUREMENT,
        entity_category=EntityCategory.DIAGNOSTIC,
        value_fn=_max_temp,
    ),
    IPC365SensorDescription(
        key="ram_avail",
        name="RAM Disponível",
        icon="mdi:memory",
        native_unit_of_measurement=UnitOfInformation.MEGABYTES,
        state_class=SensorStateClass.MEASUREMENT,
        entity_category=EntityCategory.DIAGNOSTIC,
        value_fn=_ram_avail_mb,
    ),
    IPC365SensorDescription(
        key="ram_used_pct",
        name="Uso de RAM",
        icon="mdi:memory",
        native_unit_of_measurement=PERCENTAGE,
        state_class=SensorStateClass.MEASUREMENT,
        entity_category=EntityCategory.DIAGNOSTIC,
        value_fn=lambda d: (d.get("memory_kb") or {}).get("UsedPercent"),
    ),
    IPC365SensorDescription(
        key="cpu_load",
        name="CPU Load (1m)",
        icon="mdi:cpu-32-bit",
        state_class=SensorStateClass.MEASUREMENT,
        entity_category=EntityCategory.DIAGNOSTIC,
        value_fn=_cpu_load_1m,
    ),
    IPC365SensorDescription(
        key="sd_used_pct",
        name="Cartão SD Usado",
        icon="mdi:micro-sd",
        native_unit_of_measurement=PERCENTAGE,
        state_class=SensorStateClass.MEASUREMENT,
        entity_category=EntityCategory.DIAGNOSTIC,
        value_fn=_sd_used_pct,
    ),
    IPC365SensorDescription(
        key="fps_cam0",
        name="FPS Câmera 0 (PTZ)",
        icon="mdi:cctv",
        native_unit_of_measurement="fps",
        state_class=SensorStateClass.MEASUREMENT,
        entity_category=EntityCategory.DIAGNOSTIC,
        value_fn=lambda d: _cam_fps(d, "cam0"),
    ),
    IPC365SensorDescription(
        key="fps_cam1",
        name="FPS Câmera 1",
        icon="mdi:cctv",
        native_unit_of_measurement="fps",
        state_class=SensorStateClass.MEASUREMENT,
        entity_category=EntityCategory.DIAGNOSTIC,
        value_fn=lambda d: _cam_fps(d, "cam1"),
    ),
    IPC365SensorDescription(
        key="fps_cam2",
        name="FPS Câmera 2",
        icon="mdi:cctv",
        native_unit_of_measurement="fps",
        state_class=SensorStateClass.MEASUREMENT,
        entity_category=EntityCategory.DIAGNOSTIC,
        value_fn=lambda d: _cam_fps(d, "cam2"),
    ),
    IPC365SensorDescription(
        key="transport",
        name="Transporte de Vídeo",
        icon="mdi:lan",
        entity_category=EntityCategory.DIAGNOSTIC,
        value_fn=lambda d: (d.get("streams") or {}).get("transport", "none"),
    ),
    IPC365SensorDescription(
        key="uptime_s",
        name="Uptime Câmera",
        icon="mdi:clock-outline",
        device_class=SensorDeviceClass.DURATION,
        native_unit_of_measurement=UnitOfTime.SECONDS,
        entity_category=EntityCategory.DIAGNOSTIC,
        value_fn=lambda d: d.get("uptime_s"),
    ),
    IPC365SensorDescription(
        key="last_motion_event",
        name="Último Evento Movimento",
        icon="mdi:motion-sensor",
        entity_category=EntityCategory.DIAGNOSTIC,
        value_fn=lambda d: str(((d.get("motion") or {}).get("last_event") or "nenhum"))[:100],
    ),
)


async def async_setup_entry(
    hass: HomeAssistant,
    entry: ConfigEntry,
    async_add_entities: AddEntitiesCallback,
) -> None:
    """Set up IPC365 telemetry sensors."""
    coordinator: IPC365Coordinator = hass.data[DOMAIN][entry.entry_id]
    async_add_entities(
        IPC365Sensor(coordinator, description) for description in SENSORS
    )


class IPC365Sensor(IPC365Entity, SensorEntity):
    """Telemetry sensor for the IPC365 camera."""

    entity_description: IPC365SensorDescription

    def __init__(
        self,
        coordinator: IPC365Coordinator,
        description: IPC365SensorDescription,
    ) -> None:
        super().__init__(coordinator, description.key)
        self.entity_description = description

    @property
    def native_value(self) -> Any:
        return self.entity_description.value_fn(self.coordinator.data or {})
