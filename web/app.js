/* 碎片监控前端：只消费服务端 JSON 接口，段数/碎片率全部来自 C 核心口径。 */
(function () {
  "use strict";

  const $ = (id) => document.getElementById(id);

  function escapeHtml(s) {
    return String(s == null ? "" : s)
      .replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;")
      .replace(/"/g, "&quot;").replace(/'/g, "&#39;");
  }
  function fmtInt(n) { return Number(n || 0).toLocaleString("zh-CN"); }
  function pctOf(rate) { return (Number(rate || 0) * 100).toFixed(2); }

  function severityOf(p) {
    if (p < 20) return { key: "ok", label: "正常 · 连续度高", colorVar: "--good" };
    if (p < 50) return { key: "warn", label: "关注 · 开始分散", colorVar: "--warning" };
    if (p < 80) return { key: "high", label: "偏高 · 碎片明显", colorVar: "--serious" };
    return { key: "crit", label: "严重 · 碎片严重", colorVar: "--critical" };
  }
  function fragClass(p) {
    if (p < 20) return "f-ok";
    if (p < 50) return "f-warn";
    if (p < 80) return "f-high";
    return "f-crit";
  }

  async function api(path, options) {
    const resp = await fetch(path, options || {});
    let body = null;
    try { body = await resp.json(); } catch (_) { /* 非 JSON */ }
    if (!resp.ok) {
      const msg = body && body.error ? body.error : ("HTTP " + resp.status);
      throw new Error(msg);
    }
    return body;
  }

  function cssVar(name) {
    return getComputedStyle(document.documentElement).getPropertyValue(name).trim();
  }

  /* ---------------- 顶部健康状态 ---------------- */
  async function refreshHealth() {
    const badge = $("healthBadge");
    try {
      const h = await api("/api/health");
      badge.className = "badge badge-ok";
      badge.textContent = "● 服务正常 · " + h.objstore_backend;
    } catch (e) {
      badge.className = "badge badge-err";
      badge.textContent = "● 服务不可达";
    }
  }

  /* ---------------- 指标卡 + 仪表 + 块图 ---------------- */
  let mapData = { blocks: 0, runs: [] };

  function renderStats(s) {
    $("statBlocks").textContent = fmtInt(s.blocks);
    $("statBlockBytes").textContent = "每块 " + (s.block_bytes / 1024) + " KiB";
    $("statFree").textContent = fmtInt(s.free_blocks);
    $("statUsed").textContent = "已占用 " + fmtInt(s.used_blocks);
    $("statSegments").textContent = fmtInt(s.segments);
    $("statRunDensity").textContent =
      "段/空闲块 " + pctOf(s.run_density) + "%（8 连块=12.5%，8 分散=100%）";

    const p = Number(pctOf(s.fragmentation_rate));
    $("statFragPct").textContent = p.toFixed(2) + "%";
    const sev = severityOf(p);
    const badge = $("severityBadge");
    badge.className = "severity sev-" + sev.key;
    $("severityText").textContent = sev.label;

    const fill = $("fragMeterFill");
    fill.style.width = Math.max(0, Math.min(100, p)) + "%";
    fill.style.background = cssVar(sev.colorVar) || "var(--good)";
    $("fragMeter").setAttribute("aria-valuenow", String(p.toFixed(2)));

    mapData = { blocks: s.blocks, runs: s.runs || [] };
    drawMap();
    const avg = s.segments ? (s.free_blocks / s.segments) : 0;
    $("mapMeta").textContent =
      "共 " + fmtInt(s.blocks) + " 块 · 空闲 " + fmtInt(s.free_blocks) +
      " 块 · " + fmtInt(s.segments) + " 个连续段 · 最长段 " + fmtInt(s.largest_run) +
      " 块 · 平均段长 " + avg.toFixed(1) + " 块（悬停查看段详情）";
  }

  function drawMap() {
    const canvas = $("blockMap");
    if (!canvas.clientWidth) return;
    const dpr = window.devicePixelRatio || 1;
    const W = canvas.clientWidth, H = canvas.clientHeight;
    canvas.width = Math.round(W * dpr);
    canvas.height = Math.round(H * dpr);
    const ctx = canvas.getContext("2d");
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.clearRect(0, 0, W, H);

    ctx.fillStyle = cssVar("--used") || "#d9d8d1";
    ctx.fillRect(0, 0, W, H);

    const N = mapData.blocks || 1;
    ctx.fillStyle = cssVar("--series") || "#2a78d6";
    for (const r of mapData.runs) {
      const x = (r.start / N) * W;
      const w = (r.length / N) * W; // 精确按地址比例，不做最小宽度拉伸
      ctx.fillRect(x, 0, Math.max(w, 0.4), H);
    }
  }

  function findRunAt(block) {
    const runs = mapData.runs;
    let lo = 0, hi = runs.length - 1;
    while (lo <= hi) {
      const mid = (lo + hi) >> 1;
      const r = runs[mid];
      const end = r.start + r.length;
      if (block < r.start) hi = mid - 1;
      else if (block >= end) lo = mid + 1;
      else return { run: r, index: mid };
    }
    return null;
  }

  function bindMapHover() {
    const canvas = $("blockMap");
    const tip = $("mapTooltip");
    const wrap = $("mapWrap");
    canvas.addEventListener("mousemove", (ev) => {
      if (!mapData.blocks) return;
      const rect = canvas.getBoundingClientRect();
      const x = ev.clientX - rect.left;
      const block = Math.min(mapData.blocks - 1,
        Math.max(0, Math.floor((x / rect.width) * mapData.blocks)));
      const hit = findRunAt(block);
      if (hit) {
        const r = hit.run;
        tip.hidden = false;
        tip.innerHTML =
          "空闲段 #" + (hit.index + 1) + "<br>块 <code>[" + r.start + ", " +
          (r.start + r.length) + ")</code> · 长度 <b>" + r.length +
          "</b> 块 · 占总量 " + (r.length / mapData.blocks * 100).toFixed(2) + "%";
      } else {
        tip.hidden = false;
        tip.innerHTML = "块 <code>#" + block + "</code> · 已占用";
      }
      const wrapRect = wrap.getBoundingClientRect();
      let left = ev.clientX - wrapRect.left + 14;
      if (left + 260 > wrapRect.width) left = ev.clientX - wrapRect.left - 270;
      tip.style.left = Math.max(4, left) + "px";
      tip.style.top = Math.max(4, ev.clientY - wrapRect.top - 40) + "px";
    });
    canvas.addEventListener("mouseleave", () => { tip.hidden = true; });
  }

  async function refreshStats() {
    const s = await api("/api/fragmentation");
    renderStats(s);
  }

  /* ---------------- 回收记录表 ---------------- */
  const SRC_LABEL = {
    write: ["写入删除", "src-write"],
    "write-overwrite": ["覆盖写回收", "src-write"],
    direct: ["显式回收", "src-write"],
    scenario: ["场景演练", "src-scenario"],
    story: ["压测场景", "src-story"],
  };

  function renderRecords(data) {
    const body = $("recordsBody");
    if (!data.records.length) {
      body.innerHTML = '<tr><td colspan="7" class="muted">暂无回收记录</td></tr>';
      return;
    }
    body.innerHTML = data.records.map((r) => {
      const [label, cls] = SRC_LABEL[r.source] || [r.source, ""];
      const p = Number((r.frag_after * 100).toFixed(2));
      const time = (r.created_at || "").replace("T", " ").replace(/\.\d+Z?$/, "Z").slice(0, 19);
      const obj = r.object_key
        ? escapeHtml(r.object_key)
        : '<span class="muted">（区间回收）</span>';
      const range = "[" + r.from_block + ", " + (r.from_block + r.block_count) + ")";
      const link = r.reclaim_id
        ? '<a class="rec-link" href="/api/results/' + encodeURIComponent(r.reclaim_id) +
          '" target="_blank" rel="noopener" title="查看对象存储中的回收结果清单">' +
          escapeHtml(r.result_key ? r.result_key.split("/").pop() : r.reclaim_id.slice(0, 14)) +
          "</a>"
        : '<span class="muted">–</span>';
      return "<tr>" +
        "<td class='muted' style='white-space:nowrap'>" + escapeHtml(time) + "</td>" +
        "<td><span class='src-pill " + cls + "'>" + escapeHtml(label) + "</span></td>" +
        "<td><div class='kv-obj'>" + obj + "</div><div class='kv-range'>" + range + "</div></td>" +
        "<td class='num'>" + fmtInt(r.new_free_blocks) + "</td>" +
        "<td class='num'>" + r.segments_before + " → <b>" + r.segments_after + "</b></td>" +
        "<td class='num frag-cell " + fragClass(p) + "'>" + p.toFixed(2) + "%</td>" +
        "<td>" + link + "</td>" +
        "</tr>";
    }).join("");
  }

  async function refreshRecords() {
    const data = await api("/api/reclaims?limit=40");
    renderRecords(data);
  }

  /* ---------------- 对象列表 / 写入 / 删除 ---------------- */
  async function refreshObjects() {
    const data = await api("/api/objects");
    const box = $("objectList");
    const live = data.objects.filter((o) => o.state === "live");
    if (!live.length) {
      box.innerHTML = '<span class="muted">还没有对象；在上方写入一个试试。</span>';
      return;
    }
    box.innerHTML = live.map((o) =>
      '<div class="obj-item">' +
      '<span class="obj-key">' + escapeHtml(o.key) + "</span>" +
      '<span class="obj-meta">起始块 ' + o.start_block + " · " + o.block_count +
        " 块 · " + fmtInt(o.size_bytes) + " B</span>" +
      '<span class="obj-state">live</span>' +
      '<button class="btn btn-danger" type="button" data-del="' +
        encodeURIComponent(o.key) + '">删除并回收</button>' +
      "</div>").join("");
  }

  function setFormMsg(text, isErr) {
    const el = $("formMsg");
    if (!el) return;
    el.textContent = text || "";
    el.style.color = isErr ? "var(--danger-text)" : "var(--good-text)";
  }

  function bindWriteForm() {
    const form = $("writeForm");
    form.addEventListener("submit", async (ev) => {
      ev.preventDefault();
      const key = $("objKey").value.trim();
      const data = $("objData").value;
      const btn = form.querySelector("button[type=submit]");
      btn.disabled = true;
      setFormMsg("写入中…");
      try {
        const r = await api("/api/objects/" + encodeURIComponent(key), {
          method: "PUT",
          headers: { "Content-Type": "text/plain; charset=utf-8" },
          body: data,
        });
        setFormMsg("已写入 " + key + "：分配起始块 " + r.object.start_block +
          "，占用 " + r.object.block_count + " 个连续块");
        await refreshAll();
      } catch (e) {
        setFormMsg("写入失败：" + e.message, true);
      } finally {
        btn.disabled = false;
      }
    });

    $("objectList").addEventListener("click", async (ev) => {
      const btn = ev.target.closest("button[data-del]");
      if (!btn) return;
      const key = decodeURIComponent(btn.dataset.del);
      btn.disabled = true;
      try {
        const r = await api("/api/objects/" + encodeURIComponent(key), { method: "DELETE" });
        const rec = r.reclaim || {};
        setFormMsg("已删除 " + key + "：回收 " + (rec.new_free_blocks || "?") +
          " 块，段数 " + (rec.segments_before || "?") + " → " + (rec.segments_after || "?"));
        await refreshAll();
      } catch (e) {
        setFormMsg("删除失败：" + e.message, true);
        btn.disabled = false;
      }
    });
  }

  /* ---------------- 场景演练 ---------------- */
  function miniMapHtml(blocks, runs) {
    const free = new Set();
    (runs || []).forEach((r) => {
      for (let i = r.start; i < r.start + r.length; i++) free.add(i);
    });
    let cells = "";
    for (let i = 0; i < blocks; i++) {
      cells += '<span class="' + (free.has(i) ? "free" : "") + '" title="块 #' + i + '"></span>';
    }
    return '<div class="minimap" style="grid-template-columns:repeat(' + blocks + ',1fr)">' +
      cells + "</div>" +
      '<div class="minimap-n">32 个块地址条：蓝=空闲，灰=占用</div>';
  }

  function trim8Html(d) {
    const c = d.connected, s = d.scattered;
    return '<div class="cmp-grid">' +
      '<div class="cmp-card"><h3>① 8 个连续块 [4,12)</h3>' +
      '<div class="cmp-line"><span class="k">旧实现报段数（逐块计数）</span>' +
        '<span class="v v-bug">' + c.buggy_segments_per_block + ' 段 ✗</span></div>' +
      '<div class="cmp-line"><span class="k">正确合并段数</span>' +
        '<span class="v v-ok">' + c.correct_segments + ' 段 ✓（扫描预言机 ' + c.oracle_segments + "）</span></div>" +
      '<div class="cmp-line"><span class="k">碎片率 段/总块(32)</span>' +
        '<span class="v"><span class="v-bug">' + c.buggy_fragmentation_pct + "%</span>" +
        " → <span class=\"v-ok\">" + c.correct_fragmentation_pct + "%</span></span></div>" +
      miniMapHtml(32, c.runs) + "</div>" +
      '<div class="cmp-card"><h3>② 8 个分散单块（0,4,…,28）</h3>' +
      '<div class="cmp-line"><span class="k">旧口径 / 正确段数</span>' +
        '<span class="v">' + s.buggy_segments_per_block + " / <span class=\"v-ok\">" +
        s.correct_segments + "</span> 段</span></div>" +
      '<div class="cmp-line"><span class="k">扫描预言机</span>' +
        '<span class="v v-ok">' + s.oracle_segments + " 段 ✓</span></div>" +
      '<div class="cmp-line"><span class="k">碎片率 段/总块(32)</span>' +
        '<span class="v">' + s.correct_fragmentation_pct + "%</span></div>" +
      miniMapHtml(32, s.runs) + "</div></div>" +
      '<div class="map-meta">回收记录 <a class="rec-link" href="/api/reclaims/' +
        encodeURIComponent(d.record_id) + '" target="_blank">' + escapeHtml(d.record_id) +
        "</a> 已写入回收表，结果清单已进对象存储。</div>";
  }

  function storyHtml(d) {
    const st = d.story;
    const inv = st.invariants || {};
    const chips = [
      ["段数 ≤ 块数", inv.segments_le_blocks],
      ["空闲总量 = 标记量 900000", inv.free_equals_marked],
      ["万级模式扫描相符", inv.oracle_matches],
    ].map(([label, ok]) =>
      '<span class="chip ' + (ok ? "pass" : "fail") + '">' + (ok ? "✓ " : "✗ ") + label + "</span>").join("");
    return '<div class="story-banner">' +
      '<div class="story-rates">' +
      '<div class="story-rate"><div class="num v-bug">' + st.buggy.fragmentation_pct + "%</div>" +
        '<div class="lab">旧口径碎片率（逐块计段）<br>误报段数 ' +
        fmtInt(st.buggy.reported_segments) + "</div></div>" +
      '<div class="story-arrow">➜</div>' +
      '<div class="story-rate"><div class="num v-ok">' + st.correct.fragmentation_pct + "%</div>" +
        '<div class="lab">正确 run 合并后<br>实际段数 ' + fmtInt(st.correct.segments) +
        "（平均段长 " + Number(st.correct.mean_run_length).toFixed(1) + " 块）</div></div>" +
      "</div>" +
      '<div class="inv-chips">' + chips + "</div>" +
      '<div class="map-meta" style="margin-top:10px">' + escapeHtml(st.title) +
      " · 回收记录 <a class=\"rec-link\" href=\"/api/reclaims/" +
      encodeURIComponent(d.record_id) + '" target="_blank">' + escapeHtml(d.record_id) +
      "</a></div></div>";
  }

  const SCENARIO_PATH = {
    trim8: "/api/scenario/trim8",
    story: "/api/scenario/story",
  };

  async function runScenario(kind, btn) {
    const box = $(kind === "trim8" ? "trim8Result" : "storyResult");
    btn.disabled = true;
    box.innerHTML = '<div class="placeholder">服务端正在运行场景并写入回收表 / 对象存储…</div>';
    try {
      const d = await api(SCENARIO_PATH[kind], { method: "POST" });
      box.innerHTML = kind === "trim8" ? trim8Html(d) : storyHtml(d);
      await refreshAll();
    } catch (e) {
      box.innerHTML = '<div class="placeholder" style="color:var(--danger-text)">场景运行失败：' +
        escapeHtml(e.message) + "</div>";
    } finally {
      btn.disabled = false;
    }
  }

  /* ---------------- 总刷新 / 轮询 ---------------- */
  let inFlight = false;
  async function refreshAll() {
    if (inFlight) return;
    inFlight = true;
    try {
      await Promise.allSettled([refreshHealth(), refreshStats(), refreshRecords(), refreshObjects()]);
      $("updatedAt").textContent = "更新 " + new Date().toLocaleTimeString("zh-CN", { hour12: false });
    } finally {
      inFlight = false;
    }
  }

  function init() {
    bindMapHover();
    bindWriteForm();
    $("refreshBtn").addEventListener("click", refreshAll);
    $("refreshRecords").addEventListener("click", refreshRecords);
    $("btnTrim8").addEventListener("click", (e) => runScenario("trim8", e.currentTarget));
    $("btnStory").addEventListener("click", (e) => runScenario("story", e.currentTarget));
    window.addEventListener("resize", drawMap);
    if ("ResizeObserver" in window) new ResizeObserver(() => drawMap()).observe($("blockMap"));
    document.addEventListener("visibilitychange", () => {
      if (!document.hidden) refreshAll();
    });
    refreshAll();
    setInterval(refreshAll, 3000);

    // 深链 #scenario：打开即自动运行两个题面场景（便于演示/截图/验收）。
    if (location.hash.indexOf("scenario") !== -1) {
      setTimeout(() => runScenario("trim8", $("btnTrim8")), 400);
      setTimeout(() => runScenario("story", $("btnStory")), 1400);
    }
  }

  if (document.readyState === "loading") document.addEventListener("DOMContentLoaded", init);
  else init();
})();
