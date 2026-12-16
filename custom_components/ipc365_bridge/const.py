"""Constants for the IPC365 3-Lens Camera Bridge integration."""

from homeassistant.const import Platform

DOMAIN = "ipc365_bridge"

CONF_BASE_URL = "base_url"
CONF_API_TOKEN = "api_token"
CONF_DEVICE_NAME = "device_name"
CONF_SCAN_INTERVAL = "scan_interval"
CONF_STREAM_MODE = "stream_mode"

STREAM_MODE_MPEGTS = "mpegts"
STREAM_MODE_MJPEG = "mjpeg"
STREAM_MODES = [STREAM_MODE_MPEGTS, STREAM_MODE_MJPEG]

DEFAULT_BASE_URL = "http://127.0.0.1:8088"
DEFAULT_DEVICE_NAME = "Câmera 3 Lentes IPC365"
DEFAULT_SCAN_INTERVAL = 5
DEFAULT_STREAM_MODE = STREAM_MODE_MPEGTS

DEFAULT_PTZ_STEPS = 200
DEFAULT_PTZ_SPEED = 4

IRCUT_DAY = "Dia (Colorido)"
IRCUT_NIGHT = "Noite (IR)"
IRCUT_OPTIONS = [IRCUT_DAY, IRCUT_NIGHT]

PLATFORMS: list[Platform] = [
    Platform.CAMERA,
    Platform.LIGHT,
    Platform.SWITCH,
    Platform.SELECT,
    Platform.NUMBER,
    Platform.BUTTON,
    Platform.SENSOR,
    Platform.BINARY_SENSOR,
]
