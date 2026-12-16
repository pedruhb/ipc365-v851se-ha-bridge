ARG BUILD_FROM=ghcr.io/home-assistant/amd64-base-debian:bookworm
FROM ${BUILD_FROM}

RUN apt-get update && apt-get install -y --no-install-recommends \
    python3 \
    adb \
    ffmpeg \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app
COPY bridge.py ts_muxer.py ha_mqtt.py addon_runner.py index.html /app/
COPY camera_agent/cam_tcp_stream /app/camera_agent/cam_tcp_stream
COPY run.sh /run.sh

RUN chmod +x /run.sh /app/addon_runner.py /app/camera_agent/cam_tcp_stream

CMD [ "/run.sh" ]
