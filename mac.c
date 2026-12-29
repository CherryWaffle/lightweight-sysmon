// sysmon on macOS: the same readings as on Linux, from macOS's own counters (sysctl and Mach) instead of /proc and /sys.
// Not built on its own: sysmon.c includes it on macOS.
#include <mach/mach.h>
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
static void network(void) {}
static void top_processes(u64 ram) { (void)ram; out(",\"top\":[]"); }
