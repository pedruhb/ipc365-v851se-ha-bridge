FROM python:3.12-slim

RUN apt-get update && apt-get install -y --no-install-recommends \
    android-tools-adb \
    ffmpeg \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app
COPY ipc365_bridge/bridge.py ipc365_bridge/ts_muxer.py ipc365_bridge/ha_mqtt.py ipc365_bridge/index.html /app/
COPY ipc365_bridge/camera_agent/cam_tcp_stream /app/camera_agent/cam_tcp_stream
RUN chmod +x /app/camera_agent/cam_tcp_stream

EXPOSE 8088
ENV CAMERA_ADB=""

CMD ["python3", "/app/bridge.py", "--host", "0.0.0.0", "--port", "8088", "--data-dir", "/data"]
