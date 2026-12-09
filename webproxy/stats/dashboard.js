"use strict";

const select = value => document.querySelector(value);
const number = new Intl.NumberFormat("en-US");
const time = new Intl.DateTimeFormat("en-US", {hour: "2-digit", minute: "2-digit", second: "2-digit"});
const hour = new Intl.DateTimeFormat("en-GB", {month: "short", day: "numeric", hour: "2-digit",
  minute: "2-digit", hourCycle: "h23", timeZone: "UTC"});
const activeCards = new Map();
const label = {
  web: ["WEB backend", "MTProto connections served through the relay"],
  native: ["Native proxy", "Direct MTProxy connections"],
};
const missing = {
  unconfigured: "A statistics port is required for this service.",
  offline: "The configured statistics port is not responding.",
  invalid: "The service returned an unrecognized statistics response.",
};
let sources = {};
let updating = false;

for (const [source, [title, subtitle]] of Object.entries(label)) {
  const card = select("#service-card").content.firstElementChild.cloneNode(true);
  card.querySelector("h2").textContent = title;
  card.querySelector(".source-caption").textContent = subtitle;
  card.querySelector(".badge").textContent = "Checking";
  card.querySelector(".summary").hidden = true;
  select("#service-grid").append(card);
  activeCards.set(source, card);
}

function format(value) {
  return typeof value === "number" ? number.format(value) : "—";
}

function bytes(value) {
  if (typeof value !== "number") return "—";
  const units = ["B", "KiB", "MiB", "GiB", "TiB"];
  let unit = 0;
  while (value >= 1024 && unit < units.length - 1) {
    value /= 1024;
    ++unit;
  }
  return format(unit ? Math.round(value * 100) / 100 : value) + " " + units[unit];
}

function duration(value) {
  if (typeof value !== "number") return "—";
  const hours = Math.floor(value / 3600);
  const minutes = Math.floor((value % 3600) / 60);
  const seconds = value % 60;
  const parts = [];
  if (hours) parts.push(format(hours) + " hr");
  if (minutes) parts.push(format(minutes) + " min");
  if (!hours) parts.push(format(seconds) + " sec");
  return parts.join(" ");
}

function entries(container, rows) {
  container.replaceChildren(...rows.map(([title, value]) => {
    const group = document.createElement("div");
    const name = document.createElement("dt");
    const data = document.createElement("dd");
    name.textContent = title;
    data.textContent = value;
    group.append(name, data);
    return group;
  }));
}

function markStatus(card, source, hasFailures = false) {
  const badge = card.querySelector(".badge");
  badge.dataset.state = source?.available && !hasFailures ? "ok" : "warning";
  badge.textContent = source?.available ? (hasFailures ? "Online · errors recorded" : "Online") : "Unavailable";
}

function renderService(card, source) {
  const ok = source?.available;
  const info = source?.values ?? {};
  markStatus(card, source, info.connectionFailures > 0);
  card.querySelector(".summary").hidden = !ok;
  const message = card.querySelector(".service-message");
  message.hidden = Boolean(ok);
  message.textContent = missing[source?.reason] || "Waiting for the first sample.";
  if (!ok) return;

  card.querySelector(".client-metric dd").textContent = format(info.clientConnections);
  entries(card.querySelector(".metrics"), [
    ["Ready upstream connections", format(info.ready)],
    ["Uptime", duration(info.uptime)],
    ["Resident memory", bytes(info.memory)],
    ["Connection failures", format(info.connectionFailures)],
    ["Process ID", format(info.pid)],
    ["TCP received ↓", bytes(info.rxBytes)], ["TCP sent ↑", bytes(info.txBytes)],
  ]);
}

function renderHistory(history) {
  const status = select("#history-status");
  const table = select("#history-table");
  status.hidden = Boolean(history);
  table.hidden = !history;
  if (!history) return;
  select("#hourly-connections").replaceChildren(...history.map(row => {
    const line = document.createElement("tr");
    const heading = document.createElement("th");
    heading.scope = "row";
    heading.textContent = hour.format(new Date(row.hour));
    line.append(heading);
    for (const source of ["native", "web"]) {
      for (const metric of ["average", "peak"]) {
        const cell = document.createElement("td");
        const sample = row[source];
        cell.textContent = format(sample?.[metric]);
        if (sample) cell.title = format(sample.samples) + " samples";
        line.append(cell);
      }
    }
    return line;
  }));
}

function renderRelay(source) {
  const card = select("#relay");
  markStatus(card, source);
  const info = source?.values ?? {};
  entries(card.querySelector(".relay-metrics"), [
    ["Active sessions", format(info.sessions)], ["Active streams", format(info.streams)],
    ["Bytes received", bytes(info.rxBytes)], ["Bytes sent", bytes(info.txBytes)],
  ]);
}

function selectedSource() {
  const key = select("[name=source]:checked").value;
  return {key, report: sources[key]?.raw ?? ""};
}

function renderRaw() {
  const {report} = selectedSource();
  const search = select("#search").value.trim().toLowerCase();
  select("#raw-output").textContent = report && search
    ? report.split("\n").filter(line => line.toLowerCase().includes(search)).join("\n") || "No matching counters."
    : report;
  select("#copy").disabled = !report;
  select("#download").disabled = !report;
}

async function refresh() {
  if (updating) return;
  updating = true;
  const button = select("#refresh");
  button.disabled = true;
  try {
    const response = await fetch("data.json", {cache: "no-store", credentials: "omit"});
    if (!response.ok) throw Error("The statistics request failed.");
    const data = await response.json();
    sources = data.sources;
    for (const [name, card] of activeCards) renderService(card, sources[name]);
    renderRelay(sources.relay);
    renderHistory(data.history);
    renderRaw();
    select("#last-sample").textContent = "Updated at " + time.format(new Date(data.sampledAt));
  } catch (error) {
    select("#last-sample").textContent = "Could not refresh statistics. Try again.";
  } finally {
    updating = false;
    button.disabled = false;
  }
}

select("#refresh").addEventListener("click", refresh);
select("#sources").addEventListener("change", () => {
  select("#copy-status").textContent = "";
  renderRaw();
});
select("#search").addEventListener("input", renderRaw);
select("#copy").addEventListener("click", async () => {
  const {report} = selectedSource();
  try {
    await navigator.clipboard.writeText(report);
    select("#copy-status").textContent = "Full output copied.";
  } catch (error) {
    select("#copy-status").textContent = "Clipboard access was unavailable. Use Download TXT.";
  }
});
select("#download").addEventListener("click", () => {
  const {key, report} = selectedSource();
  const url = URL.createObjectURL(new Blob([report], {type: "text/plain;charset=utf-8"}));
  const link = document.createElement("a");
  link.href = url;
  link.download = "mtproxy-" + key + "-stats.txt";
  link.click();
  setTimeout(() => URL.revokeObjectURL(url), 1000);
});
refresh();
setInterval(() => { if (!document.hidden) refresh(); }, 10000);
