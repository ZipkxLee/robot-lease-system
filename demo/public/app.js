'use strict';

const tabs = {
  live: {
    index: '01 / LIVE STATUS', mode: '既有 Server · 唯讀',
    title: '即時系統狀態', description: '連接目前執行中的 Server，查看機器人與共享資源快照。',
    method: 'TLS 1.3 + HMAC 唯讀身分', criteria: '驗證成功並讀取 GET_SYSINFO',
    impact: '不申請或釋放租約', hint: '需要已啟動的 Server、CA 與唯讀觀察者憑證；連線及稽核計數可能增加。',
  },
  ipc: {
    index: '02 / INTER-PROCESS COMMUNICATION', mode: '既有 Server · 展示資源',
    title: 'IPC 跨行程狀態同步', description: '觀察多個 worker 行程，驗證不同連線是否能看到同一份共享租約狀態。',
    method: '觀察 worker PID 與跨連線快照', criteria: '狀態一致、資源互斥',
    impact: '使用展示資源與測試身分', hint: '連接既有 Server，以專用 ID 競爭展示充電樁並確認狀態。',
  },
  lease: {
    index: '03 / LEASE POLICY', mode: '既有 Server · 展示資源',
    title: '租約互斥與期限', description: '重現高併發資源競爭、通道容量及 TTL 過期後的回收。',
    method: '100 個連線同時競爭', criteria: '充電樁 1／100，通道 5／100',
    impact: '100 個連線會增加 Server 負載', hint: '使用專用測試 ID 和展示資源，並等待 TTL 到期。',
  },
  security: {
    index: '04 / SECURITY', mode: '既有 Server · 車隊擷取與負向測試',
    title: '協定與安全性', description: '擷取正在運作的車隊埠流量，並對同一個 Server 驗證不合法請求。',
    method: 'tcpdump + TLS、CRC、HMAC 負向測試', criteria: '擷取到流量且負向測試通過',
    impact: '連線及安全稽核紀錄增加', hint: '需先啟動車隊並設定受限擷取權限；TLS 載荷不會解密。',
  },
  reliability: {
    index: '05 / RELIABILITY', mode: '既有 Server · 展示身分',
    title: '斷線與重新連線', description: '驗證展示 Client 斷線後可重新驗證，以及租約到期回收。',
    method: 'Heartbeat、重新連線、TTL', criteria: '重連成功、TTL 回收',
    impact: '使用展示資源與測試身分', hint: '此測試不會關閉 Server，也不代表已測試車隊自動重連。',
  },
  stress: {
    index: '06 / CONCURRENCY', mode: '既有 Server · 展示資源',
    title: '100 執行緒壓力測試', description: '執行專案原有 C pthread 壓測 Client，呈現真實效能統計。',
    method: '100 threads × 2 iterations', criteria: '200 次完成、0 次失敗',
    impact: '100 個執行緒會增加 Server 負載', hint: '使用專用測試 ID 和展示資源；結果數值依電腦效能而異。',
  },
  control: {
    index: '07 / LIVE RVIZ CONTROL', mode: '既有 Server · 會改變租約',
    title: 'RViz 受控租約展示', description: '操作目前 Server 的展示專用資源，在 RViz 觀察標記變化。',
    method: '專屬展示 ID + 20 秒租約', criteria: 'Server 核發後快照確認；可手動釋放',
    impact: '不佔用車隊資源', hint: '',
  },
  architecture: {
    index: '08 / ARCHITECTURE & PROTOCOL', mode: '既有 Server · 擷取與協定測試',
    title: '模組化與自訂協定', description: '擷取車隊埠流量，並對既有 Server 檢查共用函式庫與 LSv1。',
    method: 'tcpdump、ldd 與 Server Heartbeat', criteria: '擷取到流量且協定檢查通過',
    impact: '測試連線與被動擷取', hint: 'TLS 載荷不會解密；ldd 顯示執行環境解析的函式庫。',
  },
  decrypt: {
    index: '09 / DECRYPTED FLEET TRAFFIC', mode: '既有 Server · 本機敏感診斷',
    title: '車隊封包解密', description: '擷取新建立的實際車隊 TLS 連線，解密並顯示 LSv1 訊息與 CRC。',
    method: 'tcpdump + 階段金鑰 + tshark', criteria: '辨識已認證的車隊連線',
    impact: '車隊會暫時中斷；租約可能到期', hint: '需要先啟用 Server 展示模式。Docker 會自動重啟車隊；原生模式請先停止車隊，按鈕執行後在 30 秒內手動啟動。',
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
      check.label, check.operation, check.expected, check.observed, check.passed ? '通過' : '未通過',
    ]);
    checks.append(evidenceTable(['項目', '實際操作', '預期結果', '測試端觀察', '判定'], rows, '逐項安全驗證'));
    if (Array.isArray(result.audit_events)) {
      const info = document.createElement('p');
      info.textContent = `Server 稽核紀錄：本次範圍共 ${result.audit_event_count} 筆，以下列出最後 ${result.audit_events.length} 筆。事件依 ID 過濾；觀察者可能由其他程序共用，不能單憑時間將事件歸屬特定連線。TLS／CRC 關閉事件不一定出現在此清單。`;
      audit.append(info);
      if (result.audit_events.length) {
        audit.append(evidenceTable(
          ['Server 時間', '事件', 'PID', '身分 ID', 'OpCode', 'Status'],
          result.audit_events.map((event) => [
            event.time, event.event, event.pid, event.robot_id, event.opcode, event.status,
          ]),
          'Server 稽核事件（原始 JSONL 見下方）',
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
    info.textContent = `擷取 ${summary.packet_count} 筆；可解析 ${summary.parsed_count} 筆，未解析 ${summary.unparsed_count} 筆。可解析項目中：送往 :17077 ${directions.to_server}、來自 :17077 ${directions.from_server}、方向不明 ${directions.unknown}。`;
    packetSummary.append(info);
    if (summary.packets.length) {
      const labels = { to_server: '→ :17077', from_server: ':17077 →', unknown: '不明' };
      packetRows.append(evidenceTable(
        ['時間（epoch 秒）', 'IP', '來源', '目的地', 'TCP 長度', '方向'],
        summary.packets.map(([timestamp, protocol, source, destination, length, direction]) =>
          [timestamp, protocol, source, destination, length, labels[direction] || '不明']),
        '依 tcpdump 原始輸出解析的封包',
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
    info.textContent = `已認證車隊連線 ${decrypted.streams} 條；LSv1 訊息 ${decrypted.packet_count} 個；顯示 ${decrypted.packets.length} 個。`;
    decryptedSummary.append(info);
    decryptedRows.append(evidenceTable(
      ['握手影格', '連線時間（epoch 秒）', 'TCP 串流', '機器人 ID', '方向', '來源 → 目的', 'OpCode', 'Request ID', 'Server Status', 'Header（hex）', 'CRC／重算', '解密 Payload（hex）'],
      decrypted.packets.map((packet) => [
        packet.frame, packet.time, packet.stream, packet.robot_id,
        packet.direction === 'client' ? 'Client → Server' : 'Server → Client',
        `${packet.source} → ${packet.destination}`, packet.opcode, packet.request_id, packet.status,
        packet.header_hex, `${packet.crc} / ${packet.calculated_crc} ${packet.crc_valid ? '一致' : '不一致'}`,
        packet.opcode === 1 ? packet.payload :
          `${packet.payload || '（空）'}${packet.payload_truncated ? '…（截斷）' : ''}`,
      ]), '由解密 TCP 串流重組的 LSv1 訊息',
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
    `本網站持有：${controlLease.type === '1' ? '充電樁' : '通道'} ${controlLease.index}，租約 ${controlLease.id}；租約可能已到期。` :
    '本網站目前沒有可手動釋放的展示租約。';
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
    '驗證執行中；程序結束後顯示本次輸出。' :
    '目前沒有可顯示的程序輸出。執行後將依來源顯示紀錄；失敗時也會保留可取得的錯誤。';
  byId('empty').textContent = selected === 'control' ?
    '確認操作後，這裡會顯示 Server 的回覆及驗證依據。' :
    '按下「執行驗證」後，這裡會顯示實際結果與判定依據。';
  byId('empty').hidden = Boolean(result);
  byId('duration').textContent = '';
  byId('run-time').textContent = '';
  byId('result-dot').className = 'result-dot';
  byId('result-status').textContent = '尚未執行';
  if (result) {
    byId('result-status').textContent = result.running ? '執行中…' : result.ok ? '通過' : '未通過';
    byId('result-dot').classList.add(result.running ? 'pending' : result.ok ? 'passed' : 'failed');
    const details = result.running ? ['正在執行真實驗證，請稍候。'] :
      result.ok ? result.details : [result.error || '未取得錯誤訊息。'];
    for (const detail of details) {
      const item = document.createElement('li');
      item.textContent = detail;
      byId('details').append(item);
    }
    if (Number.isFinite(result.duration_ms)) {
      byId('duration').textContent = `耗時 ${(result.duration_ms / 1000).toFixed(2)} 秒`;
    }
    if (result.startedAt) {
      byId('run-time').textContent = `本次請求：${result.startedAt}${result.endedAt ? ` → ${result.endedAt}` : ' → 執行中'}（瀏覽器本地時間）`;
    }
    if (!result.running) {
      for (const [label, source, output] of [
        ['實際執行命令', 'NODE → PYTHON', result.command],
        ['車隊埠封包擷取', 'TCPDUMP · 真實流量', result.capture_log],
        ['測試流程與 Client 輸出', 'PYTHON STDERR', result.runner_stderr],
        ['Server 日誌', 'SERVER LOG', result.server_log],
        ...(Array.isArray(result.source_code) ? result.source_code.map((source) =>
          [source.label, 'SOURCE CODE', source.text]) : []),
        ['測試程序原始回傳', 'PYTHON STDOUT / JSON', result.runner_stdout],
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
  byId('run').firstChild.textContent = running ? '驗證進行中 ' : '執行驗證 ';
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
    results.control = { ok: false, error: `無法讀取操作狀態：${error.message}` };
    render();
  }
}

async function control(action) {
  if (running) return;
  const type = byId('resource-type').value;
  const index = byId('resource-index').value;
  const name = type === '1' ? '展示充電樁' : '展示通道';
  const operation = action === 'acquire' ? '申請 20 秒租約' : '釋放本網站的展示租約';
  if (!window.confirm(`即將對現有 Server 的${name} ${index} ${operation}。確定繼續？`)) return;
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
    results.control = { ok: false, error: `無法取得操作結果：${error.message}` };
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
    results[resultKey] = { ok: false, error: `無法取得驗證結果：${error.message}` };
  } finally {
    results[resultKey].startedAt = startedAt;
    results[resultKey].endedAt = new Date().toLocaleString();
    running = false;
    render();
  }
}

byId('run').addEventListener('click', () => {
  if (selected === 'decrypt' && !window.confirm(
    '將啟用敏感的 TLS 階段金鑰擷取。Docker 模式會重新啟動車隊；原生模式請先停止車隊，並在按鈕執行後 30 秒內手動啟動。租約可能到期，確定繼續？')) return;
  runScenario(selected, selected);
});
byId('shutdown').addEventListener('click', () => {
  if (running) return;
  if (!window.confirm('將停止現有 Docker Server 和中斷車隊，並清除所有現有租約。是否繼續？')) return;
  if (!window.confirm('再次確認：測試會嘗試重新啟動 Server 和車隊，但恢復仍可能失敗。確定執行？')) return;
  controlLease = null;
  runScenario('shutdown', 'reliability');
});

render();
