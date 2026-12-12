#!/usr/bin/env node
// sysmon: a tiny web page showing this computer's CPU, RAM, temperatures, fans, battery, disk, network and Docker containers.
// Plain Node (no packages). Reads Linux's own files under /proc and /sys; samples only while someone is looking.
'use strict';
const http = require('node:http');
const net = require('node:net');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');

const PORT = Number(process.env.SYSMON_PORT || 5199);
const HOST = process.env.SYSMON_HOST || '0.0.0.0';
const EVERY_MS = 2000;
const IDLE_MS = 30_000;

const read = (f) => { try { return fs.readFileSync(f, 'utf8').trim(); } catch { return null; } };
const num = (f) => { const v = read(f); return v === null || v === '' ? null : Number(v); };

// --- CPU (from /proc/stat, as the change between two samples) ---
function cpuTimes() {
  const out = [];
  for (const line of (read('/proc/stat') || '').split('\n')) {
    if (!line.startsWith('cpu')) break;
    const [name, ...v] = line.split(/\s+/);
    const n = v.map(Number);
    const idle = n[3] + (n[4] || 0);
    const total = n.reduce((a, b) => a + b, 0);
    out.push({ name, idle, total });
  }
  return out;
}
let lastCpu = cpuTimes();
function cpuUse() {
  const now = cpuTimes();
  const pct = now.map((c, i) => {
    const p = lastCpu[i];
    const dt = p ? c.total - p.total : 0;
    return dt > 0 ? Math.round((1 - (c.idle - p.idle) / dt) * 1000) / 10 : 0;
  });
  lastCpu = now;
  return { total: pct[0] ?? 0, cores: pct.slice(1) };
}

// --- Memory (from /proc/meminfo, in bytes) ---
function memory() {
  const m = {};
  for (const line of (read('/proc/meminfo') || '').split('\n')) {
    const [k, v] = line.split(':');
    if (v) m[k] = parseInt(v, 10) * 1024;
  }
  return {
    ram: { total: m.MemTotal, used: m.MemTotal - m.MemAvailable, available: m.MemAvailable, cache: (m.Cached || 0) + (m.Buffers || 0) },
    swap: { total: m.SwapTotal, used: m.SwapTotal - m.SwapFree },
  };
}

// Many HP laptops always tell Linux 0 RPM. After hp-fans.sh, systemd opens the chip that runs the fans (read-only) as file 3;
// it keeps how long a turn takes, so a lower number is a faster fan. 245760 comes from the BIOS of other HP laptops.
function hpFan(n) {
  const turn = Buffer.alloc(1);
  try { if (process.env.LISTEN_FDS) fs.readSync(3, turn, 0, 1, n === '1' ? 0x95 : 0x83); } catch { return 0; }
  return turn[0] === 0 || turn[0] === 255 ? 0 : Math.floor(245760 / turn[0]);
}

// --- Temperatures (in °C) and fans (in RPM): each /sys/class/hwmon sensor, with the chip's own name and the sensor's label ---
const HWMON = '/sys/class/hwmon';
function sensors(kind, unit, perUnit) {
  const out = [];
  let dirs = [];
  try { dirs = fs.readdirSync(HWMON); } catch { return out; }
  for (const d of dirs) {
    const dir = path.join(HWMON, d);
    const chip = read(path.join(dir, 'name')) || d;
    let files = [];
    try { files = fs.readdirSync(dir).filter((f) => f.startsWith(kind) && /^[a-z]+\d+_input$/.test(f)); } catch { continue; }
    for (const f of files) {
      let v = num(path.join(dir, f));
      if (v === null || Number.isNaN(v)) continue;
      const n = f.match(/\d+/)[0];
      if (!v && n <= 2 && kind === 'fan' && chip === 'hp') v = hpFan(n);
      const label = read(path.join(dir, `${kind}${n}_label`)) || `${chip} ${n}`;
      out.push({ chip, label, [unit]: Math.round(v / perUnit * 10) / 10 });
    }
  }
  return out;
}

// Some batteries report wrong watts, so they are compared with how fast the charge really changes. When the two disagree,
// the real change over the last 30-90 s is used. Returns null while that is still being measured.
let fuelNow = null, fuelNewer, fuelOlder, fuelStatus;
const claimWrong = {}; // by status: a battery can be right while charging and wrong while discharging
function checkWatts(dir, status, claimed) {
  let fuel = num(`${dir}/energy_now`), volts = 1; // in uWh, or uAh with the volts
  if (fuel === null) {
    fuel = num(`${dir}/charge_now`);
    volts = num(`${dir}/voltage_now`) / 1e6;
    if (fuel === null || !volts) return claimed;
  }
  const at = performance.now();
  if (!fuelNow || at - fuelNow.at > 30_000 || status !== fuelStatus) {
    fuelNow = fuelNewer = fuelOlder = { fuel, claimed: 0, steps: 0, at };
    fuelStatus = status;
  }
  fuelNow = { fuel, claimed: fuelNow.claimed + claimed * (at - fuelNow.at) / 3.6, steps: fuelNow.steps + (fuel !== fuelNow.fuel), at };
  const ms = at - fuelOlder.at;
  let watts = claimWrong[status] ? null : claimed;
  if (ms >= 30_000 && fuelNow.steps - fuelOlder.steps >= 5) { // fewer steps: the charge is reported too coarsely to judge by
    const real = Math.abs(fuel - fuelOlder.fuel) * volts * 3.6 / ms, said = (fuelNow.claimed - fuelOlder.claimed) * 3.6 / ms;
    claimWrong[status] = (real > said + 2 && real > said * 1.5) || (said > real + 2 && said > real * 1.5);
    watts = claimWrong[status] ? real : claimed;
  }
  if (at - fuelNewer.at >= 45_000) { fuelOlder = fuelNewer; fuelNewer = fuelNow; }
  return watts;
}

// --- Battery (the first BAT*): charge %, charging or not, power in watts ---
function battery() {
  const all = '/sys/class/power_supply';
  let names;
  try { names = fs.readdirSync(all).sort(); } catch { return null; }
  const bat = names.find((d) => d.startsWith('BAT'));
  if (!bat) return null;
  const dir = `${all}/${bat}`;
  let uw = num(`${dir}/power_now`);
  if (uw === null) { const ua = num(`${dir}/current_now`); const uv = num(`${dir}/voltage_now`); if (ua !== null && uv !== null) uw = (ua * uv) / 1e6; }
  const mains = names.filter((d) => read(`${all}/${d}/type`) === 'Mains').map((d) => num(`${all}/${d}/online`)).filter((v) => v !== null);
  const ac = mains.length ? mains.includes(1) : null;
  const status = read(`${dir}/status`);
  let watts = uw === null ? null : Math.abs(uw) / 1e6; // some report drawing as a negative number
  const measurable = watts !== null;
  if (measurable && (status === 'Charging' || status === 'Discharging')) watts = checkWatts(dir, status, watts);
  return { percent: num(`${dir}/capacity`), status, watts: watts === null ? null : Math.round(watts * 10) / 10, plugged: ac, measurable };
}

// --- Power now, in watts: the whole computer while it runs on the battery, otherwise the processor alone (its RAPL
// energy counter, which only root can read unless you allow it: see the README). ---
let lastEnergy = null; // { uj, at }
function processorEnergy() { // { uj, at }; null: may not be read; undefined: no meter
  const meters = [0, 1, 2, 3, 4, 5, 6, 7].map((i) => `/sys/class/powercap/intel-rapl:${i}`) // one per processor socket
    .filter((d) => (read(`${d}/name`) || '').startsWith('package-'));
  const values = meters.map((d) => num(`${d}/energy_uj`)).filter((v) => v !== null);
  if (!values.length) return meters.length ? null : undefined;
  return { uj: values.reduce((a, b) => a + b, 0), at: performance.now() };
}
function power(bat) {
  const onBattery = bat && bat.status === 'Discharging' && !bat.plugged && bat.measurable;
  if (onBattery && bat.watts !== null) return { of: 'computer', watts: bat.watts };
  let now = processorEnergy();
  if (!now) return onBattery ? { of: 'computer', watts: null } : bat ? null : now; // undefined: the page hides the card
  // Also while the battery is being measured: better than nothing to show.
  if (!lastEnergy || now.at - lastEnergy.at >= IDLE_MS || now.at - lastEnergy.at < 100 || now.uj < lastEnergy.uj) {
    lastEnergy = now; // the page was just opened, or the counter went back to 0: measure for 0.1 s
    Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, 100);
    now = processorEnergy() || now;
  }
  const ms = now.at - lastEnergy.at;
  const watts = ms > 0 ? Math.round(Math.max(0, now.uj - lastEnergy.uj) / ms / 100) / 10 : 0;
  lastEnergy = now;
  return { of: 'processor', watts };
}

// --- Disk (the root file system) ---
function disk() {
  try {
    const s = fs.statfsSync('/');
    const total = s.blocks * s.bsize;
    return { total, used: total - s.bavail * s.bsize };
  } catch { return null; }
}

// --- Network: bytes received and sent since startup; the page turns them into a speed ---
// Only real network cards: what Docker's and Tailscale's virtual ones send leaves through a real one, and would count twice.
// shortcut: a router passes the same bytes through several real cards, pick one by name if that ever matters.
function network() {
  const cards = (read('/proc/net/dev') || '').split('\n').map((l) => l.split(':'))
    .filter(([name, bytes]) => bytes && fs.existsSync(`/sys/class/net/${name.trim()}/device`))
    .map(([, bytes]) => bytes.trim().split(/\s+/).map(Number));
  if (!cards.length) return undefined; // the page hides the cards
  return { down: cards.reduce((a, c) => a + c[0], 0), up: cards.reduce((a, c) => a + c[8], 0) };
}

// --- Docker containers: names from Docker's socket (every 10 s), RAM and CPU from each one's cgroup (cheap) ---
const SOCK = process.env.DOCKER_SOCK || '/var/run/docker.sock';
let containers = [];
let containersAt = 0;
const cgroupOf = new Map(); // container id -> its cgroup folder (found once)
const lastCtrCpu = new Map(); // id -> { usec, at }
function dockerGet(p) {
  return new Promise((resolve) => {
    const req = http.get({ socketPath: SOCK, path: p, timeout: 2000 }, (res) => {
      let body = '';
      res.on('data', (c) => { body += c; });
      res.on('end', () => { try { resolve(JSON.parse(body)); } catch { resolve(null); } });
    });
    req.on('error', () => resolve(null));
    req.on('timeout', () => { req.destroy(); resolve(null); });
  });
}
function findCgroup(id, dir = '/sys/fs/cgroup', depth = 0) {
  if (depth > 5) return null;
  let entries = [];
  try { entries = fs.readdirSync(dir, { withFileTypes: true }); } catch { return null; }
  for (const e of entries) if (e.isDirectory() && e.name === `docker-${id}.scope`) return path.join(dir, e.name);
  for (const e of entries) {
    if (!e.isDirectory() || !e.name.endsWith('.slice')) continue;
    const hit = findCgroup(id, path.join(dir, e.name), depth + 1);
    if (hit) return hit;
  }
  return null;
}
async function refreshContainers() {
  const list = await dockerGet('/containers/json');
  if (!Array.isArray(list)) { containers = fs.existsSync(SOCK) ? null : undefined; return; }
  containers = list.map((c) => ({ id: c.Id, name: (c.Names?.[0] || c.Id.slice(0, 12)).replace(/^\//, ''), state: c.Status }));
  containersAt = Date.now();
}
function dockerStats() {
  if (!containers) return containers; // null: no access to Docker; undefined: no Docker here, the page hides the card
  const now = Date.now();
  return containers.map((c) => {
    if (!cgroupOf.has(c.id)) cgroupOf.set(c.id, findCgroup(c.id));
    const cg = cgroupOf.get(c.id);
    // As `docker stats` counts it: memory in use less the file cache the kernel can drop (inactive_file).
    const current = cg ? num(path.join(cg, 'memory.current')) : null;
    const inactive = cg ? Number(((read(path.join(cg, 'memory.stat')) || '').match(/^inactive_file (\d+)/m) || [])[1] || 0) : 0;
    const mem = current === null ? null : Math.max(0, current - inactive);
    const max = cg ? read(path.join(cg, 'memory.max')) : null;
    const usec = cg ? Number(((read(path.join(cg, 'cpu.stat')) || '').match(/usage_usec (\d+)/) || [])[1]) : NaN;
    let cpu = null;
    const prev = lastCtrCpu.get(c.id);
    if (!Number.isNaN(usec)) {
      if (prev && now > prev.at) cpu = Math.round(((usec - prev.usec) / ((now - prev.at) * 1000)) * 1000) / 10; // % of one core
      lastCtrCpu.set(c.id, { usec, at: now });
    }
    return { name: c.name, state: c.state, mem, limit: max && max !== 'max' ? Number(max) : null, cpu };
  }).sort((a, b) => (b.mem || 0) - (a.mem || 0));
}

// --- The processes using the most RAM: the program's name only (never its command line, which can hold passwords);
// for node/python, the script it runs (tsc, vitest, server.js…), so a heavy check stands out. ---
const PAGE = 4096;
const RUNNERS = new Set(['node', 'python3', 'python', 'npm', 'npx', 'pnpm', 'MainThread']);
function scriptOf(args) {
  for (const a of args) {
    if (!a || /^(-u|-m|--.*=.*)$/s.test(a)) continue;
    return a.startsWith('-') ? undefined : a; // what follows can be code (-c, -e) or an option's value: either can hold a password
  }
}
function topProcesses(n = 8) {
  let pids = [];
  try { pids = fs.readdirSync('/proc').filter((p) => /^\d+$/.test(p)); } catch { return []; }
  const all = [];
  const least = Math.min(50 * 1024 * 1024, os.totalmem() / 100);
  for (const pid of pids) {
    const statm = read(`/proc/${pid}/statm`);
    if (!statm) continue;
    const rss = Number(statm.split(' ')[1]) * PAGE;
    if (rss < least) continue; // not worth listing
    let name = read(`/proc/${pid}/comm`) || pid;
    if (RUNNERS.has(name)) {
      const args = (read(`/proc/${pid}/cmdline`) || '').split('\0').slice(1);
      const script = scriptOf(args);
      if (script) name = `${name} · ${path.basename(script).replace(/\.(c|m)?js$/, '') === 'cli-default' ? 'tsup' : path.basename(script)}`;
    }
    all.push({ pid: Number(pid), name: name.slice(0, 40), rss });
  }
  return all.sort((a, b) => b.rss - a.rss).slice(0, n);
}

let snapshot = null;
let lastSeen = 0;
function sample() {
  const bat = battery();
  snapshot = {
    at: Date.now(),
    host: os.hostname(),
    uptime: os.uptime(),
    load: os.loadavg(),
    cpu: { ...cpuUse(), model: os.cpus()[0]?.model ?? '', count: os.cpus().length },
    ...memory(),
    temps: sensors('temp', 'c', 1000),
    fans: sensors('fan', 'rpm', 1),
    battery: bat && { ...bat, measurable: undefined },
    power: power(bat),
    disk: disk(),
    net: network(),
    docker: dockerStats(),
    top: topProcesses(),
  };
  if (Date.now() - containersAt > 10_000) refreshContainers();
}
// Sample on a timer only while the page was asked for recently; idle, it does nothing.
setInterval(() => { if (Date.now() - lastSeen < IDLE_MS) sample(); }, EVERY_MS).unref?.();

const PAGE_HTML = fs.readFileSync(path.join(__dirname, 'page.html'));

// There is no password, so only this computer, private networks (home Wi-Fi) and Tailscale get an answer.
const PRIVATE = new net.BlockList();
for (const [ip, bits] of [['127.0.0.0', 8], ['10.0.0.0', 8], ['172.16.0.0', 12], ['192.168.0.0', 16], ['169.254.0.0', 16],
  ['100.64.0.0', 10]]) PRIVATE.addSubnet(ip, bits, 'ipv4'); // the last one is Tailscale
for (const [ip, bits] of [['::1', 128], ['fe80::', 10], ['fc00::', 7]]) PRIVATE.addSubnet(ip, bits, 'ipv6');
function allowed(address) {
  const ip = (address || '').replace(/^::ffff:(?=\d+\.)/, '').replace(/%.*/, '');
  return net.isIP(ip) !== 0 && PRIVATE.check(ip, net.isIPv6(ip) ? 'ipv6' : 'ipv4');
}

// A website can point its own name at this computer and read the page through your browser ("DNS rebinding"). So only IP
// addresses and names that no website can have get an answer: those without a dot, and home network and Tailscale ones.
function localName(host) {
  const name = (host || '').replace(/:\d*$/, '').toLowerCase();
  return /^(\[.*|[^.]+)$/.test(name) || net.isIPv4(name) || /.\.(local|lan|home\.arpa|internal|ts\.net)$/.test(name);
}

const server = http.createServer((req, res) => {
  if (!localName(req.headers.host)) {
    res.writeHead(403, { 'Content-Type': 'text/plain' });
    return res.end("Open sysmon by this computer's IP address or its local name (see Security in the README)\n");
  }
  if (req.url === '/' || req.url === '/index.html') {
    res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8', 'Cache-Control': 'no-cache' });
    return res.end(PAGE_HTML);
  }
  if (req.url === '/api/stats') {
    if (!snapshot || Date.now() - lastSeen > IDLE_MS) sample();
    lastSeen = Date.now();
    res.writeHead(200, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store' });
    return res.end(JSON.stringify(snapshot));
  }
  res.writeHead(404, { 'Content-Type': 'text/plain' });
  res.end('Not found');
});
server.maxConnections = 1000; // about 4 MB, if someone opens that many and leaves them silent
server.headersTimeout = 5000;
server.on('connection', (socket) => { if (!allowed(socket.remoteAddress)) socket.destroy(); });
if (require.main === module) server.listen(PORT, HOST, () => console.log(`sysmon on http://${HOST}:${PORT}`));
module.exports = { allowed, hpFan, localName, scriptOf, server }; // for test.js
