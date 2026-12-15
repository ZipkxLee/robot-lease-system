'use strict';

const http = require('node:http');
const path = require('node:path');
const fs = require('node:fs');
const { spawn } = require('node:child_process');

const HOST = '127.0.0.1';
const PORT = Number(process.env.DEMO_PORT || 3000);
const SCENARIOS = new Set(['live', 'ipc', 'lease', 'security', 'reliability', 'stress', 'architecture', 'shutdown', 'decrypt']);
const FILES = {
  '/': ['index.html', 'text/html; charset=utf-8'],
  '/app.js': ['app.js', 'text/javascript; charset=utf-8'],
  '/style.css': ['style.css', 'text/css; charset=utf-8'],
};

if (!Number.isInteger(PORT) || PORT < 1 || PORT > 65535) {
  console.error('DEMO_PORT must be an integer between 1 and 65535.');
  process.exit(1);
}

let active = null;
let controlLease = null;

function reply(res, status, value) {
  res.writeHead(status, { 'Content-Type': 'application/json; charset=utf-8' });
  res.end(JSON.stringify(value));
}

function runScenario(name, extraArgs = []) {
  return new Promise((resolve) => {
    const args = ['-E', '-B', path.join(__dirname, 'runner.py'), name, ...extraArgs];
    const command = ['python3', ...args].map((arg) => JSON.stringify(arg)).join(' ');
    const child = spawn('python3', args, {
      cwd: path.dirname(__dirname),
      stdio: ['ignore', 'pipe', 'pipe'],
      detached: true,
    });
    active = child;
    let stdout = '';
    let stderr = '';
    let stdoutTruncated = false;
    let stderrTruncated = false;
    let timedOut = false;
    let killTimer;
    const timer = setTimeout(() => {
      timedOut = true;
      child.kill('SIGTERM');
      killTimer = setTimeout(() => {
        if (child.exitCode === null && child.pid) {
          try {
            process.kill(-child.pid, 'SIGKILL');
          } catch (error) {
            if (error.code !== 'ESRCH') console.error('Unable to stop test process group:', error.message);
          }
        }
      }, name === 'shutdown' ? 150000 : 12000);
    }, name === 'shutdown' ? 240000 : name === 'decrypt' ? 180000 : 90000);

    child.stdout.setEncoding('utf8');
    child.stderr.setEncoding('utf8');
    child.stdout.on('data', (chunk) => {
      stdout += chunk;
      if (stdout.length > 65536) {
        stdoutTruncated = true;
        stdout = stdout.slice(-65536);
      }
    });
    child.stderr.on('data', (chunk) => {
      stderr += chunk;
      if (stderr.length > 8192) {
        stderrTruncated = true;
        stderr = stderr.slice(-8192);
      }
    });
    child.on('error', (error) => { stderr += error.message; });
    child.on('close', (code) => {
      clearTimeout(timer);
      clearTimeout(killTimer);
      active = null;
      const displayedStdout = (stdoutTruncated ? '[stdout 已截斷，僅顯示最後 65536 字元]\n' : '') + stdout;
      const displayedStderr = (stderrTruncated ? '[stderr 已截斷，僅顯示最後 8192 字元]\n' : '') + stderr;
      if (timedOut) {
        resolve({ ok: false, error: '驗證逾時，已要求測試程序停止。',
          command, runner_stdout: displayedStdout, runner_stderr: displayedStderr });
        return;
      }
      try {
        if (stdoutTruncated) throw new Error('runner stdout exceeded limit');
        const result = JSON.parse(stdout);
        if (typeof result.ok !== 'boolean' || result.scenario !== name ||
            (result.ok && (code !== 0 || !Array.isArray(result.details)))) {
          throw new Error('inconsistent runner result');
        }
        resolve({ ...result, command, runner_stdout: displayedStdout, runner_stderr: displayedStderr });
      } catch {
        resolve({ ok: false, error: stdoutTruncated ? '測試輸出過長，無法判定結果。' :
          `測試程序失敗或輸出格式錯誤（結束碼 ${code}）。`,
          command, runner_stdout: displayedStdout, runner_stderr: displayedStderr });
      }
    });
  });
}

const server = http.createServer(async (req, res) => {
  res.setHeader('X-Content-Type-Options', 'nosniff');
  res.setHeader('Cache-Control', 'no-store');
  res.setHeader('Content-Security-Policy',
    "default-src 'self'; base-uri 'none'; frame-ancestors 'none'; form-action 'none'");
  if (req.headers.host !== `${HOST}:${PORT}`) {
    reply(res, 403, { ok: false, error: '請使用 127.0.0.1 開啟此網站。' });
    return;
  }
  let url;
  try {
    url = new URL(req.url, `http://${HOST}:${PORT}`);
  } catch {
    reply(res, 400, { ok: false, error: '無效的請求網址。' });
    return;
  }
  if (req.method === 'GET' && FILES[url.pathname]) {
    const [file, type] = FILES[url.pathname];
    fs.readFile(path.join(__dirname, 'public', file), (error, data) => {
      if (error) {
        reply(res, 500, { ok: false, error: '無法讀取網站檔案。' });
        return;
      }
      res.writeHead(200, { 'Content-Type': type });
      res.end(data);
    });
    return;
  }
  if (req.method === 'GET' && url.pathname === '/api/control-state') {
    if (controlLease && Date.now() >= controlLease.forgetAfter) controlLease = null;
    reply(res, 200, { ok: true, lease: controlLease });
    return;
  }
  if (req.method === 'POST' &&
      (url.pathname.startsWith('/api/run/') || url.pathname.startsWith('/api/control/'))) {
    if (req.headers.origin !== `http://${HOST}:${PORT}` ||
        req.headers['content-type'] !== 'application/json' ||
        req.headers['content-length'] !== '0') {
      reply(res, 403, { ok: false, error: '請從本機展示頁面執行測試。' });
      return;
    }
    if (active) {
      reply(res, 409, { ok: false, error: '另一項驗證正在執行，請等待完成。' });
      return;
    }
    if (url.pathname.startsWith('/api/run/')) {
      const name = url.pathname.slice('/api/run/'.length);
      if (!SCENARIOS.has(name)) {
        reply(res, 404, { ok: false, error: '未知的驗證項目。' });
        return;
      }
      const result = await runScenario(name);
      if (name === 'shutdown') controlLease = null;
      reply(res, result.ok ? 200 : 500, result);
      return;
    }
    const match = /^\/api\/control\/(acquire|release)\/([12])\/(\d{1,2})$/.exec(url.pathname);
    if (!match || (match[2] === '1' ? match[3] !== '20' : match[3] !== '15')) {
      reply(res, 400, { ok: false, error: '僅可操作展示充電樁 20 或展示通道 15。' });
      return;
    }
    const [, action, type, index] = match;
    if (controlLease && Date.now() >= controlLease.forgetAfter) controlLease = null;
    if (action === 'acquire' && controlLease) {
      reply(res, 409, { ok: false, error: '本網站已有展示租約，請先釋放或等待到期。' });
      return;
    }
    if (action === 'release' &&
        (!controlLease || controlLease.type !== type || controlLease.index !== index)) {
      reply(res, 409, { ok: false, error: '本網站沒有此資源的展示租約；不會釋放其他租約。' });
      return;
    }
    const args = ['--resource-type', type, '--resource-index', index];
    if (action === 'release') args.push('--lease-id', controlLease.id);
    const result = await runScenario(`control-${action}`, args);
    if (action === 'acquire' && typeof result.lease_id === 'string' &&
        /^[1-9]\d{0,19}$/.test(result.lease_id)) {
      controlLease = { id: result.lease_id, type, index, forgetAfter: Date.now() + 20000 };
    }
    if (action === 'release' && result.released === true) controlLease = null;
    result.control_lease = controlLease;
    reply(res, result.ok ? 200 : 500, result);
    return;
  }
  reply(res, 404, { ok: false, error: '找不到頁面。' });
});

server.listen(PORT, HOST, () => {
  console.log(`Lease 展示平台：http://${HOST}:${PORT}`);
  console.log('僅接受本機連線。Ctrl+C 停止；執行中的隔離測試會先清理。');
});

function shutdown() {
  server.close();
  if (active) active.kill('SIGTERM');
}
process.on('SIGINT', shutdown);
process.on('SIGTERM', shutdown);
