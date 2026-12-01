// Preview the page without a device: node web/preview.mjs [port]
// Serves index.html and a fake /api with the same format as the firmware,
// for this node and two others (one of them doesn't answer).
// LOCK=1 previews the no-password (read-only) mode.
import { createServer } from 'node:http';
import { readFileSync } from 'node:fs';

const port = +process.argv[2] || 8080, lock = !!process.env.LOCK;
// t: 0 bool, 1 int, 2 str, 3 enum. f: 1 secret, 2 reboot. lan: writable without a password.
const S = [
  { k: 'name', l: 'Name', g: 'Device', t: 2, m: 31, v: 'workshop-1' },
  { k: 'role', l: 'Role', g: 'Device', t: 3, n: 0, o: ['Sensor', 'Relay'], v: 0 },
  { k: 'pos.x', l: 'Position X', g: 'Device', t: 1, u: 'm', n: -1000, x: 1000, d: 3, v: 1.25 },
  { k: 'wifi.ssid', l: 'Wi-Fi network', g: 'Network', t: 2, m: 32, f: 2, v: 'studio' },
  { k: 'wifi.pass', l: 'Wi-Fi password', g: 'Network', t: 2, m: 63, f: 3, v: true },
  { k: 'wifi.tx', l: 'Wi-Fi TX power', g: 'Network', t: 1, u: 'dBm', n: 2, x: 20, p: [2, 8, 14, 20], f: 2, v: 20 },
  { k: 'mqtt.uri', l: 'Broker', g: 'MQTT', t: 2, m: 127, f: 2, v: 'mqtt://10.0.0.2' },
  { k: 'mqtt.pass', l: 'Password', g: 'MQTT', t: 2, m: 63, f: 3, v: false },
  { k: 'scan.active', l: 'Active scan', g: 'Sensing', t: 0, v: true, lan: 1 },
  { k: 'scan.ms', l: 'Scan interval', g: 'Sensing', t: 1, u: 'ms', n: 10, x: 10240, p: [30, 50, 100, 500], v: 100, lan: 1 },
  { k: 'mode', l: 'Mode', g: 'Sensing', t: 3, n: 0, o: ['Low power', 'Balanced', 'Fast', 'Max'], v: 1, lan: 1 },
  { k: 'led', l: 'Status LED', g: 'Display', t: 0, v: false, lan: 1 },
  { k: 'bright', l: 'Brightness', g: 'Display', t: 1, u: '%', n: 1, x: 100, v: 60, lan: 1 },
  { k: 'timeout', l: 'Screen off after', g: 'Display', t: 1, u: 's', n: 0, x: 3600, z: 'Never', v: 30, lan: 1 },
  { k: 'orient', l: 'Orientation', g: 'Display', t: 3, n: 0, o: ['Normal', 'Flipped'], v: 0, lan: 1 },
];
const SELF = 'a1b2c3d4e5f6';
const nodes = {
  [SELF]: { S, ip: '10.0.0.41' },
  '0a0b0c0d0e0f': { S: structuredClone(S), ip: '10.0.0.42' },
};
nodes['0a0b0c0d0e0f'].S[0].v = 'hall-2';
nodes['0a0b0c0d0e0f'].S[8].v = false;
const peers = [{ id: '0a0b0c0d0e0f', name: 'hall-2' }, { id: '0c0c0c0c0c0c', name: 'stage-3' }];
let down = 0;

const api = (id) => {
  const n = nodes[id], remote = id !== SELF;
  return JSON.stringify({
    node: id, name: n.S[0].v, lock: lock && !remote, info: { Firmware: '1.4.2', IP: n.ip },
    s: n.S.map(({ lan, ...s }) => ({ ...s, f: (s.f || 0) | (lock && !lan && !remote ? 4 : 0) })),
  });
};

function set(S, body, lock) {
  let reboot = false;
  const next = new Map();
  for (const [k, v] of new URLSearchParams(body)) {
    const s = S.find(s => s.k === k);
    if (!s) return `${k}: unknown setting`;
    if (lock && !s.lan) return `${s.l}: read-only without a web password`;
    if (s.t === 2) { if (v.length > s.m) return `${s.l}: too long`; next.set(s, s.f & 1 ? v !== '' : v); }
    else {
      const n = s.t === 0 ? +(v === '1' || v === 'true') : +v;
      if (Number.isNaN(n) || v === '') return `${s.l}: number expected`;
      if (s.t !== 0 && (n < s.n || n > (s.x ?? s.n + s.o.length - 1))) return `${s.l}: out of range`;
      next.set(s, s.t === 0 ? !!n : n);
    }
    reboot ||= !!(s.f & 2);
  }
  for (const [s, v] of next) s.v = v;
  return { reboot };
}

createServer((q, r) => {
  if (Date.now() < down) return q.socket.destroy();
  const u = new URL(q.url, 'http://x'), id = u.searchParams.get('n') || SELF;
  if (u.pathname === '/') return r.writeHead(200, { 'content-type': 'text/html' }).end(readFileSync(new URL('index.html', import.meta.url)));
  if (u.pathname === '/api/nodes') return r.writeHead(200, { 'content-type': 'application/json' })
    .end(JSON.stringify({ self: SELF, name: S[0].v, remote: !lock, peers: lock ? [] : peers.map(p => ({ ...p, name: nodes[p.id]?.S[0].v || p.name })) }));
  if (u.pathname !== '/api') return r.writeHead(404).end();
  if (id !== SELF && lock) return r.writeHead(403).end('Set a web password on this node to reach the others');
  if (!nodes[id]) return setTimeout(() => r.writeHead(502).end('No answer from stage-3'), 1500);
  if (q.method === 'GET') return setTimeout(() => r.writeHead(200, { 'content-type': 'application/json' }).end(api(id)), id === SELF ? 0 : 250);
  if (!q.headers['x-jcl']) return r.writeHead(403).end('X-Jcl header expected');
  let b = '';
  q.on('data', c => b += c).on('end', () => setTimeout(() => {
    const out = set(nodes[id].S, b, lock && id === SELF);
    if (typeof out === 'string') return r.writeHead(400, { 'content-type': 'text/plain' }).end(out);
    r.writeHead(200, { 'content-type': 'application/json' }).end(JSON.stringify(out));
    if (out.reboot && id === SELF) down = Date.now() + 4000;
  }, 300));
}).listen(port, () => console.log(`http://localhost:${port}/${lock ? ' (read-only)' : ''}`));
