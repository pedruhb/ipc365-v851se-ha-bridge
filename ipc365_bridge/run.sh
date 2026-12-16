#!/usr/bin/with-contenv bashio
# shellcheck shell=bash
set -e

CAMERA_TARGET="$(bashio::config 'camera_target' '')"
HTTP_PORT="$(bashio::config 'http_port' '8088')"
TCP_PORT="$(bashio::config 'tcp_port' '9000')"
REQUIRE_TOKEN="$(bashio::config 'require_token_remote' 'true')"
API_TOKEN="$(bashio::config 'api_token' '')"
MQTT_AUTO="$(bashio::config 'mqtt_auto' 'true')"
MQTT_HOST="$(bashio::config 'mqtt_host' '')"
MQTT_PORT="$(bashio::config 'mqtt_port' '1883')"
MQTT_USER="$(bashio::config 'mqtt_username' '')"
MQTT_PASS="$(bashio::config 'mqtt_password' '')"
MQTT_TOPIC="$(bashio::config 'mqtt_base_topic' 'ipc365_cam')"
DEVICE_NAME="$(bashio::config 'device_name' 'Câmera 3 Lentes IPC365')"
MQTT_ENABLED="false"

if [ "${MQTT_AUTO}" = "true" ] && [ -z "${MQTT_HOST}" ]; then
    if bashio::services.available "mqtt"; then
        MQTT_HOST="$(bashio::services mqtt 'host')"
        MQTT_PORT="$(bashio::services mqtt 'port')"
        MQTT_USER="$(bashio::services mqtt 'username')"
        MQTT_PASS="$(bashio::services mqtt 'password')"
        MQTT_ENABLED="true"
        bashio::log.info "Mosquitto MQTT detectado automaticamente via Supervisor (${MQTT_HOST}:${MQTT_PORT})"
    else
        bashio::log.warning "Servico MQTT do Supervisor nao encontrado. Configure mqtt_host manualmente ou instale o add-on Mosquitto."
    fi
elif [ -n "${MQTT_HOST}" ]; then
    MQTT_ENABLED="true"
fi

bashio::log.info "Iniciando IPC365 3-Lens Camera Bridge (target=${CAMERA_TARGET:-auto}, HTTP=:${HTTP_PORT}, TCP=:${TCP_PORT}, MQTT=${MQTT_ENABLED})"

ARGS=(
    /app/bridge.py
    --host 0.0.0.0
    --port "${HTTP_PORT}"
    --data-dir /data
    --tcp-port "${TCP_PORT}"
    --require-token-remote "${REQUIRE_TOKEN}"
    --mqtt-enable "${MQTT_ENABLED}"
    --mqtt-topic "${MQTT_TOPIC}"
    --device-name "${DEVICE_NAME}"
)

if [ -n "${CAMERA_TARGET}" ]; then
    ARGS+=(--target "${CAMERA_TARGET}")
fi
if [ -n "${API_TOKEN}" ]; then
    ARGS+=(--api-token "${API_TOKEN}")
fi
if [ -n "${MQTT_HOST}" ]; then
    ARGS+=(--mqtt-host "${MQTT_HOST}" --mqtt-port "${MQTT_PORT}")
fi
if [ -n "${MQTT_USER}" ]; then
    ARGS+=(--mqtt-user "${MQTT_USER}")
fi
if [ -n "${MQTT_PASS}" ]; then
    ARGS+=(--mqtt-pass "${MQTT_PASS}")
fi

exec python3 "${ARGS[@]}"
