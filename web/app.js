/* txnconflict 控制台前端：无依赖 vanilla JS，全部数据走 /api 接口。 */
"use strict";

const $ = (id) => document.getElementById(id);

const STATUS_LABEL = {
  active: "进行中",
  committed: "已提交",
  conflict: "冲突",
  aborted: "已中止",
};
const STATUS_ICON = { active: "●", committed: "✓", conflict: "✕", aborted: "—" };

function esc(s) {
  return String(s ?? "").replace(/[&<>"']/g, (c) => ({
    "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;",
  }[c]));
}

async function api(method, path, body) {
  const opts = { method, headers: {} };
  if (body !== undefined) {
    opts.headers["Content-Type"] = "application/json";
    opts.body = JSON.stringify(body);
  }
  const resp = await fetch(path, opts);
  let data = null;
  try { data = await resp.json(); } catch (_) { data = { raw: await resp.text() }; }
  return { status: resp.status, data };
}

function showMsg(el, kind, text) {
  el.className = `msg show ${kind}`;
  el.textContent = text;
}
function clearMsg(el) { el.className = "msg"; el.textContent = ""; }

function badge(status) {
  const cls = ["active", "committed", "conflict", "aborted"].includes(status)
    ? status : "active";
  return `<span class="badge ${cls}">${STATUS_ICON[cls] || "●"} ${
    esc(STATUS_LABEL[cls] || status || "未知")}</span>`;
}

function shortSha(s) { return s ? esc(String(s).slice(0, 12)) : "–"; }
function fmtTime(t) { return t ? esc(String(t).replace("T", " ").replace("Z", "")) : "–"; }

/* ---------------- 主题 ---------------- */
(function initTheme() {
  const saved = localStorage.getItem("txn-theme");
  if (saved === "dark" || saved === "light") {
    document.documentElement.dataset.theme = saved;
    $("themeBtn").textContent = saved === "dark" ? "☀️ 浅色" : "🌙 深色";
  }
  $("themeBtn").addEventListener("click", () => {
    const cur = document.documentElement.dataset.theme ||
      (matchMedia("(prefers-color-scheme: dark)").matches ? "dark" : "light");
    const next = cur === "dark" ? "light" : "dark";
    document.documentElement.dataset.theme = next;
    localStorage.setItem("txn-theme", next);
    $("themeBtn").textContent = next === "dark" ? "☀️ 浅色" : "🌙 深色";
  });
})();

/* ---------------- 健康与指标 ---------------- */
async function refreshHealth() {
  try {
    const { data } = await api("GET", "/api/health");
    $("healthDot").className = "dot ok";
    $("healthText").textContent = "服务正常";
    $("corePill").textContent = `core: ${data.core.split(" ")[0]}`;
    $("objPill").textContent = `objstore: ${data.objstore_backend}`;
    $("statLatency").textContent =
      `C 基准冲突判定 p99 ≤ ${data.latency_gate_ns} ns`;
  } catch (_) {
    $("healthDot").className = "dot bad";
    $("healthText").textContent = "服务不可达";
  }
}

async function refreshStats() {
  const { data } = await api("GET", "/api/stats");
  if (!data || !data.db) return;
  $("statTxns").textContent = data.db.transactions ?? 0;
  $("statWrites").textContent = data.db.txn_writes ?? 0;
  $("statConflicts").textContent = data.db.conflicts ?? 0;
  $("statSelf").textContent = data.engine.self_writes ?? 0;
  $("statKeys").textContent = data.engine.keys ?? data.db.keys ?? 0;
  const st = data.statuses || {};
  $("statTxnsHint").textContent =
    `进行中 ${st.active || 0} · 已提交 ${st.committed || 0} · ` +
    `冲突 ${st.conflict || 0} · 中止 ${st.aborted || 0}`;
}

/* ---------------- 事务表 ---------------- */
let selectedTxn = null;

async function refreshTxns() {
  const status = $("statusFilter").value;
  const q = status ? `?status=${encodeURIComponent(status)}&limit=200` : "?limit=200";
  const { data } = await api("GET", `/api/txns${q}`);
  const body = $("txnTableBody");
  const txns = (data && data.txns) || [];
  if (!txns.length) {
    body.innerHTML = `<tr><td colspan="8" class="empty">暂无事务——点“新建事务”开始演练，或运行压测。</td></tr>`;
    return;
  }
  body.innerHTML = txns.map((t) => {
    const sel = selectedTxn === t.id ? "selected" : "";
    const conflictCell = t.status === "conflict"
      ? `对手 #${esc(t.conflict_peer ?? "–")} · <span class="mono">${esc(t.conflict_key ?? "")}</span>`
      : '<span class="muted">–</span>';
    return `<tr class="${sel}" data-id="${t.id}">
      <td><b>#${t.id}</b></td>
      <td class="mono">${esc(t.client_txid || "")}</td>
      <td>${badge(t.status)}</td>
      <td>${t.write_count}</td>
      <td>${t.key_count}</td>
      <td>${conflictCell}</td>
      <td class="mono">${fmtTime(t.created_at)}</td>
      <td>
        <button class="btn btn-ghost btn-sm" data-act="detail" data-id="${t.id}">详情</button>
        ${t.status === "active" ? `<button class="btn btn-good btn-sm" data-act="commit" data-id="${t.id}">提交</button>` : ""}
      </td>
    </tr>`;
  }).join("");

  body.querySelectorAll("tr[data-id]").forEach((tr) => {
    tr.addEventListener("click", (e) => {
      const btn = e.target.closest("button[data-act]");
      const id = Number(tr.dataset.id);
      if (btn && btn.dataset.act === "commit") {
        e.stopPropagation();
        quickCommit(id);
      } else {
        loadDetail(id);
      }
    });
  });
}

async function quickCommit(id) {
  const msg = $("actionMsg");
  try {
    const { status, data } = await api("POST", `/api/txns/${id}/commit`);
    if (status === 200) {
      showMsg(msg, "ok", `事务 #${id} 已提交，提交日志已写入对象存储：${data.commit_log?.uri || ""}`);
    } else {
      showMsg(msg, "err", `事务 #${id} 提交被拒（${status}）：${data.message || data.error || ""}`);
    }
  } catch (e) {
    showMsg(msg, "err", String(e));
  }
  await refreshAll();
  if (selectedTxn === id) loadDetail(id);
}

/* ---------------- 冲突 / 日志表 ---------------- */
async function refreshConflicts() {
  const { data } = await api("GET", "/api/conflicts?limit=100");
  const body = $("conflictBody");
  const rows = (data && data.conflicts) || [];
  if (!rows.length) {
    body.innerHTML = `<tr><td colspan="6" class="empty">暂无真实跨事务冲突记录。</td></tr>`;
    return;
  }
  body.innerHTML = rows.map((c) => `<tr>
    <td>#${c.id}</td>
    <td><b>#${c.txn_id}</b></td>
    <td>#${c.peer_txn_id}</td>
    <td class="mono">${esc(c.key_text)}</td>
    <td>${esc(c.phase)}</td>
    <td class="mono">${fmtTime(c.created_at)}</td>
  </tr>`).join("");
}

async function refreshLogs() {
  const { data } = await api("GET", "/api/commit-logs?limit=50");
  const body = $("logBody");
  const rows = (data && data.logs) || [];
  if (!rows.length) {
    body.innerHTML = `<tr><td colspan="6" class="empty">暂无提交日志（事务成功提交后生成对象）。</td></tr>`;
    return;
  }
  body.innerHTML = rows.map((l) => `<tr>
    <td><b>#${l.txn_id}</b></td>
    <td class="mono" title="${esc(l.uri)}">${esc(l.object_key)}</td>
    <td class="mono">${shortSha(l.sha256)}</td>
    <td>${l.size_bytes}</td>
    <td class="mono">${fmtTime(l.created_at)}</td>
    <td><button class="btn btn-ghost btn-sm" data-readback="${l.txn_id}">回读校验</button></td>
  </tr>`).join("");
  body.querySelectorAll("button[data-readback]").forEach((b) => {
    b.addEventListener("click", () => readback(Number(b.dataset.readback)));
  });
}

async function readback(txnId) {
  selectedTxn = txnId;
  await loadDetail(txnId, true);
}

/* ---------------- 详情 ---------------- */
async function loadDetail(id, withManifest = false) {
  selectedTxn = id;
  const panel = $("detailPanel");
  panel.innerHTML = `<div class="empty">加载事务 #${id} …</div>`;
  const { status, data } = await api("GET", `/api/txns/${id}`);
  if (status !== 200 || !data.txn) {
    panel.innerHTML = `<div class="empty">事务 #${id} 不存在。</div>`;
    return;
  }
  const t = data.txn;
  const writes = (data.writes || []).map((w) => `
    <tr><td>${w.seq}</td><td class="mono">${esc(w.key_text)}</td>
    <td>${esc(w.value ?? "")}</td><td>${badge(w.verdict === "clean" ? "committed" : w.verdict === "self" ? "active" : "conflict")}<span class="muted"> ${esc(w.verdict)}</span></td></tr>`).join("");
  const confs = (data.conflicts || []).map((c) => `
    <div class="chip">冲突 #${c.id}：事务 <b>#${c.txn_id}</b> ↔ 对手 <b>#${c.peer_txn_id}</b>
      · <span class="mono">${esc(c.key_text)}</span></div>`).join("") ||
    '<span class="muted">无冲突记录</span>';
  let logBlock = '<span class="muted">尚未提交，无提交日志。</span>';
  if (data.commit_log) {
    const l = data.commit_log;
    logBlock = `<dl class="kv">
      <dt>URI</dt><dd class="mono">${esc(l.uri)}</dd>
      <dt>sha256</dt><dd class="mono">${esc(l.sha256)}</dd>
      <dt>大小</dt><dd>${l.size_bytes} 字节</dd>
    </dl><div id="manifestBox"></div>`;
  }
  panel.innerHTML = `
    <div class="detail-block">
      <h3>事务 #${t.id}</h3>
      <dl class="kv">
        <dt>客户端 ID</dt><dd class="mono">${esc(t.client_txid || "–")}</dd>
        <dt>状态</dt><dd>${badge(t.status)} <span class="muted">C 引擎: ${esc(data.c_status)}</span></dd>
        <dt>写/键</dt><dd>${t.write_count} 次写 / ${t.key_count} 个不同键</dd>
        <dt>冲突数</dt><dd>${t.conflict_count}（关系口径: ${data.c_relation_conflict ? "是" : "否"}）</dd>
        <dt>创建</dt><dd class="mono">${fmtTime(t.created_at)}</dd>
        <dt>提交</dt><dd class="mono">${fmtTime(t.committed_at) || "–"}</dd>
      </dl>
    </div>
    <div class="detail-block">
      <h3>写入明细（${(data.writes || []).length}）</h3>
      <table class="data"><thead><tr><th>#</th><th>键</th><th>值</th><th>判定</th></tr></thead>
      <tbody>${writes || '<tr><td colspan="4" class="empty">无写入</td></tr>'}</tbody></table>
    </div>
    <div class="detail-block"><h3>冲突记录</h3><div class="chips">${confs}</div></div>
    <div class="detail-block"><h3>提交日志（对象存储）</h3>${logBlock}</div>`;

  if (withManifest && data.commit_log) {
    const box = $("manifestBox");
    box.innerHTML = `<div class="empty">正在回读对象并校验 sha256…</div>`;
    const r = await api("GET", `/api/results/${id}`);
    if (r.status === 200) {
      const rb = r.data._readback || {};
      box.innerHTML = `<div class="chips">
          <span class="chip ${rb.sha_match ? "pass" : "fail"}">
            sha256 回读${rb.sha_match ? "一致 ✓" : "不一致 ✕"}</span>
        </div>
        <pre class="report">${esc(JSON.stringify(r.data, null, 2))}</pre>`;
    } else {
      box.innerHTML = `<div class="msg err show">回读失败：${esc(r.data.error || r.status)}</div>`;
    }
  }
  refreshTxns();
}

/* ---------------- 演练表单 ---------------- */
$("btnNewTxn").addEventListener("click", async () => {
  const msg = $("actionMsg");
  const { status, data } = await api("POST", "/api/txns", { note: "web 新建" });
  if (status === 201 && data.txn) {
    $("txnIdInput").value = data.txn.id;
    selectedTxn = data.txn.id;
    showMsg(msg, "info", `已新建事务 #${data.txn.id}（status=active），可在下方输入键值写入。`);
    await refreshAll();
    loadDetail(data.txn.id);
    $("keyInput").focus();
  } else {
    showMsg(msg, "err", `新建事务失败：${JSON.stringify(data)}`);
  }
});

$("writeForm").addEventListener("submit", async (e) => {
  e.preventDefault();
  const msg = $("actionMsg");
  let txnId = Number($("txnIdInput").value);
  if (!txnId) {
    const r = await api("POST", "/api/txns", {});
    if (r.status !== 201) { showMsg(msg, "err", "无法自动创建事务"); return; }
    txnId = r.data.txn.id;
    $("txnIdInput").value = txnId;
  }
  const key = $("keyInput").value.trim();
  const value = $("valueInput").value;
  if (!key) { showMsg(msg, "err", "key 不能为空"); return; }
  const btn = $("btnWrite");
  btn.disabled = true;
  try {
    const { status, data } = await api("POST", `/api/txns/${txnId}/write`, { key, value });
    if (status === 200) {
      const kind = data.verdict === "self" ? "info" : "ok";
      showMsg(msg, kind,
        `事务 #${txnId} 写键 ${key}：判定=${data.verdict}（seq=${data.seq}）` +
        (data.verdict === "self" ? "——同一事务重复写，不计冲突 ✓" : ""));
    } else if (status === 409) {
      showMsg(msg, "err",
        `冲突 ✕ 事务 #${data.txn_id ?? txnId} 写键 ${data.key || key} 与事务 #${data.peer_txn_id} 冲突` +
        (data.peer_status ? `（对手状态：${data.peer_status}）` : "") +
        `\n冲突记录已落数据库 conflicts 表（#${data.conflict_id ?? "?"}）。`);
    } else {
      showMsg(msg, "err", `写入失败（${status}）：${data.error || JSON.stringify(data)}`);
    }
  } finally {
    btn.disabled = false;
    await refreshAll();
    loadDetail(txnId);
  }
});

$("btnCommit").addEventListener("click", async () => {
  const id = Number($("txnIdInput").value);
  if (!id) { showMsg($("actionMsg"), "err", "请先填写或新建事务 ID"); return; }
  const msg = $("actionMsg");
  const { status, data } = await api("POST", `/api/txns/${id}/commit`);
  if (status === 200) {
    showMsg(msg, "ok", `事务 #${id} 已提交；提交日志 → ${data.commit_log?.uri || ""}`);
  } else {
    showMsg(msg, "err", `提交被拒（${status}）：${data.message || data.error || ""}`);
  }
  await refreshAll();
  loadDetail(id);
});

$("btnAbort").addEventListener("click", async () => {
  const id = Number($("txnIdInput").value);
  if (!id) { showMsg($("actionMsg"), "err", "请先填写或新建事务 ID"); return; }
  const msg = $("actionMsg");
  const { status, data } = await api("POST", `/api/txns/${id}/abort`);
  if (status === 200) showMsg(msg, "info", `事务 #${id} 已中止。`);
  else showMsg(msg, "err", `中止失败（${status}）：${data.error || ""}`);
  await refreshAll();
  loadDetail(id);
});

$("statusFilter").addEventListener("change", refreshTxns);
$("btnRefresh").addEventListener("click", refreshAll);

/* ---------------- 压测 ---------------- */
function renderStress(r) {
  const maxV = Math.max(r.old_bug_self_convictions || 0,
    r.fixed_false_self_conflicts || 0, 1);
  const oldPct = (100 * (r.old_bug_self_convictions || 0) / maxV).toFixed(1);
  const fixedV = r.fixed_false_self_conflicts || 0;
  const fixedPct = (100 * fixedV / maxV).toFixed(1);
  const v = r.verdict_counts || {};
  const chips = [
    `<span class="chip">N=<b>${r.n}</b></span>`,
    `<span class="chip">自重复事务 <b>${r.self_dup_txns}</b>（${r.self_dup_rate_pct}%）</span>`,
    `<span class="chip">判定 clean/self/conflict = <b>${v.clean ?? 0}/${v.self ?? 0}/${v.conflict ?? 0}</b></span>`,
    `<span class="chip">冲突事件 引擎=<b>${r.conflict_events}</b> DB=<b>${r.db_conflict_rows}</b> 预言机=<b>${r.oracle_conflict_events}</b></span>`,
    `<span class="chip ${r.relation_mismatches === 0 ? "pass" : "fail"}">逐事务对账不符 <b>${r.relation_mismatches}</b></span>`,
    `<span class="chip ${r.bad_conflict_pairs === 0 ? "pass" : "fail"}">异常冲突对 <b>${r.bad_conflict_pairs}</b></span>`,
    `<span class="chip">提交 <b>${r.committed_txns}</b> / 冲突拒交 <b>${r.conflicted_txns}</b></span>`,
    `<span class="chip ${r.commit_logs_readback_bad === 0 ? "pass" : "fail"}">对象日志回读 ${r.commit_logs_readback_ok} ok / ${r.commit_logs_readback_bad} bad</span>`,
    `<span class="chip ${r.reconciled ? "pass" : "fail"}">${r.reconciled ? "✓ 全部相符" : "✕ 对账失败"}</span>`,
  ].join("");

  $("stressResult").innerHTML = `
    <div class="chips">${chips}</div>
    <div class="bars" role="img"
         aria-label="旧缺陷把约 ${r.old_bug_self_convictions} 个自重复事务误判为冲突；修复后自冲突为 ${fixedV}">
      <div class="bar-row">
        <div class="bar-label">旧缺陷：自重复被误判冲突</div>
        <div class="bar-track"><div class="bar-fill critical" style="width:${oldPct}%"></div></div>
        <div class="bar-val">${r.old_bug_self_convictions}<small>约 ${r.self_dup_rate_pct}% 事务</small></div>
      </div>
      <div class="bar-row">
        <div class="bar-label">修复后：自冲突（R1）</div>
        <div class="bar-track"><div class="bar-fill good" style="width:${fixedPct}%"></div></div>
        <div class="bar-val"><span class="zero-mark">${fixedV}</span><small>零误判</small></div>
      </div>
    </div>
    <p class="sec" style="font-size:12.5px;margin:6px 0 0">${esc(r.note || "")}</p>
    <details><summary class="muted" style="cursor:pointer;font-size:12.5px;margin-top:8px">查看完整对账 JSON</summary>
    <pre class="report">${esc(JSON.stringify(r, null, 2))}</pre></details>`;
}

$("stressForm").addEventListener("submit", async (e) => {
  e.preventDefault();
  const btn = $("stressBtn");
  const n = Math.max(1, Math.min(10000, Number($("stressN").value) || 1000));
  const seed = Number($("stressSeed").value) || 20261210;
  btn.disabled = true;
  btn.innerHTML = '<span class="spinner"></span> 压测运行中…';
  $("stressResult").innerHTML =
    `<div class="empty"><span class="spinner"></span> 正在以 N=${n} 走完整写入路径并与预言机对账…</div>`;
  const t0 = performance.now();
  try {
    const { status, data } = await api("POST", "/api/scenario/stress", { n, seed });
    if (status === 200 && data.ok) {
      renderStress(data);
      console.log(`stress ${n} txns in ${((performance.now() - t0) / 1000).toFixed(1)}s`);
    } else {
      $("stressResult").innerHTML =
        `<div class="msg err show">压测失败（${status}）：${esc(data.error || JSON.stringify(data))}</div>`;
    }
    await refreshAll();
  } catch (err) {
    $("stressResult").innerHTML =
      `<div class="msg err show">压测请求异常：${esc(String(err))}</div>`;
  } finally {
    btn.disabled = false;
    btn.textContent = "运行压测与预言机对账";
  }
});

/* ---------------- 轮询 ---------------- */
async function refreshAll() {
  await Promise.allSettled([refreshHealth(), refreshStats(), refreshTxns(),
    refreshConflicts(), refreshLogs()]);
}
refreshAll();
setInterval(() => {
  if (document.visibilityState === "visible") {
    Promise.allSettled([refreshStats(), refreshTxns(), refreshConflicts(), refreshLogs()]);
  }
}, 2500);
