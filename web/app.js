'use strict';

const $ = (id) => document.getElementById(id);

function setHealth(ok, text) {
  const el = $('health');
  el.textContent = text;
  el.className = 'health ' + (ok ? 'ok' : 'bad');
}

async function checkHealth() {
  try {
    const r = await fetch('/api/health');
    const j = await r.json();
    setHealth(r.ok && j.ok, '服务在线');
  } catch (e) {
    setHealth(false, '服务不可达');
  }
}

function showJson(el, obj) {
  el.textContent = JSON.stringify(obj, null, 2);
}

async function putVersion() {
  const key = parseInt($('put-key').value, 10);
  const ver = parseInt($('put-ver').value, 10);
  const val = parseInt($('put-val').value, 10);
  const out = $('put-out');
  if (!Number.isFinite(key) || !Number.isFinite(ver) || !Number.isFinite(val)) {
    out.textContent = '请输入合法整数';
    return;
  }
  $('put-btn').disabled = true;
  try {
    const r = await fetch(`/api/keys/${key}/versions/${ver}`, {
      method: 'PUT',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ val })
    });
    const j = await r.json().catch(() => ({}));
    showJson(out, { http: r.status, ...j });
    if (r.ok) loadHistory();
  } catch (e) {
    out.textContent = '请求失败: ' + e;
  } finally {
    $('put-btn').disabled = false;
  }
}

async function getVersion() {
  const key = parseInt($('get-key').value, 10);
  const ver = parseInt($('get-ver').value, 10);
  const card = $('get-result');
  const out = $('get-out');
  if (!Number.isFinite(key) || !Number.isFinite(ver)) {
    card.textContent = '请输入合法的 key / version';
    card.className = 'result bad';
    return;
  }
  $('get-btn').disabled = true;
  try {
    const r = await fetch(`/api/keys/${key}/versions/${ver}`);
    const j = await r.json().catch(() => ({}));
    showJson(out, { http: r.status, ...j });
    if (r.ok) {
      card.textContent = `key=${j.key}  ver=${j.ver}  →  val=${j.val}`;
      card.className = 'result ok';
    } else if (r.status === 404) {
      card.textContent = `版本不存在：key=${key} ver=${ver}（读不到，符合契约）`;
      card.className = 'result miss';
    } else {
      card.textContent = '读取失败 HTTP ' + r.status;
      card.className = 'result bad';
    }
  } catch (e) {
    card.textContent = '请求失败: ' + e;
    card.className = 'result bad';
  } finally {
    $('get-btn').disabled = false;
  }
}

async function loadHistory() {
  const key = parseInt($('list-key').value, 10);
  const body = $('history-body');
  if (!Number.isFinite(key)) return;
  body.innerHTML = '<tr><td colspan="3" class="muted">加载中…</td></tr>';
  try {
    const r = await fetch(`/api/keys/${key}/versions`);
    const j = await r.json();
    const rows = j.versions || [];
    if (rows.length === 0) {
      body.innerHTML = '<tr><td colspan="3" class="muted">该键还没有任何版本</td></tr>';
      return;
    }
    body.innerHTML = rows.map((row) => `
      <tr>
        <td class="num">${row.ver}</td>
        <td class="num strong">${row.val}</td>
        <td><button class="link" data-ver="${row.ver}">按此版本读</button></td>
      </tr>`).join('');
    body.querySelectorAll('button[data-ver]').forEach((btn) => {
      btn.addEventListener('click', () => {
        $('get-key').value = key;
        $('get-ver').value = btn.getAttribute('data-ver');
        getVersion();
      });
    });
  } catch (e) {
    body.innerHTML = `<tr><td colspan="3" class="muted">加载失败: ${e}</td></tr>`;
  }
}

async function seedDemo() {
  const key = parseInt($('list-key').value, 10) || 1;
  $('put-key').value = key;
  const seeds = [[1, 100], [2, 200], [3, 300]];
  for (const [ver, val] of seeds) {
    await fetch(`/api/keys/${key}/versions/${ver}`, {
      method: 'PUT',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ val })
    });
  }
  $('get-key').value = key;
  $('get-ver').value = 1;
  await loadHistory();
  await getVersion();
  $('put-ver').value = 4;
  $('put-val').value = 400;
}

$('put-btn').addEventListener('click', putVersion);
$('get-btn').addEventListener('click', getVersion);
$('list-btn').addEventListener('click', loadHistory);
$('seed-btn').addEventListener('click', seedDemo);

checkHealth();
setInterval(checkHealth, 5000);
