"""Config flow for IPC365 3-Lens Camera Bridge."""

from __future__ import annotations

from typing import Any

import voluptuous as vol

from homeassistant import config_entries
from homeassistant.core import callback
from homeassistant.data_entry_flow import FlowResult
from homeassistant.helpers.aiohttp_client import async_get_clientsession

from .api import (
    IPC365AuthError,
    IPC365BridgeClient,
    IPC365BridgeError,
    IPC365ConnectionError,
    normalize_base_url,
)
from .const import (
    CONF_API_TOKEN,
    CONF_BASE_URL,
    CONF_DEVICE_NAME,
    CONF_SCAN_INTERVAL,
    CONF_STREAM_MODE,
    DEFAULT_BASE_URL,
    DEFAULT_DEVICE_NAME,
    DEFAULT_SCAN_INTERVAL,
    DEFAULT_STREAM_MODE,
    DOMAIN,
    STREAM_MODES,
)


class IPC365ConfigFlow(config_entries.ConfigFlow, domain=DOMAIN):
    """Handle a config flow for IPC365 3-Lens Camera Bridge."""

    VERSION = 1

    async def async_step_user(
        self, user_input: dict[str, Any] | None = None
    ) -> FlowResult:
        """Handle the initial step."""
        errors: dict[str, str] = {}

        if user_input is not None:
            base_url = normalize_base_url(user_input[CONF_BASE_URL])
            api_token = (user_input.get(CONF_API_TOKEN) or "").strip()
            device_name = (
                user_input.get(CONF_DEVICE_NAME) or DEFAULT_DEVICE_NAME
            ).strip()

            await self.async_set_unique_id(base_url.lower())
            self._abort_if_unique_id_configured()

            session = async_get_clientsession(self.hass)
            client = IPC365BridgeClient(session, base_url=base_url, api_token=api_token)
            try:
                await client.async_get_sensors()
            except IPC365AuthError:
                errors["base"] = "invalid_auth"
            except IPC365ConnectionError:
                errors["base"] = "cannot_connect"
            except IPC365BridgeError:
                errors["base"] = "cannot_connect"
            except Exception:  # noqa: BLE001
                errors["base"] = "unknown"
            else:
                return self.async_create_entry(
                    title=device_name,
                    data={
                        CONF_BASE_URL: base_url,
                        CONF_API_TOKEN: api_token,
                        CONF_DEVICE_NAME: device_name,
                    },
                )

        default_url = (
            user_input.get(CONF_BASE_URL, DEFAULT_BASE_URL)
            if user_input
            else DEFAULT_BASE_URL
        )
        default_token = user_input.get(CONF_API_TOKEN, "") if user_input else ""
        default_name = (
            user_input.get(CONF_DEVICE_NAME, DEFAULT_DEVICE_NAME)
            if user_input
            else DEFAULT_DEVICE_NAME
        )

        schema = vol.Schema(
            {
                vol.Required(CONF_BASE_URL, default=default_url): str,
                vol.Optional(CONF_API_TOKEN, default=default_token): str,
                vol.Required(CONF_DEVICE_NAME, default=default_name): str,
            }
        )

        return self.async_show_form(
            step_id="user",
            data_schema=schema,
            errors=errors,
        )

    @staticmethod
    @callback
    def async_get_options_flow(
        config_entry: config_entries.ConfigEntry,
    ) -> config_entries.OptionsFlow:
        """Return the options flow."""
        return IPC365OptionsFlow(config_entry)


class IPC365OptionsFlow(config_entries.OptionsFlow):
    """Handle options flow for IPC365 3-Lens Camera Bridge."""

    def __init__(self, config_entry: config_entries.ConfigEntry) -> None:
        self._entry = config_entry

    async def async_step_init(
        self, user_input: dict[str, Any] | None = None
    ) -> FlowResult:
        """Manage the options."""
        errors: dict[str, str] = {}

        if user_input is not None:
            api_token = (user_input.get(CONF_API_TOKEN) or "").strip()
            scan_interval = int(user_input.get(CONF_SCAN_INTERVAL, DEFAULT_SCAN_INTERVAL))
            stream_mode = str(user_input.get(CONF_STREAM_MODE, DEFAULT_STREAM_MODE))

            session = async_get_clientsession(self.hass)
            client = IPC365BridgeClient(
                session,
                base_url=self._entry.data[CONF_BASE_URL],
                api_token=api_token,
            )
            try:
                await client.async_get_sensors()
            except IPC365AuthError:
                errors["base"] = "invalid_auth"
            except IPC365BridgeError:
                errors["base"] = "cannot_connect"
            else:
                return self.async_create_entry(
                    title="",
                    data={
                        CONF_API_TOKEN: api_token,
                        CONF_SCAN_INTERVAL: scan_interval,
                        CONF_STREAM_MODE: stream_mode,
                    },
                )

        current_token = self._entry.options.get(
            CONF_API_TOKEN, self._entry.data.get(CONF_API_TOKEN, "")
        )
        current_interval = int(
            self._entry.options.get(
                CONF_SCAN_INTERVAL,
                self._entry.data.get(CONF_SCAN_INTERVAL, DEFAULT_SCAN_INTERVAL),
            )
        )
        current_stream_mode = str(
            self._entry.options.get(
                CONF_STREAM_MODE,
                self._entry.data.get(CONF_STREAM_MODE, DEFAULT_STREAM_MODE),
            )
        )

        schema = vol.Schema(
            {
                vol.Optional(CONF_API_TOKEN, default=current_token): str,
                vol.Required(CONF_STREAM_MODE, default=current_stream_mode): vol.In(
                    STREAM_MODES
                ),
                vol.Required(CONF_SCAN_INTERVAL, default=current_interval): vol.All(
                    vol.Coerce(int), vol.Range(min=2, max=60)
                ),
            }
        )

        return self.async_show_form(
            step_id="init",
            data_schema=schema,
            errors=errors,
        )
