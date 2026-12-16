#!/usr/bin/with-contenv bashio
# shellcheck shell=bash
set -e

MQTT_AUTO="$(bashio::config 'mqtt_auto' 'true')"
MQTT_HOST="$(bashio::config 'mqtt_host' '')"

if [ "${MQTT_AUTO}" = "true" ] && [ -z "${MQTT_HOST}" ]; then
    if bashio::services.available "mqtt"; then
        export AUTO_MQTT_HOST="$(bashio::services mqtt 'host')"
        export AUTO_MQTT_PORT="$(bashio::services mqtt 'port')"
        export AUTO_MQTT_USER="$(bashio::services mqtt 'username')"
        export AUTO_MQTT_PASS="$(bashio::services mqtt 'password')"
        bashio::log.info "Mosquitto MQTT detectado automaticamente via Supervisor (${AUTO_MQTT_HOST}:${AUTO_MQTT_PORT})"
    else
        bashio::log.warning "Servico MQTT do Supervisor nao encontrado. Configure mqtt_host manualmente, instale o Mosquitto ou use a Integracao Nativa."
    fi
fi

exec python3 -u /app/addon_runner.py --options /data/options.json --data-root /data --bridge-script /app/bridge.py
