"""Button platform for IPC365 3-Lens Camera Bridge (PTZ & system actions)."""

from __future__ import annotations

from homeassistant.components.button import ButtonEntity
from homeassistant.config_entries import ConfigEntry
from homeassistant.const import EntityCategory
from homeassistant.core import HomeAssistant
from homeassistant.helpers.entity_platform import AddEntitiesCallback

from .const import DOMAIN
from .coordinator import IPC365Coordinator
from .entity import IPC365Entity

PTZ_BUTTONS: tuple[tuple[str, str, str, str], ...] = (
    ("ptz_up", "PTZ Cima", "mdi:arrow-up-bold", "up"),
    ("ptz_down", "PTZ Baixo", "mdi:arrow-down-bold", "down"),
    ("ptz_left", "PTZ Esquerda", "mdi:arrow-left-bold", "left"),
    ("ptz_right", "PTZ Direita", "mdi:arrow-right-bold", "right"),
    ("ptz_stop", "PTZ Parar", "mdi:stop-circle", "stop"),
)


async def async_setup_entry(
    hass: HomeAssistant,
    entry: ConfigEntry,
    async_add_entities: AddEntitiesCallback,
) -> None:
    """Set up PTZ and diagnostic system buttons."""
    coordinator: IPC365Coordinator = hass.data[DOMAIN][entry.entry_id]
    entities: list[ButtonEntity] = [
        IPC365PtzButton(coordinator, key, name, icon, direction)
        for key, name, icon, direction in PTZ_BUTTONS
    ]
    entities.extend(
        [
            IPC365SystemButton(
                coordinator,
                "restart_app",
                "Reiniciar zrt_app",
                "mdi:restart",
            ),
            IPC365SystemButton(
                coordinator,
                "reconnect_adb",
                "Reconectar ADB",
                "mdi:lan-connect",
            ),
        ]
    )
    async_add_entities(entities)


class IPC365PtzButton(IPC365Entity, ButtonEntity):
    """PTZ movement button."""

    def __init__(
        self,
        coordinator: IPC365Coordinator,
        key: str,
        name: str,
        icon: str,
        direction: str,
    ) -> None:
        super().__init__(coordinator, key)
        self._attr_name = name
        self._attr_icon = icon
        self._direction = direction

    async def async_press(self) -> None:
        await self.coordinator.client.async_move_ptz(
            self._direction,
            steps=self.coordinator.ptz_steps,
            speed=self.coordinator.ptz_speed,
        )


class IPC365SystemButton(IPC365Entity, ButtonEntity):
    """Diagnostic system action button."""

    _attr_entity_category = EntityCategory.DIAGNOSTIC

    def __init__(
        self,
        coordinator: IPC365Coordinator,
        action: str,
        name: str,
        icon: str,
    ) -> None:
        super().__init__(coordinator, action)
        self._action = action
        self._attr_name = name
        self._attr_icon = icon

    async def async_press(self) -> None:
        if self._action == "restart_app":
            await self.coordinator.client.async_restart_app()
        elif self._action == "reconnect_adb":
            await self.coordinator.client.async_reconnect_adb()
        await self.coordinator.async_request_refresh()
