#!/bin/sh
# Builds sysmon in a temporary folder, starts it on a spare port and checks its answers. Needs curl and python3.
set -e
cd "$(dirname "$0")"
TMP=$(mktemp -d)
trap 'kill $PID 2>/dev/null; rm -rf "$TMP"' EXIT
MAC=; [ "$(uname)" = Darwin ] && MAC="-framework IOKit -framework CoreFoundation"
${CC:-cc} -Wall -Wextra -Os -o "$TMP/sysmon" sysmon.c $MAC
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
int main(int argc, char **argv) {
  const char *yes[] = { "127.0.0.1", "10.0.0.1", "172.16.0.1", "172.31.255.255", "192.168.1.2", "169.254.1.1", "100.64.0.1",
                        "100.127.255.255", "::1", "fe80::1", "fd7a:115c:a1e0::1", "::ffff:192.168.1.2" };
  const char *no[] = { "8.8.8.8", "11.0.0.1", "172.15.0.1", "172.32.0.1", "192.169.0.1", "169.253.0.1", "100.63.255.255",
                       "100.128.0.1", "0.0.0.0", "::", "2001:db8::1", "fec0::1", "::ffff:8.8.8.8" };
  for (size_t i = 0; i < sizeof yes / sizeof *yes; i++) if (!ok(yes[i])) { printf("refused %s\n", yes[i]); return 1; }
  for (size_t i = 0; i < sizeof no / sizeof *no; i++) if (ok(no[i])) { printf("allowed %s\n", no[i]); return 1; }
#ifndef __APPLE__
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
#endif
  const char *local[] = { "127.0.0.1", "192.168.1.2:5199", "[::1]:5199", "localhost:5199", "my-pc", "my-pc.LOCAL", "my-pc.tail1.ts.net:5199" };
  const char *website[] = { "example.com", "example.com:5199", "my-pc.example.com", "127.0.0.1.example.com", "ts.net", "xts.net", "a.local.", "" };
  char request[128];
  for (size_t i = 0; i < sizeof local / sizeof *local; i++) {
    snprintf(request, sizeof request, "GET / HTTP/1.1\r\nhost: %s\r\n\r\n", local[i]);
    if (!local_name(request)) { printf("refused the name %s\n", local[i]); return 1; }
  }
  for (size_t i = 0; i < sizeof website / sizeof *website; i++) {
    snprintf(request, sizeof request, "GET / HTTP/1.1\r\nHost: %s\r\nX: y\r\n\r\n", website[i]);
    if (local_name(request)) { printf("answered the name %s\n", website[i]); return 1; }
  }
  if (local_name("GET / HTTP/1.1\r\n\r\n") || local_name("GET / HTTP/1.1\r\nHost: a.ts.net")) { puts("answered without a whole name"); return 1; }
  char name[80]; // arguments: a process, then the name it should get
  for (int i = 1; i + 1 < argc; i += 2) {
    process_name(atoi(argv[i]), name, sizeof name);
    if (strcmp(name, argv[i + 1])) { printf("process shown as %s, not %s\n", name, argv[i + 1]); return 1; }
  }
}
EOF2
${CC:-cc} -I. -o "$TMP/allowed" "$TMP/allowed.c" $MAC
# A stand-in node: code and option values on its command line must not show; a script's name must.
mkdir "$TMP/bin"
echo 'int main(void) { return sleep(9); }' | ${CC:-cc} -include unistd.h -x c -o "$TMP/bin/node" -
"$TMP/bin/node" -e secret & A=$!
"$TMP/bin/node" --token=secret /srv/server.js & B=$!
"$TMP/bin/node" -u --max-old-space-size=99 dist/cli.js & C=$!
sleep 1
"$TMP/allowed" $A node $B "node · server.js" $C "node · cli.js"
kill $A $B $C
# The same with python3 (macOS names it Python, and never shows its command line).
if [ -z "$MAC" ]; then
WAIT='import time; time.sleep(9)'
echo "$WAIT" > "$TMP/wait.py"
python3 -Bc "$WAIT" secret & A=$!
python3 - secret < "$TMP/wait.py" & B=$!
python3 -W ignore "$TMP/wait.py" & C=$!
python3 -u "$TMP/wait.py" secret & D=$!
sleep 1
"$TMP/allowed" $A python3 $B python3 $C python3 $D "python3 · wait.py"
kill $A $B $C $D
fi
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
if os.path.exists("/proc/net/dev"):
    cards = [l.split(":") for l in open("/proc/net/dev") if os.path.exists("/sys/class/net/" + l.split(":")[0].strip() + "/device")]
    assert ("net" in d) == bool(cards)
    for way, column in ("down", 0), ("up", 8):
        if cards: assert 0 <= sum(int(v.split()[column]) for _, v in cards) - d["net"][way] < 1e8, d["net"]
else: # macOS
    assert d["net"]["down"] > 0 and all(0 < t["c"] < 150 for t in d["temps"]), d
assert d["uptime"] > 0 and d["disk"]["used"] <= d["disk"]["total"]'
[ "$(curl -s -o /dev/null -w '%{http_code}' http://127.0.0.1:5198/nope)" = 404 ]
[ "$(curl -s -o /dev/null -w '%{http_code}' -H 'Host: example.com' http://127.0.0.1:5198/api/stats)" = 403 ]
echo "all good"
