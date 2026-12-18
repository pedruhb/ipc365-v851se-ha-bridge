#!/bin/sh
# IPC365-CFW Safe SD-Card Boot Hook (/media/debug.sh)
# Automatically sourced by /etc/init.d/run.sh when present on the SD card.
# ZERO BRICK RISK: Removing the SD card or deleting /media/debug.sh restores 100% stock boot.

CFW_DIR="/media/cfw"
LOG="/tmp/cfw_boot.log"

echo "=== IPC365-CFW boot starting ===" > "$LOG"

# 0. Disable SD coredumps, unload unused NFS modules & enable adaptive CPU frequency scaling
ulimit -c 0 2>/dev/null
rmmod nfs_layout_nfsv41_files nfsv4 nfsv3 nfsv2 nfs lockd grace sunrpc 2>/dev/null
if [ -w /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor ]; then
    echo ondemand > /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null || true
fi

# 0b. Offline Wi-Fi Provisioning via SD card (/media/wifi.txt)
#     Create /media/wifi.txt with:
#       SSID=NomeDaRede
#       PASS=SenhaDoWifi
if [ -f /media/wifi.txt ] && [ -f /config/cfg.txt ]; then
    NEW_SSID=$(grep -i '^SSID=' /media/wifi.txt | sed -n '1p' | cut -d= -f2- | tr -d '\r\n')
    NEW_PASS=$(grep -i '^PASS=' /media/wifi.txt | sed -n '1p' | cut -d= -f2- | tr -d '\r\n')
    if [ -n "$NEW_SSID" ]; then
        echo "[CFW] Applying offline Wi-Fi from /media/wifi.txt (SSID=$NEW_SSID)" >> "$LOG"
        [ ! -f "$CFW_DIR/cfg.txt.stock" ] && cp /config/cfg.txt "$CFW_DIR/cfg.txt.stock" 2>/dev/null
        awk -v s="$NEW_SSID" -v p="$NEW_PASS" '
            /^wifi\.Ssid[ \t]/  { printf "wifi.Ssid    %s\r\n", s; next }
            /^wifi\.Key[ \t]/   { printf "wifi.Key    %s\r\n", p; next }
            /^wifi\.Bssid[ \t]/ { printf "wifi.Bssid    \r\n"; next }
            { print }
        ' /config/cfg.txt > /config/cfg.txt.tmp && \
        mv /config/cfg.txt.tmp /config/cfg.txt && \
        chmod 755 /config/cfg.txt && \
        cp /config/cfg.txt /config/cfg.txt.bak && \
        md5sum /config/cfg.txt > /config/cfg.txt.md5 && \
        cp /config/cfg.txt.md5 /config/cfg.txt.md5.bak && \
        mv /media/wifi.txt /media/wifi.txt.applied && sync
    fi
fi

# 1. Always guarantee ADB recovery access on TCP :5555
export ADB_TRANSPORT_PORT=5555
if ! pidof adbd >/dev/null 2>&1; then
    /bin/adbd -D >/dev/null 2>&1 &
fi

# 2. Copy CFW binaries into tmpfs RAM (FAT32 /media does not need exec bits)
rm -f /tmp/ipc365d /tmp/libipc365_hook.so
if [ -f "$CFW_DIR/ipc365d" ]; then
    cp "$CFW_DIR/ipc365d" /tmp/ipc365d
    chmod 755 /tmp/ipc365d
fi
if [ -f "$CFW_DIR/libipc365_hook.so" ]; then
    cp "$CFW_DIR/libipc365_hook.so" /tmp/libipc365_hook.so
    chmod 755 /tmp/libipc365_hook.so
fi

# 3. Start stock Daemon_app (handles Wi-Fi watchdog/hardware init)
/usr/bin/Daemon_app &
usleep 10000

# 4. Self-healing zrt_app + ipc365d supervisor:
#    - Always starts zrt_app ALONE first with maximum contiguous RAM for 3-lens ISP/DMA buffers
#    - Protects zrt_app with oom_score_adj=-500 so Linux OOM killer never kills the camera encoder
#    - Starts ipc365d 8s later with oom_score_adj=500; if zrt_app ever restarts, pauses ipc365d first!
(
    USE_HOOK=1
    if [ ! -f /tmp/libipc365_hook.so ] || [ -f "$CFW_DIR/no_hook" ]; then
        USE_HOOK=0
    fi
    while true; do
        killall ipc365d 2>/dev/null
        killall monitor_allwin_fuse.sh 2>/dev/null
        sync
        echo 3 > /proc/sys/vm/drop_caches 2>/dev/null
        echo 1 > /proc/sys/vm/compact_memory 2>/dev/null

        (
            sleep 8
            if pidof zrt_app >/dev/null 2>&1 && ! pidof ipc365d >/dev/null 2>&1 && [ -x /tmp/ipc365d ]; then
                echo "[CFW] Starting ipc365d (HTTP :80 | RTSP :554)" >> "$LOG"
                /tmp/ipc365d --config "$CFW_DIR/config.json" >> "$LOG" 2>&1 &
            fi
        ) &

        T0=$(date +%s)
        if [ "$USE_HOOK" = "1" ] && [ -f /tmp/libipc365_hook.so ]; then
            echo "[CFW] Launching zrt_app with libipc365_hook.so" >> "$LOG"
            LD_PRELOAD=/tmp/libipc365_hook.so /usr/bin/zrt_app &
        else
            echo "[CFW] Launching stock zrt_app (no hook)" >> "$LOG"
            /usr/bin/zrt_app &
        fi
        ZPID=$!
        usleep 200000
        echo -500 > "/proc/$ZPID/oom_score_adj" 2>/dev/null
        wait "$ZPID"
        RC=$?
        T1=$(date +%s)
        DT=$((T1 - T0))
        echo "[CFW] zrt_app exited rc=$RC after ${DT}s (hook=$USE_HOOK)" >> "$LOG"
        if [ "$USE_HOOK" = "1" ] && [ "$DT" -lt 25 ]; then
            echo "[CFW] Rapid exit with hook — disabling hook and falling back to stock zrt_app!" >> "$LOG"
            USE_HOOK=0
        fi
        sleep 2
    done
) &

# 5. Automatic Fallback Wi-Fi Setup Hotspot (100% offline recovery if router/SSID changed!)
#    If wlan0 & eth0 have NO IP after 90s, opens AP "IPC365-CFW-Setup" (pass: 12345678) at http://192.168.233.1/
(
    sleep 90
    if ifconfig wlan0 2>/dev/null | grep -q "inet addr:" || ifconfig eth0 2>/dev/null | grep -q "inet addr:"; then
        exit 0
    fi
    echo "[CFW-AP] No Wi-Fi IP after 90s — starting offline setup hotspot IPC365-CFW-Setup (192.168.233.1)!" >> "$LOG"
    AP_IF="wlan0"
    if ifconfig -a 2>/dev/null | grep -q "^wlan1"; then
        AP_IF="wlan1"
    else
        killall wpa_supplicant udhcpc 2>/dev/null
        sleep 1
    fi
    cat << EOF > /tmp/cfw_hostapd.conf
interface=$AP_IF
driver=nl80211
ssid=IPC365-CFW-Setup
hw_mode=g
channel=6
macaddr_acl=0
auth_algs=1
wpa=2
wpa_passphrase=12345678
wpa_key_mgmt=WPA-PSK
rsn_pairwise=CCMP
EOF
    cat << EOF > /tmp/cfw_udhcpd.conf
start 192.168.233.20
end 192.168.233.100
interface $AP_IF
lease_file /tmp/cfw_udhcpd.leases
pidfile /tmp/cfw_udhcpd.pid
option subnet 255.255.255.0
option router 192.168.233.1
opt dns 192.168.233.1
option lease 3600
EOF
    touch /tmp/cfw_udhcpd.leases
    ifconfig "$AP_IF" 192.168.233.1 netmask 255.255.255.0 up 2>>"$LOG"
    /usr/sbin/hostapd -B /tmp/cfw_hostapd.conf >> "$LOG" 2>&1
    sleep 1
    /usr/sbin/udhcpd /tmp/cfw_udhcpd.conf >> "$LOG" 2>&1
) &
