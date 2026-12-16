'use strict';

const tabs = {
  live: {
    index: '01 / LIVE STATUS', mode: 'Existing server · read-only',
    title: 'Live System Status', description: 'Connect to the running server to view robot and shared-resource snapshots.',
    method: 'TLS 1.3 + HMAC read-only identity', criteria: 'Authentication succeeds and GET_SYSINFO is read',
    impact: 'Does not acquire or release leases', hint: 'Requires a running server, CA, and read-only observer certificate; connection and audit counters may increase.',
  },
  ipc: {
    index: '02 / INTER-PROCESS COMMUNICATION', mode: 'Existing server · demo resources',
    title: 'Cross-Process IPC State', description: 'Observe multiple worker processes and verify that separate connections see the same shared lease state.',
    method: 'Observe worker PIDs and cross-connection snapshots', criteria: 'Consistent state and exclusive resource ownership',
    impact: 'Uses demo resources and test identities', hint: 'Connect to the existing server, contend for the demo charger with dedicated IDs, and verify the state.',
  },
  lease: {
    index: '03 / LEASE POLICY', mode: 'Existing server · demo resources',
    title: 'Lease Exclusivity and Expiration', description: 'Reproduce concurrent resource contention, channel capacity, and reclamation after TTL expiration.',
    method: '100 simultaneous connections', criteria: 'Charger: 1/100; channel: 5/100',
    impact: '100 connections increase server load', hint: 'Use dedicated test IDs and demo resources, then wait for the TTL to expire.',
  },
  security: {
    index: '04 / SECURITY', mode: 'Existing server · fleet capture and negative tests',
    title: 'Protocol and Security', description: 'Capture traffic on the active fleet port and validate malformed requests against the same server.',
    method: 'tcpdump + TLS, CRC, and HMAC negative tests', criteria: 'Traffic is captured and negative tests pass',
    impact: 'Adds connections and security audit events', hint: 'Start the fleet and configure restricted capture permissions first; TLS payloads are not decrypted.',
  },
  reliability: {
    index: '05 / RELIABILITY', mode: 'Existing server · demo identity',
    title: 'Disconnect and Reconnect', description: 'Verify that a demo client can reauthenticate after disconnecting and that expired leases are reclaimed.',
    method: 'Heartbeat, reconnect, and TTL', criteria: 'Reconnect succeeds and TTL reclamation occurs',
    impact: 'Uses demo resources and test identities', hint: 'This test does not shut down the server and does not verify automatic fleet reconnection.',
  },
  stress: {
    index: '06 / CONCURRENCY', mode: 'Existing server · demo resources',
    title: '100-Thread Stress Test', description: 'Run the project’s existing C pthread stress-test client and display measured performance statistics.',
    method: '100 threads × 2 iterations', criteria: '200 completed, 0 failed',
    impact: '100 threads increase server load', hint: 'Use dedicated test IDs and demo resources; results vary by machine performance.',
  },
  control: {
    index: '07 / LIVE RVIZ CONTROL', mode: 'Existing server · modifies leases',
    title: 'Controlled RViz Lease Demo', description: 'Operate demo-only resources on the current server and observe marker changes in RViz.',
    method: 'Dedicated demo ID + 20-second lease', criteria: 'Confirmed in snapshot after server grant; can be released manually',
    impact: 'Does not occupy fleet resources', hint: '',
  },
  architecture: {
    index: '08 / ARCHITECTURE & PROTOCOL', mode: 'Existing server · capture and protocol tests',
    title: 'Modularity and Custom Protocol', description: 'Capture fleet-port traffic and inspect the shared library and LSv1 against the existing server.',
    method: 'tcpdump, ldd, and server Heartbeat', criteria: 'Traffic captured and protocol checks passed',
    impact: 'Test connections and passive capture', hint: 'TLS payloads are not decrypted; ldd shows libraries resolved by the runtime environment.',
  },
  decrypt: {
    index: '09 / DECRYPTED FLEET TRAFFIC', mode: 'Existing server · sensitive local diagnostics',
    title: 'Fleet Packet Decryption', description: 'Capture a newly established fleet TLS connection, decrypt it, and display LSv1 messages and CRCs.',
    method: 'tcpdump + session keys + tshark', criteria: 'Identify an authenticated fleet connection',
    impact: 'The fleet is temporarily interrupted; leases may expire', hint: 'Enable server demo mode first. Docker restarts the fleet automatically; in native mode, stop the fleet first and restart it manually within 30 seconds after starting this action.',
  },
};

const byId = (id) => document.getElementById(id);
let selected = 'live';
let running = false;
const results = {};
let controlLease = null;

function evidenceTable(headers, rows, caption) {
  const wrapper = document.createElement('div');
  wrapper.className = 'table-wrap';
  const table = document.createElement('table');
  table.className = 'evidence-table';
  const tableCaption = document.createElement('caption');
  tableCaption.textContent = caption;
  const head = document.createElement('thead');
  const headerRow = document.createElement('tr');
  for (const header of headers) {
    const cell = document.createElement('th');
    cell.scope = 'col';
    cell.textContent = header;
    headerRow.append(cell);
  }
  head.append(headerRow);
  const body = document.createElement('tbody');
  for (const row of rows) {
    const line = document.createElement('tr');
    for (const value of row) {
      const cell = document.createElement('td');
      cell.textContent = value == null ? '—' : String(value);
      line.append(cell);
    }
    body.append(line);
  }
  table.append(tableCaption, head, body);
  wrapper.append(table);
  return wrapper;
}

function renderStructuredEvidence(result) {
  const checks = byId('security-checks');
  const audit = byId('audit-summary');
  const packetSummary = byId('packet-summary');
  const packetRows = byId('packet-rows');
  checks.replaceChildren();
  audit.replaceChildren();
  packetSummary.replaceChildren();
  packetRows.replaceChildren();
  const securityChecks = result && Array.isArray(result.security_checks) ? result.security_checks : [];
  byId('security-evidence').hidden = !securityChecks.length;
  if (securityChecks.length) {
    const rows = securityChecks.map((check) => [
      check.label, check.operation, check.expected, check.observed, check.passed ? 'Passed' : 'Failed',
    ]);
    checks.append(evidenceTable(['Check', 'Operation', 'Expected result', 'Observed by test client', 'Result'], rows, 'Security checks'));
    if (Array.isArray(result.audit_events)) {
      const info = document.createElement('p');
      info.textContent = `Server audit events: ${result.audit_event_count} in this scope; showing the latest ${result.audit_events.length}. Events are filtered by ID. Observers may be shared by other processes, so timestamps alone cannot attribute an event to a specific connection. TLS/CRC shutdown events may not appear in this list.`;
      audit.append(info);
      if (result.audit_events.length) {
        audit.append(evidenceTable(
          ['Server time', 'Event', 'PID', 'Identity ID', 'OpCode', 'Status'],
          result.audit_events.map((event) => [
            event.time, event.event, event.pid, event.robot_id, event.opcode, event.status,
          ]),
          'Server audit events (raw JSONL below)',
        ));
      }
    }
  }
  const summary = result && result.packet_summary;
  byId('packet-evidence').hidden = !summary || !Array.isArray(summary.packets);
  if (!byId('packet-evidence').hidden) {
    const directions = { to_server: 0, from_server: 0, unknown: 0 };
    for (const packet of summary.packets) {
      if (Object.prototype.hasOwnProperty.call(directions, packet[5])) directions[packet[5]]++;
    }
    const info = document.createElement('p');
    info.className = 'packet-counts';
    info.textContent = `Captured ${summary.packet_count}; parsed ${summary.parsed_count}; unparsed ${summary.unparsed_count}. Among parsed packets: to :17077 ${directions.to_server}, from :17077 ${directions.from_server}, direction unknown ${directions.unknown}.`;
    packetSummary.append(info);
    if (summary.packets.length) {
      const labels = { to_server: '→ :17077', from_server: ':17077 →', unknown: 'Unknown' };
      packetRows.append(evidenceTable(
        ['Time (epoch seconds)', 'IP', 'Source', 'Destination', 'TCP length', 'Direction'],
        summary.packets.map(([timestamp, protocol, source, destination, length, direction]) =>
          [timestamp, protocol, source, destination, length, labels[direction] || 'Unknown']),
        'Packets parsed from raw tcpdump output',
      ));
    }
  }
  const decrypted = result && result.decrypted_summary;
  const decryptedSummary = byId('decrypted-summary');
  const decryptedRows = byId('decrypted-rows');
  decryptedSummary.replaceChildren();
  decryptedRows.replaceChildren();
  byId('decrypted-evidence').hidden = !decrypted || !Array.isArray(decrypted.packets);
  if (!byId('decrypted-evidence').hidden) {
    const info = document.createElement('p');
    info.textContent = `Authenticated fleet connections: ${decrypted.streams}; LSv1 messages: ${decrypted.packet_count}; displayed: ${decrypted.packets.length}.`;
    decryptedSummary.append(info);
    decryptedRows.append(evidenceTable(
      ['Handshake frame', 'Connection time (epoch seconds)', 'TCP stream', 'Robot ID', 'Direction', 'Source → destination', 'OpCode', 'Request ID', 'Server status', 'Header (hex)', 'CRC/recomputed', 'Decrypted payload (hex)'],
      decrypted.packets.map((packet) => [
        packet.frame, packet.time, packet.stream, packet.robot_id,
        packet.direction === 'client' ? 'Client → Server' : 'Server → Client',
        `${packet.source} → ${packet.destination}`, packet.opcode, packet.request_id, packet.status,
        packet.header_hex, `${packet.crc} / ${packet.calculated_crc} ${packet.crc_valid ? 'Match' : 'Mismatch'}`,
        packet.opcode === 1 ? packet.payload :
          `${packet.payload || '(empty)'}${packet.payload_truncated ? '… (truncated)' : ''}`,
      ]), 'LSv1 messages reassembled from decrypted TCP streams',
    ));
  }
}

function render() {
  const tab = tabs[selected];
  for (const key of ['index', 'mode', 'title', 'description', 'method', 'criteria', 'impact']) {
    byId(key).textContent = tab[key];
  }
  byId('run-hint').textContent = tab.hint;
  byId('run-card').hidden = selected === 'control';
  byId('control-card').hidden = selected !== 'control';
  byId('shutdown').hidden = selected !== 'reliability';
  byId('shutdown-hint').hidden = selected !== 'reliability';
  byId('control-state').textContent = controlLease ?
    `Held by this website: ${controlLease.type === '1' ? 'charger' : 'channel'} ${controlLease.index}, lease ${controlLease.id}; the lease may have expired.` :
    'This website has no demo lease available for manual release.';
  document.querySelectorAll('[data-tab]').forEach((button) => {
    const current = button.dataset.tab === selected;
    button.classList.toggle('selected', current);
    if (current) button.setAttribute('aria-current', 'page');
    else button.removeAttribute('aria-current');
  });
  const result = results[selected];
  renderStructuredEvidence(result && !result.running ? result : null);
  byId('details').replaceChildren();
  byId('output-sections').replaceChildren();
  byId('evidence-empty').hidden = false;
  byId('evidence-empty').textContent = result && result.running ?
    'Verification is running; output will appear when the process exits.' :
    'No process output is available yet. After execution, records will be shown by source; available error details are retained on failure.';
  byId('empty').textContent = selected === 'control' ?
    'After confirming the operation, the server response and verification evidence will appear here.' :
    'Select “Run verification” to see the actual result and supporting evidence here.';
  byId('empty').hidden = Boolean(result);
  byId('duration').textContent = '';
  byId('run-time').textContent = '';
  byId('result-dot').className = 'result-dot';
  byId('result-status').textContent = 'Not run';
  if (result) {
    byId('result-status').textContent = result.running ? 'Running…' : result.ok ? 'Passed' : 'Failed';
    byId('result-dot').classList.add(result.running ? 'pending' : result.ok ? 'passed' : 'failed');
    const details = result.running ? ['Verification is running. Please wait.'] :
      result.ok ? result.details : [result.error || 'No error message was returned.'];
    for (const detail of details) {
      const item = document.createElement('li');
      item.textContent = detail;
      byId('details').append(item);
    }
    if (Number.isFinite(result.duration_ms)) {
      byId('duration').textContent = `Duration: ${(result.duration_ms / 1000).toFixed(2)} seconds`;
    }
    if (result.startedAt) {
      byId('run-time').textContent = `This request: ${result.startedAt}${result.endedAt ? ` → ${result.endedAt}` : ' → running'} (browser local time)`;
    }
    if (!result.running) {
      for (const [label, source, output] of [
        ['Executed command', 'NODE → PYTHON', result.command],
        ['Fleet-port packet capture', 'TCPDUMP · LIVE TRAFFIC', result.capture_log],
        ['Test flow and client output', 'PYTHON STDERR', result.runner_stderr],
        ['Server log', 'SERVER LOG', result.server_log],
        ...(Array.isArray(result.source_code) ? result.source_code.map((source) =>
          [source.label, 'SOURCE CODE', source.text]) : []),
        ['Raw test-process response', 'PYTHON STDOUT / JSON', result.runner_stdout],
      ]) {
        if (!output) continue;
        byId('evidence-empty').hidden = true;
        const panel = document.createElement('section');
        panel.className = 'log-panel';
        const heading = document.createElement('div');
        heading.className = 'log-header';
        const title = document.createElement('h4');
        title.textContent = label;
        const tag = document.createElement('span');
        tag.textContent = source;
        const block = document.createElement('pre');
        block.textContent = output;
        heading.append(title, tag);
        panel.append(heading, block);
        byId('output-sections').append(panel);
      }
    }
  }
  byId('run').disabled = running;
  byId('shutdown').disabled = running;
  byId('acquire').disabled = running;
  byId('release').disabled = running || !controlLease;
  byId('run').firstChild.textContent = running ? 'Verification running ' : 'Run verification ';
}

document.querySelectorAll('[data-tab]').forEach((button) => {
  button.addEventListener('click', () => {
    selected = button.dataset.tab;
    render();
    if (selected === 'control') updateControlState();
  });
});

function updateResourceIndices() {
  const select = byId('resource-index');
  select.replaceChildren();
  const index = byId('resource-type').value === '1' ? '20' : '15';
  const option = document.createElement('option');
  option.value = index;
  option.textContent = index;
  select.append(option);
}

async function updateControlState() {
  try {
    const response = await fetch('/api/control-state');
    if (!response.ok) throw new Error(`HTTP ${response.status}`);
    const state = await response.json();
    controlLease = state.lease;
    render();
  } catch (error) {
    results.control = { ok: false, error: `Unable to read operation status: ${error.message}` };
    render();
  }
}

async function control(action) {
  if (running) return;
  const type = byId('resource-type').value;
  const index = byId('resource-index').value;
  const name = type === '1' ? 'demo charger' : 'demo channel';
  const operation = action === 'acquire' ? 'acquire a 20-second lease' : 'release this website’s demo lease';
  if (!window.confirm(`About to ${operation} for ${name} ${index} on the existing server. Continue?`)) return;
  const startedAt = new Date().toLocaleString();
  running = true;
  results.control = { running: true, startedAt };
  render();
  try {
    const response = await fetch(`/api/control/${action}/${type}/${index}`, {
      method: 'POST', headers: { 'Content-Type': 'application/json' },
    });
    const result = await response.json();
    results.control = response.ok && result.ok ? result :
      { ...result, ok: false, error: result.error || `HTTP ${response.status}` };
    if ('control_lease' in result) controlLease = result.control_lease;
  } catch (error) {
    results.control = { ok: false, error: `Unable to retrieve operation result: ${error.message}` };
  } finally {
    results.control.startedAt = startedAt;
    results.control.endedAt = new Date().toLocaleString();
    running = false;
    render();
  }
}

byId('resource-type').addEventListener('change', updateResourceIndices);
byId('acquire').addEventListener('click', () => control('acquire'));
byId('release').addEventListener('click', () => control('release'));
updateResourceIndices();

async function runScenario(scenario, resultKey) {
  if (running) return;
  const startedAt = new Date().toLocaleString();
  running = true;
  results[resultKey] = { running: true, startedAt };
  render();
  try {
    const response = await fetch(`/api/run/${scenario}`, {
      method: 'POST', headers: { 'Content-Type': 'application/json' },
    });
    const result = await response.json();
    results[resultKey] = response.ok && result.ok ? result :
      { ...result, ok: false, error: result.error || `HTTP ${response.status}` };
  } catch (error) {
    results[resultKey] = { ok: false, error: `Unable to retrieve verification result: ${error.message}` };
  } finally {
    results[resultKey].startedAt = startedAt;
    results[resultKey].endedAt = new Date().toLocaleString();
    running = false;
    render();
  }
}

byId('run').addEventListener('click', () => {
  if (selected === 'decrypt' && !window.confirm(
    'This enables sensitive TLS session-key capture. Docker mode restarts the fleet; in native mode, stop the fleet first and restart it manually within 30 seconds after starting this action. Leases may expire. Continue?')) return;
  runScenario(selected, selected);
});
byId('shutdown').addEventListener('click', () => {
  if (running) return;
  if (!window.confirm('This will stop the existing Docker server, interrupt the fleet, and clear all current leases. Continue?')) return;
  if (!window.confirm('Confirm again: the test will attempt to restart the server and fleet, but recovery may fail. Run it?')) return;
  controlLease = null;
  runScenario('shutdown', 'reliability');
});

render();
