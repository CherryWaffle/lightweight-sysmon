#!/bin/sh
# For HP laptops whose fans always read 0: lets sysmon read the chip that runs them. Run once: sudo sh hp-fans.sh
# Undo: sudo systemctl disable --now sysmon && sudo rm /etc/systemd/system/sysmon.service && sh install.sh
set -e
cd "$(dirname "$0")"
HERE=$(pwd)
[ "$(id -u)" = 0 ] && [ -n "$SUDO_USER" ] && [ "$SUDO_USER" != root ] || { echo "run it from your own user, with sudo"; exit 1; }
grep -qx hp /sys/class/hwmon/*/name || { echo "this is not an HP laptop that needs it"; exit 1; }
[ -x sysmon ] || { echo "run sh install.sh first (without sudo)"; exit 1; }
PORT=${SYSMON_PORT:-5199}
cat > /etc/systemd/system/sysmon.service <<EOF
[Unit]
Description=sysmon: CPU, RAM, temperatures and Docker on a web page
Wants=modprobe@ec_sys.service
After=modprobe@ec_sys.service sys-kernel-debug.mount network-online.target

[Service]
User=$SUDO_USER
ExecStart=$HERE/sysmon
Environment=SYSMON_PORT=$PORT
# systemd opens the fan chip, read-only, and hands it over: sysmon itself never has root. Without the chip it still starts.
OpenFile=/sys/kernel/debug/ec/ec0/io:fans:read-only,graceful
NoNewPrivileges=yes
Restart=always
RestartSec=2
# It needs very little: keep it that way.
MemoryMax=16M
Nice=10

[Install]
WantedBy=multi-user.target
EOF
systemctl daemon-reload
systemctl --user -M "$SUDO_USER@" disable --now sysmon 2>/dev/null || true # the old one uses the same port
systemctl enable sysmon
systemctl restart sysmon
sleep 2
echo "fans now, in RPM: $(curl -s "http://127.0.0.1:$PORT/api/stats" | grep -o '"rpm":[0-9]*' | cut -d: -f2 | tr '\n' ' ')"
