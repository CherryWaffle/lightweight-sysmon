// sysmon on macOS: the same readings as on Linux, from macOS's own counters (sysctl and Mach) instead of /proc and /sys.
// Not built on its own: sysmon.c includes it on macOS.
#include <libproc.h>
#include <mach/mach.h>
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

// shortcut: not read on macOS yet, so their cards stay hidden; each comes in its own change.
static void sensors(const char *list, const char *kind, const char *unit, double per_unit) {
  (void)kind, (void)unit, (void)per_unit;
  out(",\"%s\":[]", list);
}
static double battery(void) {
  out(",\"battery\":null");
  return NO_BATTERY;
}
static void power(double drawn) { (void)drawn; }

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
