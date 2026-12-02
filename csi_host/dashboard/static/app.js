"use strict";

const $ = (s, el = document) => el.querySelector(s);
const $$ = (s, el = document) => [...el.querySelectorAll(s)];
const now = () => Date.now() / 1000;
const STALE_S = 5;
const KEEP_S = 900;
const LOG_KEEP = 5000;
const LEVELS = { V: 0, D: 1, I: 2, W: 3, E: 4, "-": 2 };
const PHASES = ["empty", "still", "walk"];
const PHASE_HINT = { empty: "Leave the room", still: "Sit or stand still in the room", walk: "Walk around the room" };

let S;
function resetState() {
  S = {
    links: new Map(), nodes: new Map(), selfMac: null, selfRole: null, selfGateway: false,
    topo: null, calReports: [], calLatest: new Map(), room: "UNKNOWN", logs: [], tags: new Set(),
    markers: [], timeline: [], rxStats: null, sounderStats: null, recording: { active: false },
    aliases: S ? S.aliases : {}, console: [], unread: 0,
  };
  $("#links").innerHTML = "";
  $("#logs").innerHTML = "";
  $("#console").innerHTML = "";
  $("#timeline").innerHTML = "";
}

function css(name) { return getComputedStyle(document.documentElement).getPropertyValue(name).trim(); }
function fmtTime(ts) { return new Date(ts * 1000).toLocaleTimeString([], { hour12: false }); }
function fmtAge(s) {
  if (s == null) return "—";
  if (s < 60) return `${Math.floor(s)} s`;
  if (s < 3600) return `${Math.floor(s / 60)} min ${Math.floor(s % 60)} s`;
  return `${Math.floor(s / 3600)} h ${Math.floor((s % 3600) / 60)} min`;
}
function short(mac) { return mac ? mac.slice(-8) : "?"; }
function label(mac) { return (S.aliases[mac]) || short(mac); }
function esc(s) { return String(s).replace(/[&<>"]/g, c => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[c])); }
function el(tag, cls, text) { const e = document.createElement(tag); if (cls) e.className = cls; if (text != null) e.textContent = text; return e; }

function toast(msg) {
  const t = $("#toast");
  t.textContent = msg; t.hidden = false;
  clearTimeout(toast.h);
  toast.h = setTimeout(() => { t.hidden = true; }, 4000);
}

async function post(path, body) {
  try {
    const r = await fetch(path, { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(body) });
    const j = await r.json();
    if (!r.ok) { toast(j.error || `HTTP ${r.status}`); return null; }
    return j;
  } catch (e) { toast(String(e)); return null; }
}
const sendCmd = line => post("/api/cmd", { line });

function node(mac) {
  let n = S.nodes.get(mac);
  if (!n) { n = { mac, rssi: null, lastSeen: null, gone: false }; S.nodes.set(mac, n); }
  return n;
}

function addTimeline(ts, kind, text) {
  S.timeline.push({ ts, kind, text });
  if (S.timeline.length > 500) S.timeline.shift();
}

function addConsole(ts, cls, text) {
  S.console.push({ ts, cls, text });
  if (S.console.length > 1000) S.console.shift();
  dirty.console = true;
}

function handle(e) {
  switch (e.type) {
    case "state": {
      S.room = e.state;
      if (e.tx) node(e.tx).lastSeen = e.ts;
      for (const r of e.nodes || []) {
        let l = S.links.get(r.rx);
        if (!l) { l = { rx: r.rx, data: [], state: null, since: e.ts }; S.links.set(r.rx, l); }
        if (l.state !== r.state) { l.state = r.state; l.since = e.ts; }
        Object.assign(l, { tx: r.tx, cal: r.cal, mu: r.mu, last: e.ts, cur: r });
        l.data.push([e.ts, r.pr, r.mr, r.rssi, r.n, r.state]);
        while (l.data.length && l.data[0][0] < e.ts - KEEP_S) l.data.shift();
        const n = node(r.rx); n.lastSeen = e.ts; n.gone = false;
      }
      dirty.sensing = dirty.mesh = true;
      break;
    }
    case "cal": {
      S.calReports.push(e);
      if (S.calReports.length > 300) S.calReports.shift();
      if (e.event === "link" && e.p_thr != null) S.calLatest.set(`${e.rx}|${e.tx}`, e);
      addConsole(e.ts, "", e.rx
        ? `[cal] ${e.event} ${e.phase} ${short(e.rx)} -> ${short(e.tx)} ${e.status}${e.windows ? " windows=" + e.windows : ""}`
        : `[cal] ${e.event}${e.phase ? " " + e.phase : ""}${e.targets != null ? " targets=" + e.targets : ""}${e.ok != null ? " ok=" + e.ok : ""}${e.links != null ? " links=" + e.links : ""}`);
      if (["start", "phase_done", "done", "aborted"].includes(e.event)) addTimeline(e.ts, "cal", `calibration ${e.event}${e.phase ? " " + e.phase : ""}`);
      if (e.event === "link") addTimeline(e.ts, "cal", `${label(e.rx)} -> ${label(e.tx)} link ${e.status}`);
      wizardEvent(e);
      dirty.cal = dirty.sensing = dirty.wizard = true;
      break;
    }
    case "sent":
      addConsole(e.ts, "sent", `> ${e.line}${e.replayed ? " (replayed)" : ""}`);
      break;
    case "log":
      S.logs.push(e);
      if (S.logs.length > LOG_KEEP) S.logs.shift();
      if (e.tag && !S.tags.has(e.tag)) { S.tags.add(e.tag); dirty.tags = true; }
      if (e.level === "-") addConsole(e.ts, "", e.msg);
      if ((e.level === "E" || e.level === "W") && !onTab("logs")) { S.unread++; dirty.badge = true; }
      pendingLogs.push(e);
      break;
    case "mesh": handleMesh(e); dirty.mesh = true; break;
    case "marker":
      S.markers.push(e.ts);
      addTimeline(e.ts, "marker", e.text);
      addConsole(e.ts, "sent", `# ${e.text}`);
      dirty.sensing = dirty.mesh = true;
      break;
    case "source":
      setSource(e.ok, e.desc ? `${e.desc} — ${e.text}` : e.text);
      addTimeline(e.ts, "source", e.text);
      dirty.mesh = true;
      break;
    case "recording": S.recording = e; dirty.rec = true; break;
    case "demo": setDemo(e.state); break;
    case "aliases": S.aliases = e.aliases; dirty.sensing = dirty.mesh = dirty.aliases = true; break;
  }
}

function handleMesh(e) {
  switch (e.kind) {
    case "boot":
      S.selfMac = e.mac; S.selfGateway = e.gateway; node(e.mac).lastSeen = e.ts;
      addTimeline(e.ts, "boot", `${label(e.mac)} booted, channel ${e.channel}${e.gateway ? ", gateway" : ""}`);
      break;
    case "join": {
      const n = node(e.mac); n.rssi = e.rssi; n.lastSeen = e.ts; n.gone = false;
      addTimeline(e.ts, "join", `${label(e.mac)} (${e.rssi} dBm)`);
      break;
    }
    case "leave": case "evict": {
      const n = node(e.mac); n.gone = true;
      if (S.topo) S.topo.links.delete(e.mac);
      addTimeline(e.ts, e.kind, label(e.mac));
      break;
    }
    case "role":
      S.selfRole = e.role; node(e.coordinator);
      if (S.topo) S.topo.coordinator = e.coordinator;
      addTimeline(e.ts, "role", `self ${e.role}, coordinator ${label(e.coordinator)}`);
      break;
    case "topology":
      S.topo = { ...e, links: new Map() };
      node(e.coordinator);
      addTimeline(e.ts, "topology", `${e.mode}, ${e.total} nodes, coordinator ${label(e.coordinator)}, epoch ${e.epoch}`);
      break;
    case "link":
      if (!S.selfMac) S.selfMac = e.a;
      if (S.topo) S.topo.links.set(e.b, e.rssi);
      { const n = node(e.b); n.rssi = e.rssi; n.lastSeen = e.ts; n.gone = false; }
      break;
    case "heartbeat":
      S.selfMac = e.mac; S.selfGateway = e.gateway; S.hb = e;
      node(e.mac).lastSeen = e.ts;
      break;
    case "rx_stats": S.rxStats = e; break;
    case "sounder_stats": S.sounderStats = e; break;
  }
}

function setSource(ok, text) {
  $("#conn").className = "dot " + (ok ? "ok" : "bad");
  $("#srcText").textContent = text;
}

/* ---------- charts ---------- */

function sizeCanvas(c) {
  const r = c.getBoundingClientRect(), d = window.devicePixelRatio || 1;
  const w = Math.max(1, Math.round(r.width * d)), h = Math.max(1, Math.round(r.height * d));
  if (c.width !== w || c.height !== h) { c.width = w; c.height = h; }
  return { ctx: c.getContext("2d"), w, h, d };
}

function drawChart(c, o) {
  const { ctx, w, h, d } = sizeCanvas(c);
  const padL = 34 * d, padR = 6 * d, padT = 6 * d, padB = (o.band ? 18 : 14) * d;
  const pw = w - padL - padR, ph = h - padT - padB;
  ctx.clearRect(0, 0, w, h);
  let lo = o.yMin, hi = o.yMax;
  for (const s of o.series) for (const p of s.pts) {
    if (p[1] == null) continue;
    if (o.yMin == null) lo = lo == null ? p[1] : Math.min(lo, p[1]);
    if (o.yMaxAuto) hi = Math.max(hi, p[1]);
  }
  if (lo == null) lo = 0;
  if (hi == null || hi <= lo) hi = lo + 1;
  const span = hi - lo;
  if (o.yMin == null) lo -= span * 0.1;
  if (o.yMaxAuto) hi += span * 0.08;
  const X = t => padL + (t - o.t0) / (o.t1 - o.t0) * pw;
  const Y = v => padT + (1 - (v - lo) / (hi - lo)) * ph;

  ctx.font = `${10 * d}px ui-monospace, monospace`;
  ctx.fillStyle = css("--muted");
  ctx.strokeStyle = css("--line");
  ctx.lineWidth = d;
  ctx.textAlign = "right"; ctx.textBaseline = "middle";
  for (let i = 0; i <= 3; i++) {
    const v = lo + (hi - lo) * i / 3, y = Y(v);
    ctx.beginPath(); ctx.moveTo(padL, y); ctx.lineTo(w - padR, y); ctx.stroke();
    ctx.fillText(Math.abs(v) >= 10 ? v.toFixed(0) : v.toFixed(1), padL - 4 * d, y);
  }
  ctx.textAlign = "left"; ctx.textBaseline = "top";
  ctx.fillText(`-${Math.round(o.t1 - o.t0)} s`, padL, h - 12 * d);

  for (const r of o.refs || []) {
    if (r.v < lo || r.v > hi) continue;
    ctx.strokeStyle = css(r.color); ctx.setLineDash([4 * d, 3 * d]);
    ctx.beginPath(); ctx.moveTo(padL, Y(r.v)); ctx.lineTo(w - padR, Y(r.v)); ctx.stroke();
  }
  ctx.setLineDash([]);
  ctx.strokeStyle = css("--s-cal");
  for (const t of o.markers || []) {
    if (t < o.t0 || t > o.t1) continue;
    ctx.beginPath(); ctx.moveTo(X(t), padT); ctx.lineTo(X(t), padT + ph); ctx.stroke();
  }
  ctx.save();
  ctx.beginPath(); ctx.rect(padL, padT, pw, ph); ctx.clip();
  ctx.lineWidth = 1.5 * d; ctx.lineJoin = "round";
  for (const s of o.series) {
    ctx.strokeStyle = css(s.color);
    ctx.beginPath();
    let pen = false, prevT = null;
    for (const p of s.pts) {
      if (p[0] < o.t0 - 2) continue;
      if (p[1] == null || (prevT != null && p[0] - prevT > 3)) pen = false;
      prevT = p[0];
      if (p[1] == null) continue;
      if (pen) ctx.lineTo(X(p[0]), Y(p[1])); else { ctx.moveTo(X(p[0]), Y(p[1])); pen = true; }
    }
    ctx.stroke();
  }
  ctx.restore();
  if (o.band) {
    const by = h - 4 * d - 3 * d;
    for (let i = 0; i < o.band.length; i++) {
      const [t, st] = o.band[i];
      const tn = i + 1 < o.band.length ? o.band[i + 1][0] : t + 1;
      if (tn < o.t0) continue;
      ctx.fillStyle = css({ EMPTY: "--s-empty", STILL: "--s-still", MOVING: "--s-moving", CALIBRATING: "--s-cal" }[st] || "--s-unknown");
      const x0 = Math.max(X(t), padL), x1 = Math.min(X(Math.min(tn, t + 3)), w - padR);
      ctx.fillRect(x0, by, Math.max(1, x1 - x0), 4 * d);
    }
  }
}

/* ---------- sensing ---------- */

function linkCard(l) {
  if (l.el) return l.el;
  const c = el("div", "card");
  c.innerHTML = `
    <div class="card-head"><span class="name"></span><span class="mac rxmac muted"></span>
      <span class="spacer"></span><span class="pill st"></span></div>
    <div class="metrics"><span>pr <b class="pr"></b></span><span>mr <b class="mr"></b></span>
      <span>rssi <b class="rssi"></b></span><span>frames <b class="n"></b>/s</span><span class="muted since"></span></div>
    <canvas class="chart main"></canvas>
    <div class="legend"><span><i style="background:var(--pr)"></i>presence ratio</span>
      <span><i style="background:var(--mr)"></i>motion ratio</span>
      <span><i style="border-top:1px dashed var(--ref)"></i>1.0 enter / 0.85 exit</span></div>
    <canvas class="chart small rssic"></canvas>
    <div class="legend"><span><i style="background:var(--pr)"></i>RSSI dBm</span></div>
    <div class="calsum"></div>`;
  l.el = c;
  $("#links").appendChild(c);
  return c;
}

function renderSensing() {
  const t1 = now(), t0 = t1 - Number($("#win").value);
  $("#noLinks").hidden = S.links.size > 0;
  const links = [...S.links.values()].sort((a, b) => a.rx.localeCompare(b.rx));
  for (const l of links) {
    const c = linkCard(l), r = l.cur;
    c.classList.toggle("stale", t1 - l.last > STALE_S);
    $(".name", c).textContent = `${label(l.rx)} ← ${label(l.tx)}`;
    $(".rxmac", c).textContent = l.rx;
    $(".st", c).className = "pill st state-" + l.state;
    $(".st", c).textContent = l.state;
    $(".pr", c).textContent = r.pr.toFixed(2);
    $(".mr", c).textContent = r.mr.toFixed(2) + (l.mu ? "" : " (unused)");
    $(".rssi", c).textContent = r.rssi;
    $(".n", c).textContent = r.n;
    $(".since", c).textContent = t1 - l.last > STALE_S ? `stale ${fmtAge(t1 - l.last)}` : `for ${fmtAge(t1 - l.since)}`;
    drawChart($(".main", c), {
      t0, t1, yMin: 0, yMax: 2, yMaxAuto: true, markers: S.markers,
      refs: [{ v: 1, color: "--ref" }, { v: 0.85, color: "--ref" }],
      series: [{ color: "--pr", pts: l.data.map(p => [p[0], p[1]]) }, { color: "--mr", pts: l.data.map(p => [p[0], p[2]]) }],
      band: l.data.map(p => [p[0], p[5]]),
    });
    drawChart($(".rssic", c), {
      t0, t1, yMax: -1e9, yMaxAuto: true, markers: S.markers,
      series: [{ color: "--pr", pts: l.data.map(p => [p[0], p[3]]) }],
    });
    const k = S.calLatest.get(`${l.rx}|${l.tx}`);
    $(".calsum", c).textContent = !l.cal ? "not calibrated" : k
      ? `cal ${fmtTime(k.ts)}: ${k.n_active} sc, p_thr ${k.p_thr.toFixed(4)}, motion ${k.m_feat} thr ${k.m_thr.toFixed(4)} auc ${k.m_auc.toFixed(2)}${k.m_use ? "" : " (motion off)"}`
      : "calibrated (thresholds not seen this session)";
  }
  const rate = links.length ? links.reduce((a, l) => a + (l.cur?.n || 0), 0) / links.length : 0;
  $("#sensingInfo").textContent = `${links.length} link(s), mean ${rate.toFixed(0)} frames/s per link`;
}

/* ---------- mesh ---------- */

function renderMesh() {
  const t1 = now(), tp = S.topo;
  const hb = S.hb;
  $("#topo").innerHTML = [
    ["Source node", S.selfMac ? `${label(S.selfMac)} (${S.selfMac})` : "—"],
    ["Role", hb ? `${hb.role}${hb.gateway ? " + GATEWAY" : ""}` : (S.selfRole || "—")],
    ["Mode", tp ? tp.mode : "—"],
    ["Nodes", tp ? tp.total : "—"],
    ["Coordinator", tp ? `${label(tp.coordinator)} (${tp.self_coord ? "self" : "remote"})` : "—"],
    ["Epoch", hb ? hb.epoch : tp ? tp.epoch : "—"],
    ["Heartbeat", hb ? `${fmtAge(t1 - hb.ts)} ago, ${hb.peers} peer(s)` : "—"],
  ].map(([k, v]) => `<dt>${k}</dt><dd>${esc(v)}</dd>`).join("");
  drawTopo();

  const coord = tp?.coordinator;
  const rows = [...S.nodes.values()].sort((a, b) => a.mac.localeCompare(b.mac)).map(n => {
    const roles = [];
    if (n.mac === coord) roles.push("COORDINATOR");
    else roles.push("WORKER");
    if (n.mac === S.selfMac && S.selfGateway) roles.push("GATEWAY");
    if (n.mac === S.selfMac) roles.push("(source)");
    const l = S.links.get(n.mac);
    const rssi = n.mac === S.selfMac ? "self" : (tp?.links.get(n.mac) ?? n.rssi ?? "—");
    let health = "";
    if (n.mac === S.selfMac && S.rxStats) {
      const s = S.rxStats;
      health = `heap ${(s.heap / 1024).toFixed(0)} KiB, csi ${s.csi_rate.toFixed(1)}/s, dropped ${s.dropped}, over_cap ${s.over_cap}`;
    }
    if (n.mac === S.selfMac && S.sounderStats) health += ` sounding ${S.sounderStats.rate.toFixed(1)}/s fails ${S.sounderStats.fails}`;
    const seen = n.gone ? "left" : n.lastSeen ? fmtAge(t1 - n.lastSeen) + " ago" : "—";
    return `<tr><td class="mono">${n.mac}</td>
      <td><input data-alias="${n.mac}" value="${esc(S.aliases[n.mac] || "")}" placeholder="${short(n.mac)}"></td>
      <td>${roles.join(" ")}</td><td>${rssi}</td>
      <td>${l ? `<span class="pill state-${l.state}">${l.state}</span>` : "—"}</td>
      <td class="${n.gone ? "lv-E" : ""}">${seen}</td><td class="mono">${esc(health)}</td></tr>`;
  });
  const tb = $("#nodes");
  if (!tb.contains(document.activeElement)) tb.innerHTML = rows.join("") || `<tr><td colspan="7" class="empty">No nodes seen yet.</td></tr>`;

  const tl = $("#timeline");
  tl.innerHTML = S.timeline.slice(-200).reverse().map(x =>
    `<li><span class="t">${fmtTime(x.ts)}</span><span class="k k-${x.kind}">${x.kind}</span><span>${esc(x.text)}</span></li>`).join("");
}

function drawTopo() {
  const svg = $("#topoSvg");
  const tp = S.topo, self = S.selfMac;
  if (!self) { svg.innerHTML = `<text x="200" y="130" text-anchor="middle">waiting for topology</text>`; return; }
  const peers = tp ? [...tp.links.entries()] : [];
  const cx = 200, cy = 130, R = 95;
  let s = "";
  const pos = peers.map(([mac, rssi], i) => {
    const a = -Math.PI / 2 + i * 2 * Math.PI / Math.max(1, peers.length);
    return { mac, rssi, x: cx + R * Math.cos(a) * 1.5, y: cy + R * Math.sin(a) };
  });
  for (const p of pos) {
    s += `<line class="edge" x1="${cx}" y1="${cy}" x2="${p.x}" y2="${p.y}"/>`;
    s += `<text class="elabel" x="${(cx + p.x) / 2 + 6}" y="${(cy + p.y) / 2}" text-anchor="start">${p.rssi} dBm</text>`;
  }
  const circle = (x, y, mac) => {
    const cls = [mac === tp?.coordinator ? "coord" : "", mac === self && S.selfGateway ? "gw" : ""].join(" ");
    return `<circle class="${cls}" cx="${x}" cy="${y}" r="16"/><text x="${x}" y="${y + 30}" text-anchor="middle">${esc(label(mac))}</text>` +
      (mac === tp?.coordinator ? `<text x="${x}" y="${y + 4}" text-anchor="middle">TX</text>` : mac === self ? `<text x="${x}" y="${y + 4}" text-anchor="middle">GW</text>` : "");
  };
  s += circle(cx, cy, self);
  for (const p of pos) s += circle(p.x, p.y, p.mac);
  svg.innerHTML = s;
}

/* ---------- control ---------- */

const W = { idx: 0, phase: "idle", until: 0, stepTs: 0, session: null, targets: 0, dur: 20 };
const START_TIMEOUT_S = 6;

function wizardEvent(e) {
  if (e.event === "start") {
    Object.assign(W, { session: e.session, targets: e.targets || 0 });
    if (e.duration) W.dur = e.duration;
    if (W.phase === "starting") { W.phase = "delay"; W.until = now() + Number($("#calDelay").value || 0); }
  } else if (e.session !== W.session) {
    return;
  } else if (e.event === "phase_start") {
    if (W.phase === "recording") W.stepTs = e.ts;
  } else if (e.event === "phase_done") {
    if (W.phase === "recording" && e.phase === PHASES[W.idx]) { W.idx++; W.phase = "idle"; }
  } else if (e.event === "done") {
    W.idx = 4; W.phase = "idle"; W.session = null;
  } else if (e.event === "aborted") {
    if (W.phase !== "idle") toast("calibration aborted");
    Object.assign(W, { idx: 0, phase: "idle", session: null });
  }
}

function renderWizard() {
  const steps = [...PHASES.map(p => `${p}: ${PHASE_HINT[p]}`), "finalize: compute and store every link"];
  $("#calSteps").innerHTML = steps.map((s, i) =>
    `<li class="${i < W.idx ? "done" : i === W.idx ? "cur" : ""}">${esc(s)}</li>`).join("");
  const t = now(), left = Math.max(0, Math.ceil(W.until - t));
  const cur = PHASES[W.idx];
  let msg = "";
  if (W.phase === "starting") msg = "Starting round-robin session...";
  else if (W.phase === "delay") msg = `Recording '${cur}' starts in ${left} s`;
  else if (W.phase === "recording") msg = `Recording '${cur}' (${W.targets} targets x ${W.dur} s, about ${left} s left)`;
  else if (W.phase === "finalizing") msg = "Computing thresholds on every node...";
  else if (W.idx > 3) msg = "Calibration finished.";
  else if (W.idx < 3) msg = `Ready for '${cur}'. ${PHASE_HINT[cur]}.`;
  else msg = "All phases recorded. Finalize computes and stores the thresholds.";
  if (W.session != null) msg += `\nSession ${W.session}, ${W.targets} target(s)`;
  const ev = W.phase === "finalizing" ? "link" : "slot_done";
  const reports = S.calReports.filter(r => r.session === W.session && r.ts >= W.stepTs && r.event === ev
    && (ev === "link" || r.phase === cur));
  if (W.stepTs && reports.length) {
    const exp = W.targets * (W.targets - 1);
    const bad = reports.filter(r => r.status !== "ok");
    msg += `\nReports ${reports.length}/${exp || "?"}` + (bad.length
      ? ", failed: " + bad.map(r => `${label(r.rx)}->${label(r.tx)} ${r.status}`).join(", ") : "");
  }
  $("#calStatus").textContent = msg;
  const busy = W.phase !== "idle";
  const nb = $("#calNext");
  nb.disabled = busy || W.idx > 3;
  nb.textContent = W.idx < 3 ? `Start ${PHASES[W.idx]}` : W.idx === 3 ? "Finalize" : "Done";
}

function wizardTick() {
  if (W.phase === "idle") return;
  const t = now();
  if (W.phase === "starting" && t > W.until) {
    W.phase = "idle";
    toast("no 'start' event: is the source node the coordinator, with peers?");
  } else if (W.phase === "delay" && t >= W.until) {
    W.stepTs = t; W.phase = "recording";
    W.until = t + (W.dur + 4) * Math.max(1, W.targets);
    sendCmd(`calib phase ${PHASES[W.idx]}`).then(r => { if (!r) { W.phase = "idle"; renderWizard(); } });
  }
  renderWizard();
}

function wizardNext() {
  if (W.idx === 3) {
    Object.assign(W, { phase: "finalizing", stepTs: now() });
    sendCmd("calib finalize").then(r => { if (!r) W.phase = "idle"; renderWizard(); });
    renderWizard();
    return;
  }
  if (W.session != null) {
    W.phase = "delay"; W.until = now() + Number($("#calDelay").value || 0);
    renderWizard();
    return;
  }
  const dur = Number($("#calDur").value);
  if (!(dur >= 4)) { toast("duration must be at least 4 s"); return; }
  Object.assign(W, { idx: 0, phase: "starting", until: now() + START_TIMEOUT_S, dur });
  sendCmd(`calib start ${dur}`).then(r => { if (!r) { W.phase = "idle"; renderWizard(); } });
  renderWizard();
}

function renderCal() {
  $("#calTable").innerHTML = S.calReports.slice(-100).reverse().map(r => `<tr>
    <td>${fmtTime(r.ts)}</td><td class="mono">${r.rx ? esc(label(r.rx)) : ""}</td><td class="mono">${r.rx ? esc(label(r.tx)) : ""}</td>
    <td>${r.event}</td><td>${r.phase ?? ""}</td>
    <td class="${r.status == null || r.status === "ok" ? "" : "lv-E"}">${r.status ?? ""}</td><td>${r.windows ?? ""}</td><td>${r.n_active ?? ""}</td>
    <td>${r.p_thr?.toFixed(4) ?? ""}</td><td>${r.p_lo != null ? r.p_lo.toFixed(4) + " / " + r.p_hi.toFixed(4) : ""}</td>
    <td>${r.m_feat ?? ""}</td><td>${r.m_thr?.toFixed(4) ?? ""}</td>
    <td class="${r.m_auc != null && r.m_auc < 0.9 ? "lv-W" : ""}">${r.m_auc?.toFixed(2) ?? ""}</td><td>${r.m_use ?? ""}</td></tr>`).join("");
}

let consoleShown = 0;
function renderConsole() {
  const c = $("#console");
  const atEnd = c.scrollTop + c.clientHeight >= c.scrollHeight - 20;
  if (consoleShown > S.console.length) { c.innerHTML = ""; consoleShown = 0; }
  const frag = document.createDocumentFragment();
  for (const x of S.console.slice(consoleShown)) frag.appendChild(el("div", x.cls, `${fmtTime(x.ts)} ${x.text}`));
  c.appendChild(frag);
  consoleShown = S.console.length;
  while (c.childElementCount > 1000) c.firstChild.remove();
  if (atEnd) c.scrollTop = c.scrollHeight;
}

/* ---------- logs ---------- */

let pendingLogs = [], logPaused = false;
function logMatch(e) {
  if ((LEVELS[e.level] ?? 2) < LEVELS[$("#logLevel").value]) return false;
  const tag = $("#logTag").value;
  if (tag && e.tag !== tag) return false;
  if ($("#logHideHb").checked && e.msg.includes("[HEARTBEAT]")) return false;
  const q = $("#logSearch").value.toLowerCase();
  return !q || e.msg.toLowerCase().includes(q) || e.tag.toLowerCase().includes(q);
}
function logLine(e) {
  const d = el("div", "lv-" + (e.level === "-" ? "I" : e.level));
  d.innerHTML = `<span class="ts">${fmtTime(e.ts)}</span> ${e.level} ${e.uptime_ms != null ? `<span class="ts">(${e.uptime_ms})</span> ` : ""}${e.tag ? `<span class="tag">${esc(e.tag)}</span>: ` : ""}${esc(e.msg)}`;
  return d;
}
function renderLogs(full) {
  const box = $("#logs");
  if (full) { box.innerHTML = ""; pendingLogs = S.logs.slice(); }
  if (logPaused && !full) return;
  const atEnd = full || box.scrollTop + box.clientHeight >= box.scrollHeight - 20;
  const frag = document.createDocumentFragment();
  for (const e of pendingLogs) if (logMatch(e)) frag.appendChild(logLine(e));
  pendingLogs = [];
  box.appendChild(frag);
  while (box.childElementCount > 3000) box.firstChild.remove();
  if (atEnd) box.scrollTop = box.scrollHeight;
}
function renderTags() {
  const sel = $("#logTag"), cur = sel.value;
  sel.innerHTML = `<option value="">all</option>` + [...S.tags].sort().map(t => `<option>${esc(t)}</option>`).join("");
  sel.value = cur;
}

/* ---------- header / settings ---------- */

function renderRec() {
  const r = S.recording, b = $("#recBtn");
  b.classList.toggle("on", !!r.active);
  b.textContent = r.active ? `■ Stop ${fmtAge(now() - r.since)}` : "● Record";
  $("#recInfo").textContent = r.active ? `Recording to ${r.path}` : r.path ? `Last recording: ${r.path}` : "Not recording. Recordings are JSONL and replay through Settings → Replay.";
}

function renderAliases() {
  $("#aliasTable").innerHTML = Object.entries(S.aliases).map(([m, a]) =>
    `<tr><td class="mono">${m}</td><td>${esc(a)}</td><td><button data-unalias="${m}">remove</button></td></tr>`).join("")
    || `<tr><td class="empty">No aliases.</td></tr>`;
}

function onTab(name) { return $(`#tab-${name}`).classList.contains("active"); }

/* ---------- render loop ---------- */

const dirty = {};
function render() {
  $("#room").className = "pill state-" + S.room;
  $("#room").textContent = S.room;
  if (onTab("sensing")) renderSensing();
  if (onTab("mesh") && dirty.mesh) { renderMesh(); dirty.mesh = false; }
  if (dirty.cal) { renderCal(); dirty.cal = false; }
  if (dirty.console) { renderConsole(); dirty.console = false; }
  if (dirty.wizard) { renderWizard(); dirty.wizard = false; }
  if (dirty.tags) { renderTags(); dirty.tags = false; }
  if (pendingLogs.length && onTab("logs")) renderLogs(false);
  if (dirty.rec || S.recording.active) { renderRec(); dirty.rec = false; }
  if (dirty.aliases) { renderAliases(); dirty.aliases = false; }
  const b = $("#logBadge");
  b.hidden = !S.unread; b.textContent = S.unread;
}
let rafPending = false;
function schedule() { if (!rafPending) { rafPending = true; requestAnimationFrame(() => { rafPending = false; render(); }); } }

function connect() {
  const es = new EventSource("/api/events");
  es.addEventListener("snapshot", ev => {
    resetState();
    consoleShown = 0;
    for (const e of JSON.parse(ev.data)) handle(e);
    S.unread = 0;
    Object.assign(dirty, { mesh: true, cal: true, console: true, wizard: true, tags: true, rec: true, aliases: true });
    renderLogs(true);
    schedule();
    loadStatus();
  });
  es.onmessage = ev => { for (const e of JSON.parse(ev.data)) handle(e); schedule(); };
  es.onerror = () => setSource(false, "dashboard server unreachable, retrying…");
}

async function loadStatus() {
  try {
    const s = await (await fetch("/api/status")).json();
    setSource(s.source_ok, `${s.source || "no source"} — ${s.source_text}`);
    S.aliases = s.config.aliases || {};
    S.recording = s.recording;
    const f = $("#settingsForm");
    for (const [k, v] of Object.entries(s.config)) if (f.elements[k]) f.elements[k].value = v;
    showFieldsets();
    Object.assign(dirty, { aliases: true, rec: true, mesh: true });
    schedule();
  } catch (e) { /* server down; EventSource retries */ }
}

function showFieldsets() {
  const t = $("#settingsForm").elements.source.value;
  for (const fs of $$("#settingsForm fieldset")) fs.hidden = fs.dataset.for !== t;
}

/* ---------- wiring ---------- */

for (const b of $$("#tabs button")) b.onclick = () => {
  $$("#tabs button").forEach(x => x.classList.toggle("active", x === b));
  $$(".tab").forEach(x => x.classList.toggle("active", x.id === "tab-" + b.dataset.tab));
  if (b.dataset.tab === "logs") { S.unread = 0; renderLogs(true); }
  dirty.mesh = true;
  render();
};
$("#win").onchange = render;
for (const id of ["#logLevel", "#logTag", "#logHideHb"]) $(id).onchange = () => renderLogs(true);
$("#logSearch").oninput = () => renderLogs(true);
$("#logPause").onclick = e => { logPaused = !logPaused; e.target.textContent = logPaused ? "Resume" : "Pause"; if (!logPaused) renderLogs(true); };
$("#logClear").onclick = () => { S.logs = []; renderLogs(true); };

for (const b of $$("[data-cmd]")) b.onclick = () => {
  if (b.dataset.confirm && !confirm(b.dataset.confirm)) return;
  sendCmd(b.dataset.cmd);
};
$("#rawForm").onsubmit = e => {
  e.preventDefault();
  const v = $("#rawCmd").value.trim();
  if (v) sendCmd(v).then(r => { if (r) $("#rawCmd").value = ""; });
};
function setDemo(state) {
  $("#demoTag").hidden = state === "LIVE";
  for (const b of $$("[data-demo]")) b.classList.toggle("primary", b.dataset.demo === state);
}
for (const b of $$("[data-demo]")) b.onclick = () => post("/api/demo", { state: b.dataset.demo }).then(r => { if (r) setDemo(r.state); });
fetch("/api/demo").then(r => r.json()).then(d => setDemo(d.state)).catch(() => {});

$("#calNext").onclick = wizardNext;
$("#calAbort").onclick = () => {
  if (W.session != null || W.phase !== "idle") sendCmd("calib abort");
  Object.assign(W, { idx: 0, phase: "idle", session: null }); renderWizard();
};
$("#calReset").onclick = () => { Object.assign(W, { idx: 0, phase: "idle", stepTs: 0, session: null }); renderWizard(); };

$("#markerForm").onsubmit = e => {
  e.preventDefault();
  const v = $("#markerText").value.trim();
  if (v) post("/api/marker", { text: v }).then(r => { if (r) $("#markerText").value = ""; });
};
$("#recBtn").onclick = () => post("/api/record", S.recording.active ? { action: "stop" } : { action: "start", name: $("#recName").value.trim() });

$("#nodes").addEventListener("change", e => {
  const mac = e.target.dataset.alias;
  if (mac) post("/api/alias", { mac, alias: e.target.value });
});
$("#aliasTable").addEventListener("click", e => {
  const mac = e.target.dataset.unalias;
  if (mac) post("/api/alias", { mac, alias: "" });
});

$("#settingsForm").elements.source.onchange = showFieldsets;
$("#settingsForm").onsubmit = async e => {
  e.preventDefault();
  const f = e.target, body = {};
  for (const x of f.elements) if (x.name) body[x.name] = x.type === "number" ? Number(x.value) : x.value;
  $("#settingsMsg").textContent = "applying…";
  const r = await post("/api/settings", body);
  $("#settingsMsg").textContent = r ? `now: ${r.source}` : "failed";
};

window.addEventListener("resize", schedule);
setInterval(() => { wizardTick(); schedule(); dirty.mesh = true; }, 1000);
resetState();
renderWizard();
connect();
