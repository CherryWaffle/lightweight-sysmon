// sysmon on macOS: the same readings as on Linux, from macOS's own counters (sysctl, Mach and the SMC, the chip that
// watches temperatures, fans and power) instead of /proc and /sys. Not built on its own: sysmon.c includes it on macOS.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <libproc.h>
#include <mach/mach.h>
#include <math.h>
#include <net/if.h>
#include <net/if_mib.h>
#include <sys/sysctl.h>

static void uptime_load(double *up, double load[3]) {
  struct timeval boot, t;
  size_t n = sizeof boot;
  if (!sysctlbyname("kern.boottime", &boot, &n, NULL, 0) && !gettimeofday(&t, NULL))
    *up = t.tv_sec - boot.tv_sec + (t.tv_usec - boot.tv_usec) / 1e6;
  getloadavg(load, 3);
}

// --- CPU: each core's busy and idle time, as the change between two samples ---
static void cpu(void) {
  static unsigned last[MAX_CPU][2]; // idle, total; the counters are 32-bit and wrap, which the subtraction survives
  natural_t count = 0;
  processor_info_array_t info;
  mach_msg_type_number_t len;
  unsigned idle_sum = 0, total_sum = 0;
  out("\"cpu\":{\"total\":");
  if (host_processor_info(mach_host_self(), PROCESSOR_CPU_LOAD_INFO, &count, &info, &len) != KERN_SUCCESS) {
    out("0,\"cores\":[],\"count\":1}");
    return;
  }
  int n = count > MAX_CPU ? MAX_CPU : (int)count;
  double pct[MAX_CPU];
  for (int i = 0; i < n; i++) {
    const integer_t *t = info + i * CPU_STATE_MAX;
    unsigned idle = t[CPU_STATE_IDLE], total = t[CPU_STATE_USER] + t[CPU_STATE_SYSTEM] + t[CPU_STATE_NICE] + idle;
    unsigned di = idle - last[i][0], dt = total - last[i][1];
    pct[i] = dt ? (1 - (double)di / dt) * 100 : 0;
    idle_sum += di;
    total_sum += dt;
    last[i][0] = idle;
    last[i][1] = total;
  }
  vm_deallocate(mach_task_self(), (vm_address_t)info, len * sizeof *info);
  out("%.1f,\"cores\":[", total_sum ? (1 - (double)idle_sum / total_sum) * 100 : 0);
  for (int i = 0; i < n; i++) out(i ? ",%.1f" : "%.1f", pct[i] < 0 ? 0 : pct[i] > 100 ? 100 : pct[i]);
  out("],\"count\":%d}", n ? n : 1);
}

// --- Memory, in bytes; returns the total. "Used" is what Activity Monitor calls Memory Used: app memory, wired and
// compressed. Files macOS keeps in memory, and can drop at once, count as free. ---
static u64 memory(void) {
  u64 total = 0;
  size_t n = sizeof total;
  vm_statistics64_data_t v;
  mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
  vm_size_t page = 0;
  struct xsw_usage swap = {0};
  sysctlbyname("hw.memsize", &total, &n, NULL, 0);
  host_page_size(mach_host_self(), &page);
  u64 used = 0, cache = 0;
  if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&v, &count) == KERN_SUCCESS) {
    used = ((u64)v.internal_page_count - v.purgeable_count + v.wire_count + v.compressor_page_count) * page;
    cache = ((u64)v.external_page_count + v.purgeable_count) * page;
  }
  if (used > total) used = total;
  out(",\"ram\":{\"total\":%llu,\"used\":%llu,\"available\":%llu,\"cache\":%llu}", total, used, total - used, cache);
  n = sizeof swap;
  sysctlbyname("vm.swapusage", &swap, &n, NULL, 0);
  out(",\"swap\":{\"total\":%llu,\"used\":%llu}", (u64)swap.xsu_total, (u64)swap.xsu_used);
  return total;
}

// --- The SMC: values by four-letter name. Reading needs no root. The names differ between Macs, so they are looked up
// by their start: Tp/Te are CPU sensors on every Apple Silicon Mac so far, Tg the GPU. ---
struct smc { uint32_t key; uint8_t vers[6], limits[16]; struct { uint32_t size, type; uint8_t attr; } info;
             uint8_t result, status, cmd; uint32_t data; uint8_t bytes[32]; };
static io_connect_t smc_port;
static int smc_call(struct smc *in, struct smc *o) {
  size_t n = sizeof *o;
  memset(o, 0, sizeof *o);
  return IOConnectCallStructMethod(smc_port, 2, in, sizeof *in, o, &n) || o->result;
}
static uint32_t smc_name(const char *s) { return (uint32_t)s[0] << 24 | s[1] << 16 | s[2] << 8 | s[3]; }
// Reads `key` into o: its kind in o->info, its bytes in o->bytes. Returns 0 if it worked.
static int smc_read(uint32_t key, struct smc *o) {
  struct smc in = { .key = key, .cmd = 9 }; // 9: what kind of value, 5: the value
  if (!smc_port || smc_call(&in, o)) return -1;
  in.info = o->info;
  in.cmd = 5;
  uint32_t type = o->info.type;
  if (smc_call(&in, o)) return -1;
  o->info.type = type;
  return 0;
}
// A number, if `key` holds a 32-bit float (as Apple Silicon's do); NAN otherwise.
static float smc_float(uint32_t key) {
  struct smc o;
  float f;
  if (smc_read(key, &o) || o.info.type != smc_name("flt ")) return NAN;
  memcpy(&f, o.bytes, 4);
  return f;
}
// The temperature keys of each kind, found once: a Mac has thousands of keys, so they are not searched every time.
#define SMC_TEMPS 64
static uint32_t cpu_keys[SMC_TEMPS], gpu_keys[SMC_TEMPS];
static int cpu_count, gpu_count;
static void smc_open(void) {
  static int tried;
  struct smc in = { .cmd = 8 }, o;
  if (tried++) return;
  io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSMC"));
  if (!s || IOServiceOpen(s, mach_task_self(), 0, &smc_port)) smc_port = 0;
  if (s) IOObjectRelease(s);
  uint32_t keys = smc_read(smc_name("#KEY"), &o) ? 0 : (uint32_t)o.bytes[0] << 24 | o.bytes[1] << 16 | o.bytes[2] << 8 | o.bytes[3];
  for (uint32_t i = 0; i < keys; i++) {
    in.data = i;
    if (smc_call(&in, &o)) continue;
    char a = o.key >> 24, b = o.key >> 16;
    if (a == 'T' && (b == 'p' || b == 'e') && cpu_count < SMC_TEMPS) cpu_keys[cpu_count++] = o.key;
    if (a == 'T' && b == 'g' && gpu_count < SMC_TEMPS) gpu_keys[gpu_count++] = o.key;
  }
}
static float hottest(const uint32_t *keys, int n) {
  float most = NAN;
  for (int i = 0; i < n; i++) {
    float c = smc_float(keys[i]);
    if (c > 0 && c < 150 && !(c <= most)) most = c; // 0 or less: a sensor that is off
  }
  return most;
}

// --- Temperatures: one per part, already named as the page shows them ---
static void temps(void) {
  const char *sep = "";
  struct { const char *label; float c; } t[] = {
    { "CPU", hottest(cpu_keys, cpu_count) }, { "GPU", hottest(gpu_keys, gpu_count) }, { "SSD", smc_float(smc_name("TH0x")) },
    { "Wi-Fi", smc_float(smc_name("TW0P")) },
    { "Battery", hottest((uint32_t[]){ smc_name("TB0T"), smc_name("TB1T"), smc_name("TB2T") }, 3) },
  };
  out(",\"temps\":[");
  for (size_t i = 0; i < sizeof t / sizeof *t; i++) {
    if (!(t[i].c > 0 && t[i].c < 150)) continue;
    out("%s{\"chip\":\"smc\",\"label\":\"%s\",\"c\":%.1f}", sep, t[i].label, t[i].c);
    sep = ",";
  }
  out("]");
}
// --- Fans: how many (FNum), and each one's speed now (F0Ac, F1Ac...) in RPM. A MacBook Air has none. ---
static void fans(void) {
  struct smc o;
  int n = smc_read(smc_name("FNum"), &o) ? 0 : o.bytes[0];
  out(",\"fans\":[");
  for (int i = 0; i < n && i < 10; i++) {
    char key[5];
    snprintf(key, sizeof key, "F%dAc", i);
    float rpm = smc_float(smc_name(key));
    out("%s{\"chip\":\"smc\",\"label\":\"Fan %d\",\"rpm\":%.1f}", i ? "," : "", i + 1, rpm > 0 ? rpm : 0);
  }
  out("]");
}
static void sensors(const char *list, const char *kind, const char *unit, double per_unit) {
  (void)list, (void)unit, (void)per_unit;
  smc_open();
  if (!strcmp(kind, "temp")) temps(); else fans();
}
// --- Battery: from the battery's own entry in the I/O registry. Returns the watts it gives while the Mac runs on it. ---
static long long registry_number(io_registry_entry_t e, const char *name, long long fallback) {
  long long v = fallback;
  CFStringRef key = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
  CFTypeRef x = IORegistryEntryCreateCFProperty(e, key, NULL, 0);
  if (x && CFGetTypeID(x) == CFNumberGetTypeID()) CFNumberGetValue(x, kCFNumberLongLongType, &v);
  else if (x && CFGetTypeID(x) == CFBooleanGetTypeID()) v = CFBooleanGetValue(x);
  if (x) CFRelease(x);
  CFRelease(key);
  return v;
}
static double battery(void) {
  io_service_t b = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSmartBattery"));
  if (!b) { out(",\"battery\":null"); return NO_BATTERY; }
  long long now = registry_number(b, "CurrentCapacity", -1), full = registry_number(b, "MaxCapacity", 0); // % on Apple Silicon, mAh before
  int charging = registry_number(b, "IsCharging", 0), plugged = registry_number(b, "ExternalConnected", 0);
  double watts = fabs(registry_number(b, "Voltage", 0) / 1e3 * registry_number(b, "InstantAmperage", 0) / 1e3);
  const char *status = charging ? "Charging" : !plugged ? "Discharging" : registry_number(b, "FullyCharged", 0) ? "Full" : "Not charging";
  IOObjectRelease(b);
  if (now >= 0 && full > 0) out(",\"battery\":{\"percent\":%lld", now * 100 / full);
  else out(",\"battery\":{\"percent\":null");
  out(",\"status\":\"%s\",\"watts\":%.1f,\"plugged\":%s}", status, watts, plugged ? "true" : "false");
  return plugged ? NOT_DRAWING : watts;
}

// --- GPU: how busy it is (% of the time it was working) and the memory it uses, from its driver's own statistics ---
static long long stat_number(CFDictionaryRef d, const char *name) {
  long long v = -1;
  CFStringRef key = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
  CFTypeRef x = CFDictionaryGetValue(d, key);
  if (x && CFGetTypeID(x) == CFNumberGetTypeID()) CFNumberGetValue(x, kCFNumberLongLongType, &v);
  CFRelease(key);
  return v;
}
static void gpu(void) {
  io_service_t g = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAccelerator"));
  if (!g) return; // the page hides the card
  CFTypeRef stats = IORegistryEntryCreateCFProperty(g, CFSTR("PerformanceStatistics"), NULL, 0);
  long long cores = registry_number(g, "gpu-core-count", -1);
  IOObjectRelease(g);
  if (!stats || CFGetTypeID(stats) != CFDictionaryGetTypeID()) { if (stats) CFRelease(stats); return; }
  long long busy = stat_number(stats, "Device Utilization %"), mem = stat_number(stats, "In use system memory");
  CFRelease(stats);
  if (busy < 0) return;
  out(",\"gpu\":{\"busy\":%lld", busy);
  if (mem >= 0) out(",\"memory\":%lld", mem);
  if (cores > 0) out(",\"cores\":%lld", cores);
  out("}");
}

// --- Power: the whole Mac, plugged in or not, as the SMC measures it (PSTR); without it, what the battery gives ---
static void power(double drawn) {
  float w = smc_float(smc_name("PSTR"));
  if (w > 0) out(",\"power\":{\"of\":\"computer\",\"watts\":%.1f}", w);
  else if (drawn >= 0) out(",\"power\":{\"of\":\"computer\",\"watts\":%.1f}", drawn);
}

// --- Network: bytes received and sent since startup by the real network cards (Wi-Fi and Ethernet are all en*; the
// rest are virtual: VPNs, AirDrop, bridges). Read per card: the routing table's list has only 32-bit totals. ---
static void network(void) {
  int count = 0, cards = 0;
  size_t len = sizeof count;
  u64 down = 0, up = 0;
  if (sysctlbyname("net.link.generic.system.ifcount", &count, &len, NULL, 0)) return;
  for (int i = 1; i <= count; i++) {
    int mib[] = { CTL_NET, PF_LINK, NETLINK_GENERIC, IFMIB_IFDATA, i, IFDATA_GENERAL };
    struct ifmibdata d;
    len = sizeof d;
    if (sysctl(mib, 6, &d, &len, NULL, 0) || strncmp(d.ifmd_name, "en", 2)) continue;
    down += d.ifmd_data.ifi_ibytes;
    up += d.ifmd_data.ifi_obytes;
    cards++;
  }
  if (cards) out(",\"net\":{\"down\":%llu,\"up\":%llu}", down, up);
}

// --- Processes: name and command line for process_name() in sysmon.c, which decides what of it may be shown ---
static void process_name(int pid, char *name, size_t size);
static void program_name(int pid, char *comm, size_t size) {
  if (proc_name(pid, comm, size) <= 0) snprintf(comm, size, "%d", pid);
}
// macOS gives: the number of words, the program's path, padding, then the words.
static int command_line(int pid, char *args, size_t size) {
  int mib[] = { CTL_KERN, KERN_PROCARGS2, pid }, argc, n = 0;
  size_t len = 0;
  char *buf;
  args[0] = 0;
  if (sysctl(mib, 3, NULL, &len, NULL, 0) || len <= sizeof argc || !(buf = malloc(len))) return -1;
  if (!sysctl(mib, 3, buf, &len, NULL, 0) && len > sizeof argc) {
    char *p = buf + sizeof argc, *end = buf + len;
    memcpy(&argc, buf, sizeof argc);
    p += strnlen(p, end - p);
    while (p < end && !*p) p++;
    char *start = p;
    for (; argc > 0 && p < end; argc--) p += strnlen(p, end - p) + 1;
    n = (int)((p > end ? end : p) - start);
    if (n > (int)size - 1) n = (int)size - 1;
    memcpy(args, start, n);
    args[n] = 0;
  }
  free(buf);
  return n;
}
// The processes using the most RAM, as Activity Monitor counts it (physical footprint). macOS lets an ordinary user see
// their own processes and few others; run as root to see all.
static void top_processes(u64 ram) {
  struct { int pid; u64 rss; } top[TOP + 1];
  int n = 0, count = proc_listallpids(NULL, 0);
  u64 least = ram / 100 < 50 * MB ? ram / 100 : 50 * MB;
  int *pids = count > 0 ? malloc((count + 64) * sizeof *pids) : NULL;
  char name[80];
  count = pids ? proc_listallpids(pids, (count + 64) * sizeof *pids) : 0;
  for (int k = 0; k < count; k++) {
    struct rusage_info_v2 r;
    if (proc_pid_rusage(pids[k], RUSAGE_INFO_V2, (rusage_info_t *)&r) || r.ri_phys_footprint < least) continue;
    int i = n < TOP ? n++ : TOP;
    for (; i > 0 && top[i - 1].rss < r.ri_phys_footprint; i--) top[i] = top[i - 1];
    top[i].pid = pids[k];
    top[i].rss = r.ri_phys_footprint;
  }
  free(pids);
  out(",\"top\":[");
  for (int i = 0; i < n; i++) {
    process_name(top[i].pid, name, sizeof name);
    out("%s{\"pid\":%d,\"name\":", i ? "," : "", top[i].pid);
    out_str(name);
    out(",\"rss\":%llu}", top[i].rss);
  }
  out("]");
}
