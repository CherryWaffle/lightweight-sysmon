#!/bin/sh
# For HP laptops whose fans always read 0: lets sysmon read the chip that runs them. Run once: sudo sh hp-fans.sh
# Undo: sudo systemctl disable --now sysmon && sudo rm /etc/systemd/system/sysmon.service && sh install.sh
set -e
cd "$(dirname "$0")"
HERE=$(pwd)
[ "$(id -u)" = 0 ] && [ -n "$SUDO_USER" ] && [ "$SUDO_USER" != root ] || { echo "run it from your own user, with sudo"; exit 1; }
grep -qx hp /sys/class/hwmon/*/name || { echo "this is not an HP laptop that needs it"; exit 1; }
# The same command as your own service: with sudo, node is often not found.
START=$(sed -n 's/^ExecStart=//p' "$(getent passwd "$SUDO_USER" | cut -d: -f6)/.config/systemd/user/sysmon.service" 2>/dev/null) || true
case $START in /*" $HERE/server.js") ;; *) echo "run sh install.sh first (without sudo)"; exit 1 ;; esac
if systemctl cat sysmon >/dev/null 2>&1 && ! systemctl cat sysmon | grep -q '^Description=sysmon: CPU'; then
  echo "another program already has a service called sysmon (Microsoft's Sysmon does): not replacing it"; exit 1
fi
# Keep your own service's settings: its port, and SYSMON_HOST if you limited who can open the page.
SET=$(systemctl --user -M "$SUDO_USER@" show -p Environment --value sysmon) || { echo "cannot read the settings of your own sysmon service"; exit 1; }
setting() { echo "$SET" | tr ' ' '\n' | sed -n "s/^$1=//p" | tail -n 1; }
PORT=$(setting SYSMON_PORT)
HOST=$(setting SYSMON_HOST)
case $HOST in ""|0.0.0.0|::) HOST=127.0.0.1 ;; *:*) HOST="[$HOST]" ;; esac
cat > /etc/systemd/system/sysmon.service <<EOF
[Unit]
Description=sysmon: CPU, RAM, temperatures and Docker on a web page
Wants=modprobe@ec_sys.service
After=modprobe@ec_sys.service sys-kernel-debug.mount network-online.target

[Service]
User=$SUDO_USER
ExecStart=$START
Environment=$SET
# systemd opens the fan chip, read-only, and hands it over: sysmon itself never has root. Without the chip it still starts.
OpenFile=/sys/kernel/debug/ec/ec0/io:fans:read-only,graceful
NoNewPrivileges=yes
Restart=always
RestartSec=2
# It needs very little: keep it that way.
MemoryMax=96M
Nice=10

[Install]
WantedBy=multi-user.target
EOF
systemctl daemon-reload
systemctl --user -M "$SUDO_USER@" disable --now sysmon 2>/dev/null || true # the old one uses the same port
systemctl enable sysmon
systemctl restart sysmon
sleep 2
echo "fans now, in RPM: $(curl -s "http://$HOST:${PORT:-5199}/api/stats" | grep -o '"rpm":[0-9]*' | cut -d: -f2 | tr '\n' ' ')"
