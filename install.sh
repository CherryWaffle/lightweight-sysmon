#!/bin/sh
# Builds sysmon and starts it now and on every login, as your own user (no sudo): a systemd user service, or on macOS
# a launchd agent.
# Undo: systemctl --user disable --now sysmon && rm ~/.config/systemd/user/sysmon.service
# Undo on macOS: launchctl bootout gui/$(id -u)/sysmon && rm ~/Library/LaunchAgents/sysmon.plist
set -e
cd "$(dirname "$0")"
HERE=$(pwd)
CC=${CC:-cc}
PORT=${SYSMON_PORT:-5199}
if [ "$(uname)" = Darwin ]; then
  command -v "${CC%% *}" >/dev/null || { echo "no C compiler found: run xcode-select --install"; exit 1; }
  $CC -Os -o sysmon sysmon.c -framework IOKit -framework CoreFoundation
  PLIST="$HOME/Library/LaunchAgents/sysmon.plist"
  mkdir -p "$HOME/Library/LaunchAgents"
  cat > "$PLIST" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key><string>sysmon</string>
  <key>ProgramArguments</key><array><string>$HERE/sysmon</string></array>
  <key>EnvironmentVariables</key><dict><key>SYSMON_PORT</key><string>$PORT</string></dict>
  <key>RunAtLoad</key><true/>
  <key>KeepAlive</key><true/>
  <!-- It needs very little: macOS gives it a low priority. -->
  <key>ProcessType</key><string>Background</string>
</dict>
</plist>
EOF
  launchctl bootout "gui/$(id -u)/sysmon" 2>/dev/null || true # an older one
  launchctl bootstrap "gui/$(id -u)" "$PLIST"
  echo "sysmon is running on port $PORT. Open one of these on your phone:"
  ifconfig | awk '/^[a-z]/ {card = $1; sub(/:$/, "", card)} /inet / && card ~ /^en/ {print "  http://" $2 ":'"$PORT"'  (" card ")"}'
  exit
fi
command -v "${CC%% *}" >/dev/null || { echo "no C compiler found: install gcc"; exit 1; }
$CC -Os -s -o sysmon sysmon.c
if systemctl cat sysmon 2>/dev/null | grep -q '^Description=sysmon: CPU'; then # made by hp-fans.sh; it runs as you, so stopping it needs no sudo
  PID=$(systemctl show -p MainPID --value sysmon)
  [ "$PID" -gt 0 ] && kill "$PID"
  echo "built; the system service starts the new one in a few seconds"
  exit
fi
mkdir -p "$HOME/.config/systemd/user"
cat > "$HOME/.config/systemd/user/sysmon.service" <<EOF
[Unit]
Description=sysmon: CPU, RAM, temperatures and Docker on a web page
After=network-online.target

[Service]
ExecStart=$HERE/sysmon
Environment=SYSMON_PORT=$PORT
Restart=on-failure
RestartSec=5
NoNewPrivileges=yes
# It needs very little: keep it that way.
MemoryMax=16M
Nice=10

[Install]
WantedBy=default.target
EOF
systemctl --user daemon-reload
systemctl --user enable sysmon
systemctl --user restart sysmon
# Keep it running after logout and before login (once; asks for your password if needed).
loginctl show-user "$USER" -p Linger 2>/dev/null | grep -q yes || loginctl enable-linger "$USER" 2>/dev/null || true
echo "sysmon is running on port $PORT. Open one of these on your phone:"
ip -4 -o addr show | awk '$2 !~ /^(lo|docker|br-|veth)/ {split($4, a, "/"); print "  http://" a[1] ":'"$PORT"'  (" $2 ")"}'
