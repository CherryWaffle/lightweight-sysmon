// Checks the address limit and the answers: node test.js
'use strict';
const assert = require('node:assert');
const fs = require('node:fs');
const path = require('node:path');
process.env.DOCKER_SOCK = '/nonexistent';
const { allowed, server } = require('./server.js');

for (const ip of ['127.0.0.1', '10.0.0.1', '172.16.0.1', '172.31.255.255', '192.168.1.2', '169.254.1.1', '100.64.0.1',
  '100.127.255.255', '::1', 'fe80::1', 'fe80::1%eth0', 'fd7a:115c:a1e0::1', '::ffff:192.168.1.2']) assert(allowed(ip), `refused ${ip}`);
for (const ip of ['8.8.8.8', '11.0.0.1', '172.15.0.1', '172.32.0.1', '192.169.0.1', '169.253.0.1', '100.63.255.255',
  '100.128.0.1', '0.0.0.0', '::', '2001:db8::1', 'fec0::1', '::ffff:8.8.8.8', '', undefined]) assert(!allowed(ip), `allowed ${ip}`);

server.listen(0, '127.0.0.1', async () => {
  const get = (p) => fetch(`http://127.0.0.1:${server.address().port}${p}`);
  assert.equal(await (await get('/')).text(), fs.readFileSync(path.join(__dirname, 'page.html'), 'utf8'));
  assert.equal((await get('/nope')).status, 404);
  const d = await (await get('/api/stats')).json();
  assert(d.ram.used > 0 && d.ram.used <= d.ram.total);
  assert.equal(d.cpu.cores.length, d.cpu.count);
  assert(!('docker' in d) || Array.isArray(d.docker)); // the first answer comes before Docker's
  assert(d.fans.every((f) => f.rpm >= 0 && f.label));
  assert([undefined, 'computer', 'processor'].includes(d.power?.of));
  console.log('all good');
  process.exit();
});
