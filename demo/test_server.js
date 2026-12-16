'use strict';

const assert = require('node:assert/strict');
const { spawn } = require('node:child_process');
const fs = require('node:fs');
const net = require('node:net');
const path = require('node:path');
const test = require('node:test');
const vm = require('node:vm');

async function unusedPort() {
  const listener = net.createServer();
  await new Promise((resolve, reject) => {
    listener.once('error', reject);
    listener.listen(0, '127.0.0.1', resolve);
  });
  const port = listener.address().port;
  await new Promise((resolve, reject) => listener.close((error) => error ? reject(error) : resolve()));
  return port;
}

test('local HTTP interface rejects untrusted or unknown test requests', { timeout: 15000 }, async () => {
  const port = await unusedPort();
  const origin = `http://127.0.0.1:${port}`;
  const child = spawn(process.execPath, [path.join(__dirname, 'server.js')], {
    env: { ...process.env, DEMO_PORT: String(port) },
    stdio: ['ignore', 'pipe', 'pipe'],
  });

  let errors = '';
  child.stderr.on('data', (data) => { errors += data; });
  try {
    let response;
    for (let attempt = 0; attempt < 100; attempt++) {
      try {
        response = await fetch(origin);
        break;
      } catch {
        if (child.exitCode !== null) throw new Error(`server exited: ${errors}`);
        await new Promise((resolve) => setTimeout(resolve, 50));
      }
    }
    assert.ok(response, `server failed to start: ${errors}`);
    assert.equal(response.status, 200);
    response = await fetch(`${origin}/api/run/ipc`, {
      method: 'POST', headers: { Origin: 'http://example.test', 'Content-Type': 'application/json' },
    });
    assert.equal(response.status, 403);
    response = await fetch(`${origin}/api/run/unknown`, {
      method: 'POST', headers: { Origin: origin, 'Content-Type': 'application/json' },
    });
    assert.equal(response.status, 404);
    response = await fetch(`${origin}/api/run/ipc`, {
      method: 'POST', headers: { Origin: origin, 'Content-Type': 'text/plain' },
    });
    assert.equal(response.status, 403);
    response = await fetch(`${origin}/api/control/release/1/20`, {
      method: 'POST', headers: { Origin: origin, 'Content-Type': 'application/json' },
    });
    assert.equal(response.status, 409);
    response = await fetch(`${origin}/api/control/acquire/1/19`, {
      method: 'POST', headers: { Origin: origin, 'Content-Type': 'application/json' },
    });
    assert.equal(response.status, 400);
  } finally {
    if (child.exitCode === null) {
      child.kill('SIGTERM');
      await new Promise((resolve) => child.once('close', resolve));
    }
  }
});

test('decrypted evidence is displayed without an unrelated packet summary', () => {
  const nodes = new Map();
  function element() {
    return {
      children: [], hidden: false, textContent: '',
      append(...items) { this.children.push(...items); },
      replaceChildren() { this.children = []; },
    };
  }
  const byId = (id) => {
    if (!nodes.has(id)) nodes.set(id, element());
    return nodes.get(id);
  };
  const source = fs.readFileSync(path.join(__dirname, 'public', 'app.js'), 'utf8');
  const start = source.indexOf('function evidenceTable(');
  const end = source.indexOf('function render()');
  assert.ok(start >= 0 && end > start);
  const context = vm.createContext({ byId, document: { createElement: element } });
  vm.runInContext(source.slice(start, end), context);
  context.renderStructuredEvidence({
    decrypted_summary: {
      streams: 1, packet_count: 1,
      packets: [{ frame: 1, time: '1.0', stream: 1, robot_id: 101, direction: 'client',
        source: '127.0.0.1', destination: '127.0.0.1', opcode: 1, request_id: 1,
        header_hex: 'header', crc: 'aa', calculated_crc: 'aa', crc_valid: true,
        payload: 'Authentication content redacted' }],
    },
  });
  assert.equal(byId('decrypted-evidence').hidden, false);
  assert.match(byId('decrypted-summary').children[0].textContent, /1/);
  assert.equal(byId('decrypted-rows').children.length, 1);
  context.renderStructuredEvidence(null);
  assert.equal(byId('decrypted-evidence').hidden, true);
});
