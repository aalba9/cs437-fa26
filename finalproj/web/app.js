const $ = id => document.getElementById(id);
const clock = new Intl.DateTimeFormat("en-GB", {hour:"2-digit", minute:"2-digit"});
const time = t => t ? clock.format(t * 1000) : "—";
const nameOf = r => r.local ? "Hub" : r.node.slice(-4).toUpperCase();
const color = i => ["#195db1", "#b24a10", "#007465"][i % 3];
let state, rows, refresh = 0;

function readings() {
  const {nodes, wifi, mesh, counters:c} = state;
  nodes.sort((a,b) => b.reading.local - a.reading.local || a.reading.node.localeCompare(b.reading.node));
  const live = nodes.filter(n => !n.stale && n.reading.temperature_c != null).length;
  $("connection").textContent = `${live}/${state.expected_nodes} online (${state.now ? time(state.now) : "Clock unsynced"})`;
  $("nodes").innerHTML = nodes.map(({reading:r, stale, location}, i) => {
    const error = r.temperature_c == null;
    const status = stale ? "Stale" : error ? "Error" : "";
    return `<tr><th scope="row"><svg width="20" height="4"><rect width="14" height="4" fill="${color(i)}"/></svg><span>${nameOf(r)}</span> <small>${location}</small></th>
      <td>${error ? "—" : r.temperature_c.toFixed(1)+" °C"}</td><td>${error ? "—" : r.humidity_pct.toFixed(1)+"%"}</td>
      <td>${status ? `<strong>${status}</strong> ` : ""}${time(r.timestamp)}</td></tr>`;
  }).join("");
  const links = nodes.filter(n => n.lqi >= 0).map(n => `${nameOf(n.reading)} LQI ${n.lqi}`);
  $("health").textContent = `Wi-Fi ch. ${wifi.channel} (${wifi.rssi} dBm), Zigbee ch. ${mesh.channel}, joining ${mesh.join_remaining_s ? "open" : "closed"}
${links.join(", ")}
Uptime ${Math.floor(state.uptime_s/60)} min, ${c.history_slots_used} stored readings, ${c.duplicates} duplicates
${c.sensor_errors} sensor errors, ${c.storage_errors} storage errors, ${c.rx_overflow} queue drops`;
}

function plot() {
  if (!rows) return;
  const chart = $("chart"), key = $("metric").value, end = state.now;
  const data = rows.filter(r => r.timestamp && r.timestamp <= end && end-r.timestamp <= 86400);
  const values = data.map(r => r[key]).filter(v => v != null);
  if (!values.length) { chart.textContent = "No timed readings yet."; return; }
  const w = chart.clientWidth, ticks = w < 350 ? 2 : w < 600 ? 4 : 8;
  const lo = Math.floor(Math.min(...values)) - 1, hi = Math.ceil(Math.max(...values)) + 1;
  const x = t => (55 + (w-70) * (1 + (t-end)/86400)).toFixed(2);
  const y = v => (232 - 216 * (v-lo)/(hi-lo)).toFixed(2);
  let svg = `<svg viewBox="0 0 ${w} 270" data-end="${end}" role="img" aria-label="${$("metric").selectedOptions[0].text} over 24 hours">`;
  for (let i=0; i<=4; i++) {
    const v = lo + i*(hi-lo)/4;
    svg += `<path d="M55 ${y(v)}H${w-15}" stroke="#d9dfe8"/><text x="46" y="${+y(v)+4}" text-anchor="end">${v.toFixed(1)}</text>`;
  }
  for (let i=0; i<=ticks; i++) {
    const t = end - 86400*(1-i/ticks);
    svg += `<text x="${x(t)}" y="256" text-anchor="${i===ticks ? "end" : "middle"}">${time(t)}</text>`;
  }
  state.nodes.forEach(({reading,location},i) => {
    let path = "", last = 0;
    for (const r of data) {
      if (r.node !== reading.node) continue;
      if (r[key] == null) { last = 0; continue; }
      path += `${r.timestamp-last > 2.5*state.interval_s ? "M" : "L"}${x(r.timestamp)} ${y(r[key])}`;
      last = r.timestamp;
      svg += `<circle cx="${x(last)}" cy="${y(r[key])}" r="1.5" fill="${color(i)}"><title>${nameOf(r)} (${location}): ${r[key].toFixed(1)} at ${time(last)}</title></circle>`;
    }
    svg += `<path d="${path}" fill="none" stroke="${color(i)}" stroke-width="1.5" pointer-events="none"/>`;
  });
  chart.innerHTML = svg + "</svg>";
}

async function get(path) {
  const res = await fetch(path, {signal: AbortSignal.timeout(12000)});
  if (!res.ok) throw Error(res.status);
  return res.json();
}
async function poll() {
  try {
    state = await get("/api/status");
    readings();
    const brief = await get("/api/summary").catch(() => null);
    const ai = brief?.source === "ai";
    $("trend").textContent = ai ? brief.text : "";
    $("source").textContent = ai ? `Hourly AI trend (${time(brief.generated_at)})` : "";
    if (Date.now() >= refresh) {
      rows = await get("/api/history").catch(() => null);
      if (!rows) $("chart").textContent = "History unavailable.";
      else {
        rows.sort((a,b) => a.timestamp-b.timestamp);
        refresh = Date.now()+60000;
        plot();
      }
    }
  } catch {
    $("connection").textContent = "Hub offline";
    $("trend").textContent = $("source").textContent = "";
    document.querySelectorAll("#nodes td:last-child").forEach(cell => cell.textContent = "Stale");
  }
  setTimeout(poll, 5000);
}
$("metric").onchange = window.onresize = plot;
poll();
