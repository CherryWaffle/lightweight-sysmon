// Checks the address limit and the answers: node test.js
'use strict';
const assert = require('node:assert');
const fs = require('node:fs');
const http = require('node:http');
const os = require('node:os');
const path = require('node:path');
const { spawnSync } = require('node:child_process');
process.env.DOCKER_SOCK = '/nonexistent';
const { allowed, localName, scriptOf, server } = require('./server.js');

for (const ip of ['127.0.0.1', '10.0.0.1', '172.16.0.1', '172.31.255.255', '192.168.1.2', '169.254.1.1', '100.64.0.1',
  '100.127.255.255', '::1', 'fe80::1', 'fe80::1%eth0', 'fd7a:115c:a1e0::1', '::ffff:192.168.1.2']) assert(allowed(ip), `refused ${ip}`);
for (const ip of ['8.8.8.8', '11.0.0.1', '172.15.0.1', '172.32.0.1', '192.169.0.1', '169.253.0.1', '100.63.255.255',
  '100.128.0.1', '0.0.0.0', '::', '2001:db8::1', 'fec0::1', '::ffff:8.8.8.8', '', undefined]) assert(!allowed(ip), `allowed ${ip}`);

for (const name of ['127.0.0.1', '192.168.1.2:5199', '[::1]:5199', 'localhost:5199', 'my-pc', 'my-pc.LOCAL', 'my-pc.tail1.ts.net:5199']) {
  assert(localName(name), `refused the name ${name}`);
}
for (const name of ['example.com', 'example.com:5199', 'my-pc.example.com', '127.0.0.1.example.com', 'ts.net', 'xts.net', 'a.local.', '', undefined]) {
  assert(!localName(name), `answered the name ${name}`);
}

// Code given on the command line must not show; a script's name must.
for (const args of [['-c', 'secret'], ['-Bc', 'secret'], ['-', 'secret'], ['-pe', 'secret'], ['--eval', 'secret'], ['--token', 'secret'], ['--eval=secret'], ['-u']]) {
  assert.equal(scriptOf(args), undefined);
}
assert.equal(scriptOf(['--max-old-space-size=4096', '-u', '/a/app.js', 'secret']), '/a/app.js');

// A made-up HP fan chip, handed over as file 3 the way systemd does it.
const chip = path.join(os.tmpdir(), `sysmon-test-${process.pid}`);
const bytes = Buffer.alloc(256);
bytes[0x95] = 102;
fs.writeFileSync(chip, bytes);
const fd = fs.openSync(chip, 'r');
fs.unlinkSync(chip);
const fans = (env) => spawnSync(process.execPath, ['-p', "const { hpFan } = require('./server.js'); hpFan('1') + ' ' + hpFan('2')"],
  { cwd: __dirname, env, stdio: ['ignore', 'pipe', 'inherit', fd], encoding: 'utf8' }).stdout.trim();
assert.equal(fans({ LISTEN_FDS: '1' }), '2409 0');
assert.equal(fans({}), '0 0');

server.listen(0, '127.0.0.1', async () => {
  const get = (p) => fetch(`http://127.0.0.1:${server.address().port}${p}`);
  assert.equal(await (await get('/')).text(), fs.readFileSync(path.join(__dirname, 'page.html'), 'utf8'));
  assert.equal((await get('/nope')).status, 404);
  const asWebsite = (p) => new Promise((resolve) => {
    http.get({ port: server.address().port, host: '127.0.0.1', path: p, headers: { Host: 'example.com' } }, (res) => resolve(res.statusCode));
  });
  assert.equal(await asWebsite('/api/stats'), 403);
  const d = await (await get('/api/stats')).json();
  assert(d.ram.used > 0 && d.ram.used <= d.ram.total);
  assert.equal(d.cpu.cores.length, d.cpu.count);
  assert(!('docker' in d) || Array.isArray(d.docker)); // the first answer comes before Docker's
  assert(d.fans.every((f) => f.rpm >= 0 && f.label));
  assert([undefined, 'computer', 'processor'].includes(d.power?.of));
  const cards = fs.readdirSync('/sys/class/net').filter((n) => fs.existsSync(`/sys/class/net/${n}/device`));
  assert.equal('net' in d, cards.length > 0);
  for (const [way, file] of [['down', 'rx_bytes'], ['up', 'tx_bytes']]) {
    const now = cards.reduce((a, n) => a + Number(fs.readFileSync(`/sys/class/net/${n}/statistics/${file}`, 'utf8')), 0);
    if (cards.length) assert(now >= d.net[way] && now - d.net[way] < 1e8, `${way}: ${d.net[way]}, Linux says ${now}`);
  }
  console.log('all good');
  process.exit();
});
