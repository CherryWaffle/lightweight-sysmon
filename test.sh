#!/bin/sh
# Builds sysmon in a temporary folder, starts it on a spare port and checks its answers. Needs curl and python3.
set -e
cd "$(dirname "$0")"
TMP=$(mktemp -d)
trap 'kill $PID 2>/dev/null; rm -rf "$TMP"' EXIT
${CC:-cc} -Wall -Wextra -Os -o "$TMP/sysmon" sysmon.c
SYSMON_HOST=127.0.0.1 SYSMON_PORT=5198 "$TMP/sysmon" & PID=$!
sleep 1
curl -sf http://127.0.0.1:5198/ | cmp - page.html
curl -sf http://127.0.0.1:5198/api/stats | python3 -c '
import json, sys
d = json.load(sys.stdin)
assert 0 < d["ram"]["used"] <= d["ram"]["total"], d["ram"]
assert len(d["cpu"]["cores"]) == d["cpu"]["count"] and all(0 <= c <= 100 for c in d["cpu"]["cores"]), d["cpu"]
assert d["uptime"] > 0 and d["disk"]["used"] <= d["disk"]["total"]'
[ "$(curl -s -o /dev/null -w '%{http_code}' http://127.0.0.1:5198/nope)" = 404 ]
echo "all good"
