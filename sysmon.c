// sysmon: a tiny web page showing this computer's CPU, RAM, temperatures, fans, battery, disk, network and Docker containers.
// Plain C, no libraries, no threads, no fork (so it also suits Linux without an MMU). Reads Linux's own files under
// /proc and /sys, and only when the page asks: otherwise it sleeps in poll(). Build: cc -Os -s -o sysmon sysmon.c
// On macOS it reads macOS's own counters instead (mac.c). Build: cc -Os -o sysmon sysmon.c -framework IOKit -framework CoreFoundation
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

typedef unsigned long long u64;
#define MB (1024ULL * 1024)
#ifdef __APPLE__ // flags macOS lacks: SIGPIPE is ignored in main() anyway, and nothing here starts other programs
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#define MSG_MORE 0
#define SOCK_CLOEXEC 0
#define accept4(fd, from, len, flags) accept(fd, from, len)
#endif

// page.html, put inside the program when it is built.
#ifdef __APPLE__ // Mach-O: other section names, and C names start with _
__asm__(".section __TEXT,__const\n.globl _page_html\n_page_html:\n.incbin \"page.html\"\n"
        ".globl _page_html_end\n_page_html_end:\n.byte 0\n.text\n");
#else
__asm__(".pushsection .rodata\n.global page_html\npage_html:\n.incbin \"page.html\"\n"
        ".global page_html_end\npage_html_end:\n.byte 0\n.popsection\n");
#endif
extern const char page_html[], page_html_end[];

static u64 now_ms(clockid_t clock) {
  struct timespec t;
  clock_gettime(clock, &t);
  return (u64)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

// --- Reading small files ---
// The whole file (up to size - 1 bytes) without its last newline; returns its length, or -1 if it cannot be read.
static int slurp(const char *path, char *buf, size_t size) {
  size_t n = 0;
  ssize_t r = -1;
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  buf[0] = 0;
  if (fd < 0) return -1;
  while (n < size - 1 && (r = read(fd, buf + n, size - 1 - n)) > 0) n += r;
  close(fd);
  if (r < 0) n = 0;
  while (n && buf[n - 1] == '\n') n--;
  buf[n] = 0;
  return r < 0 ? -1 : (int)n;
}
__attribute__((format(printf, 3, 4))) static int slurpf(char *buf, size_t size, const char *fmt, ...) {
  char path[320];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(path, sizeof path, fmt, ap);
  va_end(ap);
  buf[0] = 0;
  return n < (int)sizeof path ? slurp(path, buf, size) : -1;
}
static int number(const char *dir, const char *file, long long *v) {
  char buf[32], *end;
  if (slurpf(buf, sizeof buf, "%s/%s", dir, file) <= 0) return 0;
  *v = strtoll(buf, &end, 10);
  return end != buf;
}
// The number after `key` at the start of a line; 0 if it is not there.
static u64 field(const char *text, const char *key) {
  size_t k = strlen(key);
  for (const char *p = text; p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL)
    if (!strncmp(p, key, k)) return strtoull(p + k, NULL, 10);
  return 0;
}

// --- The JSON being written ---
static char *json;
static size_t json_len, json_cap;
__attribute__((format(printf, 1, 2))) static void out(const char *fmt, ...) {
  for (;;) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(json ? json + json_len : NULL, json_cap - json_len, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (json_len + n < json_cap) { json_len += n; return; }
    json_cap = (json_len + n + 4096) & ~(size_t)4095;
    if (!(json = realloc(json, json_cap))) { perror("sysmon"); exit(1); }
  }
}
static void out_str(const char *s) {
  out("\"");
  for (; *s; s++) {
    if (*s == '"' || *s == '\\') out("\\%c", *s);
    else if ((unsigned char)*s < 32) out("\\u%04x", *s);
    else out("%c", *s);
  }
  out("\"");
}

// shortcut: the first 256 threads get a bar, raise MAX_CPU for bigger machines (the total is always right).
#define MAX_CPU 256
// What battery() returns when the computer is not running on the battery alone.
#define NOT_DRAWING -1
#define NO_BATTERY -2
#define MEASURING -3
#define TOP 8 // processes listed

#ifdef __APPLE__
#include "mac.c"
#else
static void uptime_load(double *up, double load[3]) {
  char buf[64];
  if (slurp("/proc/uptime", buf, sizeof buf) > 0) sscanf(buf, "%lf", up);
  if (slurp("/proc/loadavg", buf, sizeof buf) > 0) sscanf(buf, "%lf %lf %lf", load, load + 1, load + 2);
}

// A program's short name, and its command line as \0-separated words (the program first); returns its length.
static void program_name(int pid, char *comm, size_t size) {
  if (slurpf(comm, size, "/proc/%d/comm", pid) <= 0) snprintf(comm, size, "%d", pid);
}
static int command_line(int pid, char *args, size_t size) { return slurpf(args, size, "/proc/%d/cmdline", pid); }
// shortcut: the GPU card is filled on macOS only; a Linux GPU (amdgpu's gpu_busy_percent, say) would go here.
static void gpu(void) {}

// --- CPU (from /proc/stat, as the change between two samples) ---
static void cpu(void) {
  static struct { u64 idle, total; } last[MAX_CPU + 1];
  char line[256];
  int n = 0;
  FILE *f = fopen("/proc/stat", "re");
  out("\"cpu\":{\"total\":");
  while (f && n <= MAX_CPU && fgets(line, sizeof line, f) && !strncmp(line, "cpu", 3)) {
    u64 v[8] = {0}, total = 0;
    sscanf(line, "%*s %llu %llu %llu %llu %llu %llu %llu %llu", v, v + 1, v + 2, v + 3, v + 4, v + 5, v + 6, v + 7);
    for (int i = 0; i < 8; i++) total += v[i];
    u64 idle = v[3] + v[4];
    double dt = (double)total - (double)last[n].total, di = (double)idle - (double)last[n].idle;
    double pct = dt > 0 ? (1 - di / dt) * 100 : 0;
    out(n == 0 ? "%.1f,\"cores\":[" : n == 1 ? "%.1f" : ",%.1f", pct < 0 ? 0 : pct > 100 ? 100 : pct);
    last[n].idle = idle;
    last[n++].total = total;
  }
  if (f) fclose(f);
  if (!n) out("0,\"cores\":[");
  out("],\"count\":%d}", n > 1 ? n - 1 : 1);
}

// --- Memory (from /proc/meminfo, in bytes); returns the total ---
static u64 memory(void) {
  char m[4096];
  slurp("/proc/meminfo", m, sizeof m);
  u64 total = field(m, "MemTotal:"), avail = field(m, "MemAvailable:");
  u64 cache = field(m, "Cached:") + field(m, "Buffers:"), swap = field(m, "SwapTotal:");
  if (!strstr(m, "MemAvailable:")) avail = field(m, "MemFree:") + cache; // Linux before 3.14
  if (avail > total) avail = total;
  out(",\"ram\":{\"total\":%llu,\"used\":%llu,\"available\":%llu,\"cache\":%llu}", total * 1024,
      (total - avail) * 1024, avail * 1024, cache * 1024);
  out(",\"swap\":{\"total\":%llu,\"used\":%llu}", swap * 1024, (swap - field(m, "SwapFree:")) * 1024);
  return total * 1024;
}

// Many HP laptops always tell Linux 0 RPM. After hp-fans.sh, systemd opens the chip that runs the fans (read-only) as file 3;
// it keeps how long a turn takes, so a lower number is a faster fan. 245760 comes from the BIOS of other HP laptops.
static long long hp_fan(int n) {
  unsigned char turn;
  if (!getenv("LISTEN_FDS") || pread(3, &turn, 1, n == 1 ? 0x95 : 0x83) != 1 || !turn || turn == 255) return 0;
  return 245760 / turn;
}

// --- Temperatures (in °C) and fans (in RPM): each /sys/class/hwmon sensor, with the chip's own name and the sensor's label ---
static void sensors(const char *list, const char *kind, const char *unit, double per_unit) {
  const char *sep = "";
  struct dirent *e, *t;
  DIR *d = opendir("/sys/class/hwmon"), *chip_dir;
  out(",\"%s\":[", list);
  while (d && (e = readdir(d))) {
    char dir[288], chip[64], label[96];
    if (e->d_name[0] == '.') continue;
    snprintf(dir, sizeof dir, "/sys/class/hwmon/%s", e->d_name);
    if (slurpf(chip, sizeof chip, "%s/name", dir) <= 0) snprintf(chip, sizeof chip, "%.60s", e->d_name);
    if (!(chip_dir = opendir(dir))) continue;
    while ((t = readdir(chip_dir))) {
      int n, end = 0;
      char is[8];
      long long v;
      if (sscanf(t->d_name, "%7[a-z]%d_input%n", is, &n, &end) != 2 || !end || t->d_name[end] || strcmp(is, kind)) continue;
      if (!number(dir, t->d_name, &v)) continue;
      if (!v && n <= 2 && !strcmp(kind, "fan") && !strcmp(chip, "hp")) v = hp_fan(n);
      if (slurpf(label, sizeof label, "%s/%s%d_label", dir, kind, n) <= 0) snprintf(label, sizeof label, "%s %d", chip, n);
      out("%s{\"chip\":", sep);
      out_str(chip);
      out(",\"label\":");
      out_str(label);
      out(",\"%s\":%.1f}", unit, v / per_unit);
      sep = ",";
    }
    closedir(chip_dir);
  }
  if (d) closedir(d);
  out("]");
}

// Some batteries report wrong watts, so they are compared with how fast the charge really changes. When the two disagree,
// the real change over the last 30-90 s is used. Returns -1 while that is still being measured.
static double check_watts(const char *bat, int charging, double claimed) {
  static struct { long long fuel; double claimed; int steps; u64 at; } now, newer, older; // fuel and claimed in uWh (or uAh)
  static int was_charging, wrong[2]; // a battery can be right while charging and wrong while discharging
  long long fuel, uv;
  double volts = 1;
  u64 t = now_ms(CLOCK_MONOTONIC);
  if (!number(bat, "energy_now", &fuel)) {
    if (!number(bat, "charge_now", &fuel) || !number(bat, "voltage_now", &uv)) return claimed;
    volts = uv / 1e6;
  }
  if (!now.at || t - now.at > 30000 || charging != was_charging) {
    now.fuel = fuel; now.claimed = 0; now.steps = 0; now.at = t;
    newer = older = now;
    was_charging = charging;
  }
  now.claimed += claimed * (t - now.at) / 3.6; // W x ms to uWh
  now.steps += fuel != now.fuel;
  now.fuel = fuel;
  now.at = t;
  double ms = t - older.at, result = wrong[charging] ? -1 : claimed;
  if (ms >= 30000 && now.steps - older.steps >= 5) { // fewer steps: the charge is reported too coarsely to judge by
    double real = llabs(fuel - older.fuel) * volts * 3.6 / ms, said = (now.claimed - older.claimed) * 3.6 / ms;
    wrong[charging] = (real > said + 2 && real > said * 1.5) || (said > real + 2 && said > real * 1.5);
    result = wrong[charging] ? real : claimed;
  }
  if (t - newer.at >= 45000) { older = newer; newer = now; }
  return result;
}

// --- Battery (the first BAT*): charge %, charging or not, power in watts; plugged in if any mains supply is on ---
// Returns the watts being drawn when the computer runs on the battery alone, or NOT_DRAWING, NO_BATTERY or MEASURING.
static double battery(void) {
  char dir[288], bat[288] = "", type[16], status[32];
  long long v, ua, uv, plugged = -1;
  double watts = 0;
  int known = 1;
  struct dirent *e;
  DIR *d = opendir("/sys/class/power_supply");
  while (d && (e = readdir(d))) {
    snprintf(dir, sizeof dir, "/sys/class/power_supply/%s", e->d_name);
    if (!strncmp(e->d_name, "BAT", 3) && (!*bat || strcmp(dir, bat) < 0)) strcpy(bat, dir);
    if (slurpf(type, sizeof type, "%s/type", dir) > 0 && !strcmp(type, "Mains") && number(dir, "online", &v))
      plugged = plugged == 1 || v == 1;
  }
  if (d) closedir(d);
  if (!*bat) { out(",\"battery\":null"); return NO_BATTERY; }
  if (number(bat, "capacity", &v)) out(",\"battery\":{\"percent\":%lld", v);
  else out(",\"battery\":{\"percent\":null");
  slurpf(status, sizeof status, "%s/status", bat);
  out(",\"status\":");
  out_str(status);
  if (number(bat, "power_now", &v)) watts = v / 1e6;
  else if (number(bat, "current_now", &ua) && number(bat, "voltage_now", &uv)) watts = ua / 1e6 * uv / 1e6;
  else known = 0;
  if (watts < 0) watts = -watts; // some batteries report drawing as a negative number
  int charging = !strcmp(status, "Charging"), drawing = !strcmp(status, "Discharging");
  if (known && (charging || drawing)) watts = check_watts(bat, charging, watts);
  if (known && watts >= 0) out(",\"watts\":%.1f", watts); else out(",\"watts\":null");
  out(",\"plugged\":%s}", plugged < 0 ? "null" : plugged ? "true" : "false");
  return !known || plugged == 1 || !drawing ? NOT_DRAWING : watts < 0 ? MEASURING : watts;
}

// --- Power now, in watts: the whole computer while it runs on the battery, otherwise the processor alone (its RAPL
// energy counter, which only root can read unless you allow it: see the README). ---
// Adds up the meters, one per processor socket. Returns 1, 0 if they may not be read, or -1 if there are none.
static int processor_energy(u64 *uj) {
  char dir[48], name[32];
  long long v;
  int result = -1;
  *uj = 0;
  for (int i = 0; i < 8; i++) {
    snprintf(dir, sizeof dir, "/sys/class/powercap/intel-rapl:%d", i);
    if (slurpf(name, sizeof name, "%s/name", dir) <= 0 || strncmp(name, "package-", 8)) continue;
    if (number(dir, "energy_uj", &v)) { *uj += v; result = 1; }
    else if (result < 0) result = 0;
  }
  return result;
}
static void power(double drawn) {
  static u64 last_uj, last_at;
  u64 uj, now = now_ms(CLOCK_MONOTONIC);
  if (drawn >= 0) { out(",\"power\":{\"of\":\"computer\",\"watts\":%.1f}", drawn); return; }
  int meter = processor_energy(&uj);
  if (meter == 1) { // also while the battery is being measured: better than nothing to show
    if (!last_at || now - last_at >= 30000 || uj < last_uj) { // the page was just opened, or the counter went back to 0
      last_uj = uj;
      last_at = now;
      usleep(100000);
      processor_energy(&uj);
      now = now_ms(CLOCK_MONOTONIC);
    }
    out(",\"power\":{\"of\":\"processor\",\"watts\":%.1f}", uj > last_uj ? (uj - last_uj) / 1e3 / (now - last_at) : 0);
    last_uj = uj;
    last_at = now;
  } else if (drawn == MEASURING) out(",\"power\":{\"of\":\"computer\",\"watts\":null}");
  else if (meter == 0 || drawn == NOT_DRAWING) out(",\"power\":null"); // left out if it can never be measured
}

#endif

// --- Disk (the root file system; on macOS its data volume, as "/" there is only the read-only system) ---
static void disk(void) {
  struct statvfs s;
  if (statvfs(access("/System/Volumes/Data", F_OK) ? "/" : "/System/Volumes/Data", &s)) { out(",\"disk\":null"); return; }
  u64 total = (u64)s.f_blocks * s.f_frsize;
  out(",\"disk\":{\"total\":%llu,\"used\":%llu}", total, total - (u64)s.f_bavail * s.f_frsize);
}

#ifndef __APPLE__
// --- Network: bytes received and sent since startup; the page turns them into a speed ---
// Only real network cards: what Docker's and Tailscale's virtual ones send leaves through a real one, and would count twice.
// shortcut: a router passes the same bytes through several real cards, pick one by name if that ever matters.
static void network(void) {
  char line[256], name[16];
  u64 down = 0, up = 0, rx, tx;
  int cards = 0;
  FILE *f = fopen("/proc/net/dev", "re");
  while (f && fgets(line, sizeof line, f)) {
    char path[48];
    if (sscanf(line, " %15[^:]: %llu %*s %*s %*s %*s %*s %*s %*s %llu", name, &rx, &tx) != 3) continue;
    snprintf(path, sizeof path, "/sys/class/net/%s/device", name);
    if (access(path, F_OK)) continue;
    down += rx;
    up += tx;
    cards++;
  }
  if (f) fclose(f);
  if (cards) out(",\"net\":{\"down\":%llu,\"up\":%llu}", down, up);
}
#endif

// --- Docker containers: names from Docker's socket (every 10 s), RAM and CPU from each one's cgroup (cheap) ---
// shortcut: the first 64 containers, raise MAX_CTR if you run more.
#define MAX_CTR 64
struct container {
  char id[65], name[64], state[64], cgroup[192];
  u64 usec, at;
  long long mem, limit; // -1: not known / no limit
  double cpu;
};
static struct container *ctr;
static int ctr_count = -1; // -1: no access to Docker, -2: no Docker here

static int find_cgroup(const char *id, const char *dir, int depth, char *found, size_t size) {
  char path[192];
  struct dirent *e;
  int hit = 0;
  snprintf(path, sizeof path, "%s/docker-%s.scope", dir, id); // Docker's systemd driver
  if (access(path, F_OK)) snprintf(path, sizeof path, "%s/docker/%s", dir, id); // its cgroupfs driver
  if (!access(path, F_OK)) { snprintf(found, size, "%s", path); return 1; }
  DIR *d = depth < 5 ? opendir(dir) : NULL;
  while (d && !hit && (e = readdir(d))) {
    size_t n = strlen(e->d_name);
    if (n < 6 || strcmp(e->d_name + n - 6, ".slice")) continue;
    if (snprintf(path, sizeof path, "%s/%s", dir, e->d_name) < (int)sizeof path)
      hit = find_cgroup(id, path, depth + 1, found, size);
  }
  if (d) closedir(d);
  return hit;
}

// Docker's answer is [{"Id":"..","Names":["/name"],"Status":"..", ...}, ...]. It is read a piece at a time and only
// those three are kept, so its size does not matter.
struct scan { int depth, in_string, escaped, len, count; char text[65], key[16]; };
static void scan_json(struct scan *s, struct container *list, char c) {
  if (s->in_string) {
    if (!s->escaped && c == '"') {
      s->in_string = 0;
      s->text[s->len] = 0;
      if (s->count < 1 || s->count > MAX_CTR) return;
      struct container *x = &list[s->count - 1];
      if (s->depth == 2 && !strcmp(s->key, "Id")) strcpy(x->id, s->text);
      if (s->depth == 2 && !strcmp(s->key, "Status")) snprintf(x->state, sizeof x->state, "%.63s", s->text);
      if (s->depth == 3 && !strcmp(s->key, "Names") && !*x->name)
        snprintf(x->name, sizeof x->name, "%.63s", s->text + (*s->text == '/'));
      return;
    }
    s->escaped = !s->escaped && c == '\\';
    if (s->len < (int)sizeof s->text - 1) s->text[s->len++] = c;
    return;
  }
  if (c == '"') { s->in_string = 1; s->len = 0; }
  else if (c == ':' && s->depth == 2) snprintf(s->key, sizeof s->key, "%.15s", s->text);
  else if (c == ',' && s->depth == 2) s->key[0] = 0;
  else if (c == '[' || c == '{') { if (++s->depth == 2) { s->count++; s->key[0] = 0; } }
  else if (c == ']' || c == '}') s->depth--;
}
static void refresh_containers(void) {
  static const char ask[] = "GET /containers/json HTTP/1.0\r\nHost: docker\r\n\r\n";
  const char *sock = getenv("DOCKER_SOCK");
  struct sockaddr_un a = { .sun_family = AF_UNIX };
  // shortcut: a stuck Docker holds up the page for 2 s, use a non-blocking socket if that ever matters.
  struct timeval wait = { 2, 0 };
  struct scan s = {0};
  char buf[1024], status[13] = "";
  int got = 0, tail = 0; // tail: how much of the \r\n\r\n after the headers has been seen
  ssize_t r = -1;
  struct container *list = NULL;
  snprintf(a.sun_path, sizeof a.sun_path, "%s", sock && *sock ? sock : "/var/run/docker.sock");
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd >= 0) {
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof wait);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &wait, sizeof wait);
    if (!connect(fd, (struct sockaddr *)&a, sizeof a) && send(fd, ask, sizeof ask - 1, MSG_NOSIGNAL) == sizeof ask - 1
        && (list = calloc(MAX_CTR, sizeof *list)))
      while ((r = recv(fd, buf, sizeof buf, 0)) > 0)
        for (ssize_t i = 0; i < r; i++) {
          if (got < 12) status[got++] = buf[i];
          if (tail == 4) scan_json(&s, list, buf[i]);
          else tail = buf[i] == "\r\n\r\n"[tail] ? tail + 1 : buf[i] == '\r';
        }
    close(fd);
  }
  if (r || strcmp(status + 8, " 200") || s.depth) { // no Docker, no access, or an answer cut short
    free(list);
    free(ctr);
    ctr = NULL;
    ctr_count = access(a.sun_path, F_OK) && errno == ENOENT ? -2 : -1;
    return;
  }
  int n = s.count > MAX_CTR ? MAX_CTR : s.count;
  for (int i = 0; i < n; i++) {
    struct container *x = &list[i], *old = NULL;
    for (int j = 0; j < ctr_count; j++) if (!strcmp(ctr[j].id, x->id)) old = &ctr[j];
    if (old) { x->usec = old->usec; x->at = old->at; strcpy(x->cgroup, old->cgroup); }
    if (!*x->name) snprintf(x->name, sizeof x->name, "%.12s", x->id);
    if (!*x->cgroup && *x->id && !strchr(x->id, '/')) find_cgroup(x->id, "/sys/fs/cgroup", 0, x->cgroup, sizeof x->cgroup);
  }
  free(ctr);
  ctr = list;
  ctr_count = n;
}
static int by_mem(const void *a, const void *b) {
  long long x = ((const struct container *)a)->mem, y = ((const struct container *)b)->mem;
  return (y > x) - (y < x);
}
static void docker(void) {
  static u64 asked;
  char buf[4096];
  u64 now = now_ms(CLOCK_MONOTONIC);
  if (!asked || now - asked > 10000) { refresh_containers(); asked = now; }
  if (ctr_count == -2) return; // the page hides the card
  if (ctr_count < 0) { out(",\"docker\":null"); return; }
  for (int i = 0; i < ctr_count; i++) {
    struct container *x = &ctr[i];
    long long v;
    x->mem = x->limit = -1;
    x->cpu = -1;
    if (!*x->cgroup) continue;
    // As `docker stats` counts it: memory in use less the file cache the kernel can drop (inactive_file).
    if (number(x->cgroup, "memory.current", &v)) {
      slurpf(buf, sizeof buf, "%s/memory.stat", x->cgroup);
      x->mem = v - (long long)field(buf, "inactive_file ");
      if (x->mem < 0) x->mem = 0;
    }
    if (number(x->cgroup, "memory.max", &v)) x->limit = v; // "max" is not a number: no limit
    if (slurpf(buf, sizeof buf, "%s/cpu.stat", x->cgroup) > 0) {
      u64 usec = field(buf, "usage_usec ");
      if (x->at && now > x->at && usec >= x->usec) x->cpu = (usec - x->usec) / ((now - x->at) * 10.0); // % of one core
      x->usec = usec;
      x->at = now;
    }
  }
  if (ctr_count) qsort(ctr, ctr_count, sizeof *ctr, by_mem);
  out(",\"docker\":[");
  for (int i = 0; i < ctr_count; i++) {
    struct container *x = &ctr[i];
    out("%s{\"name\":", i ? "," : "");
    out_str(x->name);
    out(",\"state\":");
    out_str(x->state);
    if (x->mem < 0) out(",\"mem\":null"); else out(",\"mem\":%lld", x->mem);
    if (x->limit < 0) out(",\"limit\":null"); else out(",\"limit\":%lld", x->limit);
    if (x->cpu < 0) out(",\"cpu\":null}"); else out(",\"cpu\":%.1f}", x->cpu);
  }
  out("]");
}

// --- The processes using the most RAM: the program's name only (never its command line, which can hold passwords);
// for node/python, the script it runs (tsc, vitest, server.js…), so a heavy check stands out. ---
static void process_name(int pid, char *name, size_t size) {
  static const char *const runners[] = { "node", "python3", "python", "npm", "npx", "pnpm", "MainThread" };
  char comm[32], args[1024];
  program_name(pid, comm, sizeof comm);
  snprintf(name, size, "%s", comm);
  for (size_t i = 0; i < sizeof runners / sizeof *runners; i++) {
    if (strcmp(comm, runners[i])) continue;
    int n = command_line(pid, args, sizeof args);
    for (char *a = args + strlen(args) + 1; a < args + n; a += strlen(a) + 1) {
      if (!*a || !strcmp(a, "-u") || !strcmp(a, "-m") || (!strncmp(a, "--", 2) && strchr(a, '='))) continue;
      if (*a == '-') return; // what follows can be code (-c, -e) or an option's value: either can hold a password
      char *base = strrchr(a, '/') ? strrchr(a, '/') + 1 : a;
      snprintf(name, size, "%s · %.40s", comm, strncmp(base, "cli-default.", 12) ? base : "tsup");
      return;
    }
  }
}
#ifndef __APPLE__
static void top_processes(u64 ram) {
  struct { int pid; u64 rss; } top[TOP + 1];
  int n = 0;
  u64 page = sysconf(_SC_PAGESIZE), least = ram / 100 < 50 * MB ? ram / 100 : 50 * MB; // smaller is not worth listing
  char buf[64], name[80];
  struct dirent *e;
  DIR *d = opendir("/proc");
  while (d && (e = readdir(d))) {
    u64 pages = 0;
    if (!isdigit((unsigned char)e->d_name[0])) continue;
    if (slurpf(buf, sizeof buf, "/proc/%s/statm", e->d_name) <= 0 || sscanf(buf, "%*s %llu", &pages) != 1) continue;
    if (!pages || pages * page < least) continue;
    int i = n < TOP ? n++ : TOP;
    for (; i > 0 && top[i - 1].rss < pages * page; i--) top[i] = top[i - 1];
    top[i].pid = atoi(e->d_name);
    top[i].rss = pages * page;
  }
  if (d) closedir(d);
  out(",\"top\":[");
  for (int i = 0; i < n; i++) {
    process_name(top[i].pid, name, sizeof name);
    out("%s{\"pid\":%d,\"name\":", i ? "," : "", top[i].pid);
    out_str(name);
    out(",\"rss\":%llu}", top[i].rss);
  }
  out("]");
}
#endif

static void sample(void) {
  char host[65] = "";
  double up = 0, load[3] = {0};
  gethostname(host, sizeof host - 1);
  uptime_load(&up, load);
  json_len = 0;
  out("{\"at\":%llu,\"host\":", now_ms(CLOCK_REALTIME));
  out_str(host);
  out(",\"uptime\":%.2f,\"load\":[%.2f,%.2f,%.2f],", up, load[0], load[1], load[2]);
  cpu();
  gpu();
  u64 ram = memory();
  sensors("temps", "temp", "c", 1000);
  sensors("fans", "fan", "rpm", 1);
  power(battery());
  disk();
  network();
  docker();
  top_processes(ram);
  out("}");
}

// --- The web server: one answer per connection ---
static void answer(int fd, const char *status, const char *type, const char *body, size_t len) {
  char head[192];
  int n = snprintf(head, sizeof head, "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                   "Cache-Control: no-store\r\nConnection: close\r\n\r\n", status, type, len);
  if (send(fd, head, n, MSG_NOSIGNAL | MSG_MORE) == n) send(fd, body, len, MSG_NOSIGNAL);
}
// A website can point its own name at this computer and read the page through your browser ("DNS rebinding"). So only IP
// addresses and names that no website can have get an answer: those without a dot, and home network and Tailscale ones.
static int local_name(const char *request) {
  static const char *const endings[] = { ".local", ".lan", ".home.arpa", ".internal", ".ts.net" };
  char name[256];
  struct in_addr ip;
  const char *h = strcasestr(request, "\nHost:");
  if (!h) return 0;
  h += 6;
  h += strspn(h, " \t");
  size_t n = strcspn(h, ":\r\n");
  if (*h == '[') return 1; // an IPv6 address
  if (!n || !h[n] || n >= sizeof name) return 0; // none, or cut short
  memcpy(name, h, n);
  name[n] = 0;
  if (!strchr(name, '.') || inet_pton(AF_INET, name, &ip) == 1) return 1;
  for (size_t i = 0; i < sizeof endings / sizeof *endings; i++) {
    size_t e = strlen(endings[i]);
    if (n > e && !strcasecmp(name + n - e, endings[i])) return 1;
  }
  return 0;
}
static void respond(int fd, const char *request) {
  static const char refused[] = "Open sysmon by this computer's IP address or its local name (see Security in the README)\n";
  static u64 sampled;
  if (!local_name(request)) answer(fd, "403 Forbidden", "text/plain", refused, sizeof refused - 1);
  else if (!strncmp(request, "GET / ", 6) || !strncmp(request, "GET /index.html ", 16)) {
    answer(fd, "200 OK", "text/html; charset=utf-8", page_html, page_html_end - page_html);
  } else if (!strncmp(request, "GET /api/stats ", 15)) {
    u64 now = now_ms(CLOCK_MONOTONIC);
    if (!sampled || now - sampled >= 1000) { sample(); sampled = now; } // several phones share one sample
    answer(fd, "200 OK", "application/json", json, json_len);
  } else answer(fd, "404 Not Found", "text/plain", "Not found", 9);
}

// There is no password, so only this computer, private networks (home Wi-Fi) and Tailscale get an answer.
static int allowed(const struct sockaddr_storage *from) {
  const struct sockaddr_in *a4 = (const struct sockaddr_in *)from;
  const struct sockaddr_in6 *a6 = (const struct sockaddr_in6 *)from;
  const unsigned char *b = (const unsigned char *)&a4->sin_addr;
  if (from->ss_family == AF_INET6) {
    b = a6->sin6_addr.s6_addr;
    if (!IN6_IS_ADDR_V4MAPPED(&a6->sin6_addr))
      return IN6_IS_ADDR_LOOPBACK(&a6->sin6_addr) || IN6_IS_ADDR_LINKLOCAL(&a6->sin6_addr) || (b[0] & 0xfe) == 0xfc;
    b += 12;
  } else if (from->ss_family != AF_INET) return 0;
  return b[0] == 127 || b[0] == 10 || (b[0] == 172 && (b[1] & 0xf0) == 16) || (b[0] == 192 && b[1] == 168)
      || (b[0] == 169 && b[1] == 254) || (b[0] == 100 && (b[1] & 0xc0) == 64); // the last one is Tailscale
}

static int listen_on(const char *host, int port) {
  struct sockaddr_in a4 = { .sin_family = AF_INET, .sin_port = htons(port) };
  struct sockaddr_in6 a6 = { .sin6_family = AF_INET6, .sin6_port = htons(port) };
  int v4 = inet_pton(AF_INET, host, &a4.sin_addr) == 1, yes = 1;
  if (!v4 && inet_pton(AF_INET6, host, &a6.sin6_addr) != 1) {
    fprintf(stderr, "sysmon: SYSMON_HOST must be an IP address, not \"%s\"\n", host);
    exit(1);
  }
  int fd = socket(v4 ? AF_INET : AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd >= 0) { setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes); fcntl(fd, F_SETFL, O_NONBLOCK); }
  if (fd < 0 || bind(fd, v4 ? (struct sockaddr *)&a4 : (struct sockaddr *)&a6, v4 ? sizeof a4 : sizeof a6) || listen(fd, 16)) {
    perror("sysmon: cannot listen");
    exit(1);
  }
  return fd;
}

// Browsers open spare connections and leave them silent, so several are watched at once; a silent one is closed after
// 5 s, and when all places are taken the oldest makes room.
#define CLIENTS 16
int main(void) {
  const char *host = getenv("SYSMON_HOST"), *port_text = getenv("SYSMON_PORT");
  int port = port_text && *port_text ? atoi(port_text) : 5199, n = 0;
  struct pollfd p[CLIENTS + 1];
  struct { u64 since; int len, bytes, end; char head[320]; } c[CLIENTS + 1]; // head: up to the Host line, which
  // browsers send first; end: how much of \r\n\r\n was seen
  if (!host || !*host) host = "0.0.0.0";
  if (port < 1 || port > 65535) { fprintf(stderr, "sysmon: SYSMON_PORT must be 1-65535\n"); return 1; }
  signal(SIGPIPE, SIG_IGN); // a phone that leaves mid-answer must not stop sysmon
  p[0].fd = listen_on(host, port);
  p[0].events = POLLIN;
  fprintf(stderr, "sysmon on http://%s:%d\n", host, port);
  for (;;) {
    if (poll(p, n + 1, n ? 1000 : -1) < 0 && errno != EINTR) { perror("sysmon: poll"); return 1; }
    u64 now = now_ms(CLOCK_MONOTONIC);
    for (int i = n; i > 0; i--) {
      char buf[512];
      int done = now - c[i].since > 5000;
      ssize_t r = p[i].revents ? recv(p[i].fd, buf, sizeof buf, MSG_DONTWAIT) : -1;
      if (p[i].revents && (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR))) done = 1;
      for (ssize_t k = 0; k < r && c[i].end < 4; k++) {
        if (c[i].len < (int)sizeof c[i].head - 1) c[i].head[c[i].len++] = buf[k];
        c[i].end = buf[k] == "\r\n\r\n"[c[i].end] ? c[i].end + 1 : buf[k] == '\r';
      }
      if (r > 0 && (c[i].bytes += r) > 65536) done = 1;
      if (c[i].end == 4) { c[i].head[c[i].len] = 0; respond(p[i].fd, c[i].head); done = 1; }
      if (done) { close(p[i].fd); p[i] = p[n]; c[i] = c[n--]; }
    }
    if (!(p[0].revents & POLLIN)) continue;
    struct sockaddr_storage from = {0};
    socklen_t from_len = sizeof from;
    int fd = accept4(p[0].fd, (struct sockaddr *)&from, &from_len, SOCK_CLOEXEC);
    if (fd < 0) continue;
    if (!allowed(&from)) { close(fd); continue; }
    struct timeval wait = { 2, 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &wait, sizeof wait);
    int i = n + 1;
    if (n == CLIENTS) {
      i = 1;
      for (int k = 2; k <= n; k++) if (c[k].since < c[i].since) i = k;
      close(p[i].fd);
    } else n++;
    p[i] = (struct pollfd){ .fd = fd, .events = POLLIN };
    memset(&c[i], 0, sizeof c[i]);
    c[i].since = now;
  }
}
