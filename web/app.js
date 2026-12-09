/* mc 碎片整理控制台前端：原生 JS，无外部依赖。 */
"use strict";

const $ = (id) => document.getElementById(id);

const COLORS = {
  blue: "#2a78d6", orange: "#eb6834", good: "#0ca30c",
  warning: "#fab219", serious: "#ec835a", critical: "#d03b3b",
  free: "#e7e6df", grid: "#e1e0d9", ink2: "#52514e", ink3: "#898781",
};

function esc(s) {
  return String(s == null ? "" : s).replace(/[&<>"']/g, (c) => ({
    "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;",
  }[c]));
}
function fmtInt(n) { return Number(n || 0).toLocaleString("zh-CN"); }
function pct(x, digits = 1) { return (Number(x || 0) * 100).toFixed(digits) + "%"; }
function humanSize(n) {
  n = Number(n || 0);
  if (n < 1024) return n + " B";
  if (n < 1024 * 1024) return (n / 1024).toFixed(1) + " KiB";
  return (n / 1024 / 1024).toFixed(2) + " MiB";
}
function shortTime(iso) {
  // 2026-12-09T16:13:52Z -> 12-09 16:13:52
  return String(iso || "").replace(/^\d{4}-/, "").replace("T", " ").replace("Z", "");
}

async function api(path, opts = {}, relaxOk = false) {
  const resp = await fetch(path, {
    headers: { "Content-Type": "application/json" },
    ...opts,
  });
  let data = null;
  try { data = await resp.json(); } catch (_) { /* 非 JSON */ }
  if (!resp.ok || (!relaxOk && data && data.ok === false)) {
    throw new Error((data && (data.error || data.message)) || ("HTTP " + resp.status));
  }
  return data;
}

let toastTimer = null;
function toast(msg, isErr = false) {
  const t = $("toast");
  t.textContent = msg;
  t.className = "toast" + (isErr ? " toast-err" : "");
  t.hidden = false;
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => { t.hidden = true; }, 3600);
}

function logLine(msg, level = "info") {
  const box = $("action-log");
  const line = document.createElement("div");
  line.className = "log-line lv-" + level;
  const ts = new Date().toLocaleTimeString("zh-CN", { hour12: false });
  line.innerHTML = `<span class="t">[${ts}]</span> ${esc(msg)}`;
  box.appendChild(line);
  while (box.children.length > 60) box.removeChild(box.firstChild);
  box.scrollTop = box.scrollHeight;
}

function setBusy(btn, busy, busyText) {
  if (!btn) return;
  if (busy) {
    btn.dataset.label = btn.textContent;
    btn.disabled = true;
    if (busyText) btn.textContent = busyText;
  } else {
    btn.disabled = false;
    if (btn.dataset.label) btn.textContent = btn.dataset.label;
  }
}

function setApiPill(ok, text) {
  const pill = $("api-pill");
  pill.innerHTML = `<span class="dot ${ok ? "dot-ok" : "dot-bad"}"></span>${esc(text)}`;
}

/* ------------------------------------------------------------------ */
/* 碎片率仪表                                                          */
/* ------------------------------------------------------------------ */
function gaugeLevel(rate) {
  if (rate < 0.2) return { cls: "level-good", color: COLORS.good, text: "健康 · 基本连续" };
  if (rate < 0.5) return { cls: "level-warn", color: COLORS.warning, text: "轻度碎片" };
  if (rate < 0.8) return { cls: "level-serious", color: COLORS.serious, text: "碎片偏高" };
  return { cls: "level-critical", color: COLORS.critical, text: "严重碎片 · 需整理" };
}
function renderGauge(rate) {
  const v = Math.max(0, Math.min(1, Number(rate) || 0));
  const path = $("gauge-value");
  const len = path.getTotalLength();
  path.style.stroke = gaugeLevel(v).color;
  path.setAttribute("stroke-dasharray", String(len));
  requestAnimationFrame(() => requestAnimationFrame(() => {
    path.setAttribute("stroke-dashoffset", String(len * (1 - v)));
  }));
  $("gauge-pct").textContent = pct(v, 1);
  const lv = gaugeLevel(v);
  const badge = $("frag-badge");
  badge.className = "badge " + lv.cls;
  $("frag-badge-text").textContent = lv.text;
}

function renderMetrics(st) {
  $("kpi-nblocks").textContent = fmtInt(st.nblocks);
  $("kpi-blockbytes").textContent = `每块 ${st.block_bytes} 字节 · ABI ${st.abi}`;
  $("kpi-used").textContent = fmtInt(st.used_blocks);
  $("kpi-used-pct").textContent = `占用率 ${st.used_percent ?? pct(st.used_blocks / st.nblocks)}`;
  $("kpi-free").textContent = fmtInt(st.free_blocks);
  $("kpi-free-pct").textContent = `空闲率 ${st.free_percent ?? pct(st.free_blocks / st.nblocks)}`;
  $("kpi-largest").textContent = fmtInt(st.largest_free_run);
  $("kpi-holes").textContent = `碎片段 ${fmtInt(st.free_hole_count)} 处 · 失败累计 ${fmtInt(st.alloc_failures)}`;
  $("kpi-compactions").textContent = fmtInt(st.compaction_count);
  $("kpi-moved").textContent = `累计搬迁 ${fmtInt(st.blocks_moved_total)} 块`;
  $("engine-pill").textContent = "engine: " + (st.engine_version || "mca");
  renderGauge(st.fragmentation_rate);
}

/* ------------------------------------------------------------------ */
/* 块占用地图（Canvas + 悬停）                                          */
/* ------------------------------------------------------------------ */
let mapData = null;
let mapGeom = null;

function hexLerp(a, b, t) {
  const pa = [parseInt(a.slice(1, 3), 16), parseInt(a.slice(3, 5), 16), parseInt(a.slice(5, 7), 16)];
  const pb = [parseInt(b.slice(1, 3), 16), parseInt(b.slice(3, 5), 16), parseInt(b.slice(5, 7), 16)];
  const c = pa.map((v, i) => Math.round(v + (pb[i] - v) * t));
  return `rgb(${c[0]},${c[1]},${c[2]})`;
}

function renderMap(payload) {
  mapData = payload;
  const canvas = $("block-map");
  const wrap = $("map-wrap");
  const dpr = window.devicePixelRatio || 1;
  const W = wrap.clientWidth || 600;
  const H = wrap.clientHeight || 300;
  canvas.width = Math.round(W * dpr);
  canvas.height = Math.round(H * dpr);
  canvas.style.width = W + "px";
  canvas.style.height = H + "px";
  const ctx = canvas.getContext("2d");
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  ctx.clearRect(0, 0, W, H);

  const N = payload.nblocks;
  const isRle = payload.mode === "rle";
  let cells, cellKind; // cells: 每格 {color, tip}
  if (isRle) {
    const rle = payload.rle || [];
    const used = new Uint8Array(N);
    for (const [s, len, u] of rle) {
      if (u) used.fill(1, s, s + len);
    }
    const cols = Math.max(1, Math.round(Math.sqrt(N * (W / H))));
    const rows = Math.ceil(N / cols);
    const cw = W / cols, ch = H / rows;
    const gap = cw > 7 && ch > 7 ? 1 : 0;
    for (let b = 0; b < N; b++) {
      const k = b;
      const cx = k % cols, cy = Math.floor(k / cols);
      ctx.fillStyle = used[b] ? COLORS.blue : COLORS.free;
      ctx.fillRect(cx * cw + gap / 2, cy * ch + gap / 2, cw - gap, ch - gap);
    }
    mapGeom = { W, H, cols, rows, cw, ch, type: "rle", N, rle };
    $("map-note").textContent =
      `共 ${fmtInt(N)} 块 · ${rle.length} 个游程（蓝=已占用，灰=空闲）。整理后应只剩一个灰色连续游程。`;
  } else {
    const buckets = payload.buckets || [];
    const M = buckets.length;
    const cols = Math.max(1, Math.round(Math.sqrt(M * (W / H))));
    const rows = Math.ceil(M / cols);
    const cw = W / cols, ch = H / rows;
    const gap = cw > 7 && ch > 7 ? 1 : 0;
    buckets.forEach((bk, k) => {
      const [lo, len, usedCnt] = bk;
      const ratio = len ? usedCnt / len : 0;
      ctx.fillStyle = ratio <= 0 ? COLORS.free : hexLerp(COLORS.free, COLORS.blue, Math.max(0.12, ratio));
      const cx = k % cols, cy = Math.floor(k / cols);
      ctx.fillRect(cx * cw + gap / 2, cy * ch + gap / 2, cw - gap, ch - gap);
    });
    mapGeom = { W, H, cols, rows, cw, ch, type: "buckets", buckets };
    $("map-note").textContent =
      `共 ${fmtInt(N)} 块，按 ${M} 个桶降采样显示（颜色越深占用率越高）；精确不变量见 C 验收与压缩记录。`;
  }
}

function findRun(rle, block) {
  // rle 按 start 升序；二分找包含 block 的游程
  let lo = 0, hi = rle.length - 1, ans = null;
  while (lo <= hi) {
    const mid = (lo + hi) >> 1;
    const [s, len] = rle[mid];
    if (block < s) hi = mid - 1;
    else if (block >= s + len) lo = mid + 1;
    else { ans = rle[mid]; break; }
  }
  return ans;
}

$("block-map").addEventListener("mousemove", (ev) => {
  const tip = $("map-tooltip");
  if (!mapGeom) return;
  const rect = $("block-map").getBoundingClientRect();
  const x = ev.clientX - rect.left, y = ev.clientY - rect.top;
  const gx = Math.floor(x / mapGeom.cw), gy = Math.floor(y / mapGeom.ch);
  const k = gy * mapGeom.cols + gx;
  const wrapRect = $("map-wrap").getBoundingClientRect();
  const tx = ev.clientX - wrapRect.left + 14;
  const ty = ev.clientY - wrapRect.top + 14;
  tip.style.left = Math.min(tx, wrapRect.width - 270) + "px";
  tip.style.top = Math.min(ty, wrapRect.height - 90) + "px";
  if (mapGeom.type === "rle") {
    if (k >= mapGeom.N) { tip.hidden = true; return; }
    const run = findRun(mapGeom.rle, k);
    const used = run ? run[2] : 0;
    tip.innerHTML =
      `<div class="tt-title">块 #${fmtInt(k)}</div>` +
      `状态：${used ? "已占用" : "空闲"}<br>` +
      (run ? `所属游程 [${fmtInt(run[0])}, ${fmtInt(run[0] + run[1])}) · 长度 ${run[1]} 块` : "");
    tip.hidden = false;
  } else {
    const bk = mapGeom.buckets[k];
    if (!bk) { tip.hidden = true; return; }
    const [lo, len, usedCnt] = bk;
    tip.innerHTML =
      `<div class="tt-title">降采样桶 #${k}</div>` +
      `块区间 [${fmtInt(lo)}, ${fmtInt(lo + len)})<br>占用 ${fmtInt(usedCnt)} / ${fmtInt(len)}`;
    tip.hidden = false;
  }
});
$("block-map").addEventListener("mouseleave", () => { $("map-tooltip").hidden = true; });

let resizeTimer = null;
window.addEventListener("resize", () => {
  clearTimeout(resizeTimer);
  resizeTimer = setTimeout(() => { if (mapData) renderMap(mapData); if (lastRecords) renderTrend(lastRecords); }, 180);
});

/* ------------------------------------------------------------------ */
/* 趋势图（SVG 分组柱 + tooltip）                                       */
/* ------------------------------------------------------------------ */
let lastRecords = null;
function renderTrend(records) {
  lastRecords = records;
  const svg = $("trend-chart");
  const wrap = $("trend-wrap");
  const W = Math.max(320, wrap.clientWidth || 720);
  const H = 280;
  svg.setAttribute("viewBox", `0 0 ${W} ${H}`);
  svg.innerHTML = "";
  const NS = "http://www.w3.org/2000/svg";
  const mk = (tag, attrs) => {
    const e = document.createElementNS(NS, tag);
    for (const [k, v] of Object.entries(attrs || {})) e.setAttribute(k, v);
    return e;
  };
  const M = { l: 46, r: 14, t: 26, b: 46 };
  const pw = W - M.l - M.r, ph = H - M.t - M.b;
  const baseY = M.t + ph;

  // 网格 + Y 轴
  const grid = mk("g", { class: "chart-grid" });
  for (let i = 0; i <= 4; i++) {
    const v = i / 4;
    const y = baseY - v * ph;
    grid.appendChild(mk("line", { x1: M.l, y1: y, x2: W - M.r, y2: y }));
    const t = mk("text", { x: M.l - 8, y: y + 3.5, "text-anchor": "end", class: "chart-axis" });
    t.textContent = Math.round(v * 100) + "%";
    svg.appendChild(t);
  }
  svg.appendChild(grid);
  svg.appendChild(mk("line", { x1: M.l, y1: baseY, x2: W - M.r, y2: baseY, class: "axis-line" }));

  const latest = records.slice(0, 12).reverse(); // 时间正序
  if (!latest.length) {
    const t = mk("text", { x: W / 2, y: H / 2, "text-anchor": "middle", fill: COLORS.ink3, "font-size": 13 });
    t.textContent = "暂无整理记录 — 点击「③ 执行整理」生成第一条";
    svg.appendChild(t);
    return;
  }

  const n = latest.length;
  const groupW = pw / n;
  const bw = Math.max(4, Math.min(26, groupW * 0.30));
  const tip = $("trend-tooltip");

  latest.forEach((r, i) => {
    const cx = M.l + groupW * i + groupW / 2;
    const hb = Math.max(0, r.frag_before * ph);
    const ha = Math.max(0, r.frag_after * ph);
    const xb = cx - bw - 1.5, xa = cx + 1.5;
    if (hb > 0) {
      svg.appendChild(mk("rect", { class: "bar-before", x: xb, y: baseY - hb, width: bw, height: hb, rx: 3 }));
      // 选择性直接标注：只给首/尾组的“整理前”柱加数值，其余靠坐标轴与悬停提示。
      if (hb > 16 && (i === 0 || i === n - 1)) {
        const lab = mk("text", { class: "bar-value", x: xb + bw / 2, y: baseY - hb - 4 });
        lab.textContent = Math.round(r.frag_before * 100) + "%";
        svg.appendChild(lab);
      }
    }
    if (ha > 0) {
      svg.appendChild(mk("rect", { class: "bar-after", x: xa, y: baseY - ha, width: bw, height: Math.max(ha, 2), rx: 3 }));
      if (ha > 16) {
        const lab = mk("text", { class: "bar-value", x: xa + bw / 2, y: baseY - ha - 4 });
        lab.textContent = Math.round(r.frag_after * 100) + "%";
        svg.appendChild(lab);
      }
    } else {
      // 整理后为 0：在基线处画一个橙色小点标记
      svg.appendChild(mk("circle", { cx: xa + bw / 2, cy: baseY, r: 2.4, fill: COLORS.orange }));
    }
    const xl = mk("text", { x: cx, y: baseY + 18, "text-anchor": "middle", class: "chart-axis" });
    xl.textContent = "#" + r.id;
    svg.appendChild(xl);
    // 窄屏只保留 #id，时间在下方表格视图中查看，避免标签碰撞。
    if (W >= 620) {
      const xt = mk("text", { x: cx, y: baseY + 33, "text-anchor": "middle", class: "chart-axis" });
      xt.textContent = shortTime(r.created_at).slice(6);
      svg.appendChild(xt);
    }

    // 命中区 + tooltip
    const hit = mk("rect", { class: "bar-hit", x: M.l + groupW * i, y: M.t, width: groupW, height: ph + M.b });
    hit.addEventListener("mousemove", (ev) => {
      const wr = $("trend-wrap").getBoundingClientRect();
      tip.hidden = false;
      tip.innerHTML =
        `<b>记录 #${r.id} · ${esc(r.run_id)}</b><br>` +
        `时间：${esc(r.created_at)}<br>` +
        `碎片率：${pct(r.frag_before, 2)} → ${pct(r.frag_after, 2)}<br>` +
        `空闲：${r.free_before} = ${r.free_after}${r.free_before === r.free_after ? " ✓" : " ✗"}<br>` +
        `洞数：${r.holes_before} → ${r.holes_after} · 移动 ${fmtInt(r.moved_blocks)} 块`;
      let tx = ev.clientX - wr.left + 14, ty = ev.clientY - wr.top + 14;
      tip.style.left = Math.min(tx, wr.width - 280) + "px";
      tip.style.top = Math.min(ty, wr.height - 130) + "px";
    });
    hit.addEventListener("mouseleave", () => { tip.hidden = true; });
    svg.appendChild(hit);
  });
}

/* ------------------------------------------------------------------ */
/* 记录表 / 对象列表                                                    */
/* ------------------------------------------------------------------ */
function renderRecords(records) {
  const body = $("records-body");
  if (!records.length) {
    body.innerHTML = `<tr><td colspan="10" class="table-empty">暂无压缩记录</td></tr>`;
    return;
  }
  body.innerHTML = records.map((r) => {
    const freeEq = r.free_before === r.free_after;
    const keyShort = String(r.object_key || "").split("/").pop();
    const objHref = "/api/objects/content?key=" + encodeURIComponent(r.object_key || "");
    const cksum = r.checksum_ok ? `<span class="tag-ok" title="载荷校验和一致">✓</span>`
                                : `<span class="tag-bad" title="校验失败">✗</span>`;
    const inv = r.invariants_ok ? `<span class="tag-ok" title="全部不变量成立">✓</span>`
                                : `<span class="tag-bad" title="不变量异常">✗</span>`;
    return `<tr>
      <td>${r.id}</td>
      <td>${esc(shortTime(r.created_at))}</td>
      <td><span class="mono-cell" title="${esc(r.run_id)}">${esc(r.run_id)}</span></td>
      <td class="flow">${fmtInt(r.nblocks)}</td>
      <td class="flow">${pct(r.frag_before, 1)}<span class="arrow">→</span>${pct(r.frag_after, 1)}</td>
      <td class="flow">${fmtInt(r.free_before)}<span class="arrow">=</span>${fmtInt(r.free_after)}
        ${freeEq ? '<span class="tag-ok">✓</span>' : '<span class="tag-bad">✗</span>'}</td>
      <td class="flow">${r.holes_before}<span class="arrow">→</span>${r.holes_after}</td>
      <td class="flow">${fmtInt(r.moved_blocks)}</td>
      <td>${cksum} ${inv}</td>
      <td><a class="obj-link" href="${objHref}" target="_blank" rel="noopener" title="${esc(r.object_key)}">${esc(keyShort)}</a></td>
    </tr>`;
  }).join("");

  const latest = records[0];
  if (latest) {
    $("gauge-before").textContent = pct(latest.frag_before, 1);
    $("gauge-after").textContent = pct(latest.frag_after, 1);
  }
}

function renderObjects(payload) {
  const ul = $("object-list");
  $("objects-backend").textContent =
    `后端 ${payload.backend || "local"} · bucket ${payload.bucket} · ${payload.objects.length} 个对象`;
  if (!payload.objects.length) {
    ul.innerHTML = `<li class="table-empty">对象存储中暂无结果</li>`;
    return;
  }
  ul.innerHTML = payload.objects.map((o) => {
    const href = "/api/objects/content?key=" + encodeURIComponent(o.key);
    return `<li class="object-item">
      <div class="object-key" title="${esc(o.key)}">${o.key === "compaction-results/latest.json" ? "★ " : ""}${esc(o.key)}</div>
      <div class="object-meta">
        <span>${humanSize(o.size)}</span>
        <span>etag ${esc(String(o.etag || "").slice(0, 12))}</span>
        <span>${esc(shortTime(o.updated_at))}</span>
        <a href="${href}" target="_blank" rel="noopener">查看对象 ↗</a>
      </div>
    </li>`;
  }).join("");
}

/* ------------------------------------------------------------------ */
/* 数据刷新                                                            */
/* ------------------------------------------------------------------ */
async function refreshMetrics() {
  try {
    const st = await api("/api/fragmentation");
    renderMetrics(st);
    setApiPill(true, "API 已连接 · /api/fragmentation");
  } catch (e) {
    setApiPill(false, "API 不可达：" + e.message);
  }
  try {
    const state = await api("/api/state");
    renderMap(state);
  } catch (e) { /* 地图失败不阻塞 */ }
}
async function refreshRecords() {
  try {
    const data = await api("/api/records?limit=12");
    renderRecords(data.records);
    renderTrend(data.records);
    return data.records;
  } catch (e) { logLine("加载压缩记录失败：" + e.message, "err"); }
}
async function refreshObjects() {
  try {
    const data = await api("/api/objects");
    renderObjects(data);
  } catch (e) { logLine("加载对象列表失败：" + e.message, "err"); }
}
async function refreshAll() {
  await refreshMetrics();
  await refreshRecords();
  await refreshObjects();
}

/* ------------------------------------------------------------------ */
/* 操作                                                                */
/* ------------------------------------------------------------------ */
function invariantItems(rep) {
  const items = [
    ["free_unchanged", "空闲总量整理前后相等"],
    ["contiguous_after", "碎片合成一段连续空间"],
    ["occupied_preserved", "已占用块集合/长度不变"],
    ["checksum_ok", "搬迁载荷校验和一致"],
    ["ok", "全部不变量成立"],
  ];
  $("report-invariants").innerHTML = items.map(([k, label]) => {
    const ok = rep[k];
    return `<div class="inv-item"><span class="inv-mark ${ok ? "ok" : "bad"}">${ok ? "✓" : "✗"}</span>${label}</div>`;
  }).join("");
}

$("btn-workload").addEventListener("click", async () => {
  const btn = $("btn-workload");
  setBusy(btn, true, "构造中…");
  try {
    const seed = (Date.now() % 100000) + 1;
    const data = await api("/api/workload", {
      method: "POST", body: JSON.stringify({ seed }),
    });
    const p = data.plan;
    $("alloc-n").value = p.request;
    logLine(`制造碎片布局 seed=${seed}：N=${p.nblocks}，空闲 ${p.free_blocks}（${(p.free_ratio * 100).toFixed(1)}%），` +
      `碎片 ${p.hole_count} 处，最大洞仅 ${p.largest_hole} 块；建议申请 ${p.request} 块。`, "info");
    toast("碎片布局已生成：约四成空闲分散在 " + p.hole_count + " 处");
    await refreshMetrics();
  } catch (e) {
    logLine("制造碎片失败：" + e.message, "err");
    toast("操作失败：" + e.message, true);
  } finally { setBusy(btn, false); }
});

$("btn-alloc").addEventListener("click", async () => {
  const btn = $("btn-alloc");
  const n = Math.max(1, Math.min(1000000, parseInt($("alloc-n").value, 10) || 1));
  $("alloc-n").value = n;
  setBusy(btn, true, "申请中…");
  try {
    // try-alloc 的 ok:false 是预期的业务结果（碎片导致无连续段），不是请求错误。
    const data = await api("/api/try-alloc", { method: "POST", body: JSON.stringify({ n }) }, true);
    if (data.ok) {
      logLine(`申请 ${n} 块成功：句柄 #${data.handle_id}，起始块 ${data.offset}（长度 ${data.length}）。`, "ok");
      toast(`申请成功：句柄 #${data.handle_id} @ 块 ${data.offset}`);
    } else {
      logLine(`申请 ${n} 块失败（${data.reason}）：${data.message}。` +
        `但空闲总量 ${data.free_blocks} ≥ ${n}，最大连续段只有 ${data.largest_free_run}，` +
        `碎片 ${data.hole_count} 处 —— 总量够、连续空间不够。`, "err");
      toast(`申请失败：空闲 ${data.free_blocks} 块但最大连续段仅 ${data.largest_free_run}`, true);
    }
    await refreshMetrics();
  } catch (e) {
    logLine("申请请求失败：" + e.message, "err");
    toast("操作失败：" + e.message, true);
  } finally { setBusy(btn, false); }
});

$("btn-compact").addEventListener("click", async () => {
  const btn = $("btn-compact");
  setBusy(btn, true, "整理中…");
  try {
    const data = await api("/api/compact", {
      method: "POST", body: JSON.stringify({ note: "前端控制台手动整理" }),
    });
    const r = data.report;
    $("report-box").hidden = false;
    $("report-run").textContent = data.run_id;
    invariantItems(r);
    const objKey = data.object && data.object.key;
    $("report-links").innerHTML =
      (objKey ? `<a href="/api/objects/content?key=${encodeURIComponent(objKey)}" target="_blank" rel="noopener">对象：${esc(objKey)} ↗</a>` : "") +
      `<a href="/api/records" target="_blank" rel="noopener">数据库表 compaction_records · 记录 #${data.record.id} ↗</a>`;
    logLine(`整理完成 ${data.run_id}：空闲 ${r.free_before}→${r.free_after}（相等=${r.free_unchanged}），` +
      `最大连续段 ${r.largest_before}→${r.largest_after}，洞 ${r.holes_before}→${r.holes_after}，` +
      `搬迁 ${r.moved_blocks} 块 / ${r.handles_relocated} 句柄，耗时 ${r.duration_ns} ns，校验=${r.checksum_ok}，ok=${r.ok}。`,
      r.ok ? "ok" : "err");
    toast(r.ok ? "整理成功：碎片合成连续空间，空闲总量不变" : "整理报告存在未通过不变量！", !r.ok);
    await refreshAll();
  } catch (e) {
    logLine("整理失败：" + e.message, "err");
    toast("整理失败：" + e.message, true);
  } finally { setBusy(btn, false); }
});

$("btn-stress").addEventListener("click", async () => {
  const btn = $("btn-stress");
  const out = $("stress-result");
  setBusy(btn, true, "压测 10000 次…");
  out.textContent = "运行中…";
  out.className = "stress-result";
  try {
    const data = await api("/api/stress", { method: "POST", body: JSON.stringify({ rounds: 10000, seed: 424242 }) });
    const s = data.stress;
    const pass = s.failure_rate <= 0.10 && s.verify_ok;
    out.textContent = `失败率 ${pct(s.failure_rate, 2)}（${s.failures}/${s.rounds}）· 整理 ${s.compactions} 次 · 不变量校验 ${s.verify_ok ? "通过" : "异常"} · 门限 ≤10%`;
    out.className = "stress-result " + (pass ? "pass" : "fail");
    logLine(`一万次压测（托管 auto-compact，N=${s.nblocks}）：失败 ${s.failures}/${s.rounds} = ${pct(s.failure_rate, 2)}，` +
      `其中碎片失败 ${s.frag_failures}、真容量不足 ${s.space_failures}，触发整理 ${s.compactions} 次，verify=${s.verify_ok}。`,
      pass ? "ok" : "err");
    toast(pass ? "压测通过：失败率 ≤ 10%" : "压测未达标！", !pass);
  } catch (e) {
    out.textContent = "压测请求失败：" + e.message;
    out.className = "stress-result fail";
    logLine("压测失败：" + e.message, "err");
  } finally { setBusy(btn, false); }
});

$("btn-refresh-records").addEventListener("click", refreshRecords);
$("btn-refresh-objects").addEventListener("click", refreshObjects);

/* ------------------------------------------------------------------ */
/* 启动 + 轮询                                                         */
/* ------------------------------------------------------------------ */
logLine("控制台已加载：后端内存路径使用 libmemcompact.so（mca_* C ABI）。按 ①→④ 复现完整场景。");
refreshAll().then(() => {
  const st = $("kpi-nblocks").textContent;
  if (st !== "—") logLine("已连接服务端并载入当前竞技场状态；初始布局约四成空闲、呈碎片化。", "info");
});
setInterval(refreshMetrics, 5000);
