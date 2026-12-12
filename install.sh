#!/bin/sh
# Starts sysmon now and on every login, as your own user (no sudo): a systemd user service.
# Undo: systemctl --user disable --now sysmon && rm ~/.config/systemd/user/sysmon.service
set -e
NODE=$(command -v node) || { echo "node not found"; exit 1; }
HERE=$(cd "$(dirname "$0")" && pwd)
PORT=${SYSMON_PORT:-5199}
mkdir -p "$HOME/.config/systemd/user"
cat > "$HOME/.config/systemd/user/sysmon.service" <<EOF
[Unit]
Description=sysmon: CPU, RAM, temperatures and Docker on a web page
After=network-online.target

[Service]
ExecStart=$NODE $HERE/server.js
Environment=SYSMON_PORT=$PORT
Restart=on-failure
RestartSec=5
NoNewPrivileges=yes
# It needs very little: keep it that way.
MemoryMax=96M
Nice=10

[Install]
WantedBy=default.target
EOF
if systemctl cat sysmon 2>/dev/null | grep -q '^Description=sysmon: CPU'; then # made by hp-fans.sh; it runs as you, so stopping it needs no sudo
  PID=$(systemctl show -p MainPID --value sysmon)
  [ "$PID" -gt 0 ] && kill "$PID"
  echo "the system service starts again in a few seconds"
  exit
fi
systemctl --user daemon-reload
systemctl --user enable --now sysmon
# Keep it running after logout and before login (once; asks for your password if needed).
loginctl show-user "$USER" -p Linger 2>/dev/null | grep -q yes || loginctl enable-linger "$USER" 2>/dev/null || true
echo "sysmon is running on port $PORT. Open one of these on your phone:"
ip -4 -o addr show | awk '$2 !~ /^(lo|docker|br-|veth)/ {split($4, a, "/"); print "  http://" a[1] ":'"$PORT"'  (" $2 ")"}'
