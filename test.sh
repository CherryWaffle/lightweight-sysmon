#!/bin/sh
# Builds sysmon in a temporary folder, starts it on a spare port and checks its answers. Needs curl and python3.
set -e
cd "$(dirname "$0")"
TMP=$(mktemp -d)
trap 'kill $PID 2>/dev/null; rm -rf "$TMP"' EXIT
${CC:-cc} -Wall -Wextra -Os -o "$TMP/sysmon" sysmon.c
cat > "$TMP/allowed.c" <<'EOF2'
#define main sysmon_main
#include "sysmon.c"
#undef main
static int ok(const char *ip) {
  struct sockaddr_storage s = {0};
  s.ss_family = strchr(ip, ':') ? AF_INET6 : AF_INET;
  void *to = strchr(ip, ':') ? (void *)&((struct sockaddr_in6 *)&s)->sin6_addr : (void *)&((struct sockaddr_in *)&s)->sin_addr;
  if (inet_pton(s.ss_family, ip, to) != 1) abort();
  return allowed(&s);
}
int main(void) {
  const char *yes[] = { "127.0.0.1", "10.0.0.1", "172.16.0.1", "172.31.255.255", "192.168.1.2", "169.254.1.1", "100.64.0.1",
                        "100.127.255.255", "::1", "fe80::1", "fd7a:115c:a1e0::1", "::ffff:192.168.1.2" };
  const char *no[] = { "8.8.8.8", "11.0.0.1", "172.15.0.1", "172.32.0.1", "192.169.0.1", "169.253.0.1", "100.63.255.255",
                       "100.128.0.1", "0.0.0.0", "::", "2001:db8::1", "fec0::1", "::ffff:8.8.8.8" };
  for (size_t i = 0; i < sizeof yes / sizeof *yes; i++) if (!ok(yes[i])) { printf("refused %s\n", yes[i]); return 1; }
  for (size_t i = 0; i < sizeof no / sizeof *no; i++) if (ok(no[i])) { printf("allowed %s\n", no[i]); return 1; }
  unsigned char chip[256] = {0}; // a made-up HP fan chip
  chip[0x95] = 102;
  FILE *f = tmpfile();
  fwrite(chip, 1, sizeof chip, f);
  fflush(f);
  dup2(fileno(f), 3);
  unsetenv("LISTEN_FDS");
  if (hp_fan(1)) { puts("read the fan chip without being given it"); return 1; }
  setenv("LISTEN_FDS", "1", 1);
  if (hp_fan(1) != 2409 || hp_fan(2)) { puts("wrong fan speed"); return 1; }
}
EOF2
${CC:-cc} -I. -o "$TMP/allowed" "$TMP/allowed.c" && "$TMP/allowed"
DOCKER_SOCK=/nonexistent SYSMON_HOST=127.0.0.1 SYSMON_PORT=5198 "$TMP/sysmon" & PID=$!
sleep 1
curl -sf http://127.0.0.1:5198/ | cmp - page.html
curl -sf http://127.0.0.1:5198/api/stats | python3 -c '
import json, os, sys
d = json.load(sys.stdin)
assert 0 < d["ram"]["used"] <= d["ram"]["total"], d["ram"]
assert len(d["cpu"]["cores"]) == d["cpu"]["count"] and all(0 <= c <= 100 for c in d["cpu"]["cores"]), d["cpu"]
assert "docker" not in d
assert all(f["rpm"] >= 0 and f["label"] for f in d["fans"]), d["fans"]
assert (d.get("power") or {}).get("of") in (None, "computer", "processor"), d["power"]
cards = [l.split(":") for l in open("/proc/net/dev") if os.path.exists("/sys/class/net/" + l.split(":")[0].strip() + "/device")]
assert ("net" in d) == bool(cards)
for way, column in ("down", 0), ("up", 8):
    if cards: assert 0 <= sum(int(v.split()[column]) for _, v in cards) - d["net"][way] < 1e8, d["net"]
assert d["uptime"] > 0 and d["disk"]["used"] <= d["disk"]["total"]'
[ "$(curl -s -o /dev/null -w '%{http_code}' http://127.0.0.1:5198/nope)" = 404 ]
echo "all good"
