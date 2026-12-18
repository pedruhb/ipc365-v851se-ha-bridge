#!/bin/sh
set -e
apk add --no-cache gcc musl-dev mbedtls-dev mbedtls-static
cd /src
mkdir -p /src/out

echo "=== [1/2] Compiling ipc365d v1.0.0 (ARMv7 musl 1.1.24 + static mbedTLS GitHub OTA) ==="
gcc -O2 -Wall -Wextra -ffunction-sections -fdata-sections -march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard \
    -pthread \
    ipc365d.c stream_hub.c hw_control.c rtsp_server.c http_server.c mp4_muxer.c onvif_server.c audio_out.c mqtt_client.c github_ota.c \
    -Wl,--gc-sections -Wl,-Bstatic -lmbedtls -lmbedx509 -lmbedcrypto -Wl,-Bdynamic -ldl -lm -o /src/out/ipc365d
strip /src/out/ipc365d

echo "=== [2/2] Compiling libipc365_hook.so (shared ARMv7 musl 1.1.24) ==="
gcc -O2 -Wall -Wextra -march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard \
    -shared -fPIC -pthread \
    libipc365_hook.c -ldl \
    -o /src/out/libipc365_hook.so
strip /src/out/libipc365_hook.so

echo "=== Build Summary ==="
ls -lh /src/out/ipc365d /src/out/libipc365_hook.so
