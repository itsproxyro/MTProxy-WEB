"use strict";

const select = value => document.querySelector(value);
const number = new Intl.NumberFormat("en-US");
const timestamp = value => value ? value.replace("T", " ").replace("Z", " UTC") : "—";
const hour = new Intl.DateTimeFormat("en-GB", {month: "short", day: "numeric", hour: "2-digit",
  minute: "2-digit", hourCycle: "h23", timeZone: "UTC"});
const activeCards = new Map();
const missing = {
  incomplete: "Waiting for a complete sample from every configured worker.",
  unconfigured: "Start this proxy with --http-stats and a separate -p statistics port.",
  offline: "The proxy's statistics listener is not responding.",
  invalid: "The service returned an unrecognized statistics response.",
  configuration: "The WEB Backend stats port could not be loaded.",
  port_conflict: "This statistics port belongs to the WEB Backend.",
  no_native: "No running native MTProxy instance was found.",
  discovery: "Native process discovery is unavailable. Check access to /proc.",
};
let rawReports = new Map();
let rawOptions = "";
let updating = false;

function serviceCard(key, title, subtitle) {
  let card = activeCards.get(key);
  if (!card) {
    card = select("#service-card").content.firstElementChild.cloneNode(true);
    activeCards.set(key, card);
  }
  card.querySelector("h2").textContent = title;
  card.querySelector(".source-caption").textContent = subtitle;
  return card;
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
    if (value.endsWith(" UTC")) data.classList.add("timestamp");
    group.append(name, data);
    return group;
  }));
}

function markStatus(card, source, warning = "") {
  const badge = card.querySelector(".badge");
  badge.dataset.state = source?.available && !warning ? "ok" : "warning";
  badge.textContent = source?.available ? warning || "Online" : "Unavailable";
}

function lastSeen(card, source) {
  card.querySelector(".last-success").textContent = "Last successful update · " + timestamp(source?.lastSuccess);
}

function renderService(card, source) {
  lastSeen(card, source);
  const ok = source?.available;
  const info = source?.values ?? {};
  markStatus(card, source, info.workersStalled > 0 ? "Worker stalled" :
    source?.partial ? "Incomplete worker sample" :
    source?.failureDelta > 0 ? "New connection failures" : "");
  card.querySelector(".summary").hidden = !ok;
  const message = card.querySelector(".service-message");
  const count = info.clientConnections;
  message.hidden = Boolean(ok && count !== undefined);
  message.textContent = ok ? "This proxy did not report an active client connection count."
    : missing[source?.reason] || "Waiting for the first sample.";
  if (!ok) return;

  const details = [
    ["Active client TCP connections", format(count)],
    ["Active TCP connections", format(info.active)],
    ["Active inbound TCP connections", format(info.incoming)],
    ["Active outbound TCP connections", format(info.outgoing)],
    ["Ready upstream connections", format(info.ready)],
    [info.workers ? "Stats process uptime" : "Uptime", duration(info.uptime)],
    [info.workers ? "Stats process resident memory" : "Resident memory", bytes(info.memory)],
    ["Connection failures", format(info.connectionFailures)],
    ["New failures since previous sample", format(source.failureDelta)],
    ["Last increase observed", timestamp(source.lastFailureSeen)],
    [info.workers ? "Stats process ID" : "Process ID", format(info.pid)],
    ["TCP received ↓", bytes(info.rxBytes)], ["TCP sent ↑", bytes(info.txBytes)],
  ];
  if (info.workers) {
    details.push(["Supervisor process ID", format(info.supervisorPid)],
      ["Workers running", format(info.workersRunning) + " / " + format(info.workers)]);
    if (info.workersSampled !== undefined) {
      details.push(["Workers sampled", format(info.workersSampled)]);
    }
  }
  if (source.resources) {
    const {processes, sampledAt, stale} = source.resources;
    details.push([stale ? "Stale resource sample" : processes.partial ? "Partial resource sample" : "Resource sample",
      timestamp(sampledAt)],
      ["Process group PSS", bytes(processes.processGroupPssBytes)]);
    if (info.workers) {
      details.push(["Supervisor RSS", bytes(processes.supervisor?.rssBytes)],
        ["Worker RSS sum", bytes(processes.workerRssSumBytes)]);
    }
    for (const [index, worker] of processes.workers.entries()) {
      if (!worker) continue;
      const label = "Worker " + (index + 1) + " (PID " + worker.pid + ")";
      details.push([label + " RSS", bytes(worker.rssBytes)],
        [label + " PSS", bytes(worker.pssBytes)],
        [label + " open descriptors", format(worker.openFds) + " / " + format(worker.nofileSoft)]);
    }
  }
  entries(card.querySelector(".metrics"), details);
}

function renderHistory(history, nativeOnly) {
  const status = select("#history-status");
  const table = select("#history-table");
  status.hidden = Boolean(history);
  table.hidden = !history;
  if (!history) return;
  const columns = nativeOnly ? ["native"] : ["native", "web"];
  select("#hourly-connections").replaceChildren(...history.map(row => {
    const line = document.createElement("tr");
    const heading = document.createElement("th");
    heading.scope = "row";
    heading.textContent = hour.format(new Date(row.hour));
    line.append(heading);
    for (const source of columns) {
      for (const metric of ["average", "peak", "samples", "missing"]) {
        const cell = document.createElement("td");
        const sample = row[source];
        cell.textContent = metric === "missing" ? format(row[source + "Missing"])
          : metric === "samples" ? format(sample?.samples ?? 0) : format(sample?.[metric]);
        if (sample) cell.title = format(sample.samples) + " samples";
        line.append(cell);
      }
    }
    return line;
  }));
}

function renderClientIps(report, total) {
  const hasNative = total?.count > 0;
  select("#native-client-ips").hidden = !report && !hasNative;
  if (!report && !hasNative) return;
  select("#native-tcp-capacity").hidden = !hasNative;
  if (hasNative) {
    select("#native-tcp-total").textContent = format(total.clientConnections);
    const reporting = select("#native-tcp-reporting");
    const complete = total.complete ?? total.reporting;
    reporting.hidden = complete >= total.count;
    reporting.textContent = format(complete) + " of " + format(total.count) + " native instances fully sampled.";
  }
  select("#client-ips-overview").hidden = !report?.available;
  select("#client-ips-status").textContent = report?.available ? (report.stale ? "Stale IP sample · " : "IP sample · ") + timestamp(report.sampledAt)
    : report?.reason === "sampling" ? "Collecting client IPs…" : "Client IP sample unavailable.";
  if (!report?.available) return;
  select("#client-ips-two-way").textContent = format(report.twoWay);
  select("#client-ips-all").textContent = format(report.unique);
  select("#client-ips-rows").replaceChildren(...report.ports.map(source => {
    const row = document.createElement("tr");
    const label = document.createElement("th");
    label.scope = "row";
    label.textContent = ":" + source.port;
    row.append(label);
    for (const value of [source.twoWay, source.unique]) {
      const numberCell = document.createElement("td");
      numberCell.textContent = format(value);
      row.append(numberCell);
    }
    return row;
  }));
}

function renderRelay(source) {
  const card = select("#relay");
  lastSeen(card, source);
  markStatus(card, source, source?.failureDelta > 0 ? "New stream rejections" : "");
  const info = source?.values ?? {};
  entries(card.querySelector(".relay-metrics"), [
    ["Active sessions", format(info.sessions)], ["Active streams", format(info.streams)],
    ["Rejected streams", format(info.connectionFailures)],
    ["New rejections since previous sample", format(source?.failureDelta)],
    ["Last increase observed", timestamp(source?.lastFailureSeen)],
    ["Bytes received", bytes(info.rxBytes)], ["Bytes sent", bytes(info.txBytes)],
  ]);
}

function renderServices(data, nativeOnly) {
  const cards = [];
  const options = [];
  const addProxy = (key, title, subtitle, report) => {
    const card = serviceCard(key, title, subtitle);
    renderService(card, report);
    cards.push([key, card]);
    options.push([key, title, report.raw]);
  };

  if (!nativeOnly) {
    addProxy("web", "WEB Backend", "MTProto connections served through the relay", data.sources.web);
    options.push(["relay", "WEB Relay", data.sources.relay.raw]);
  }

  const instances = data.nativeInstances || [];
  if (instances.length) {
    for (const instance of instances) {
      const ports = instance.clientPorts;
      const key = "native-" + (instance.pid || instance.statsPort);
      const title = ports.length ? "Native · " + ports.map(port => ":" + port).join(", ")
        : "Native · stats :" + instance.statsPort;
      const subtitle = instance.statsPort ? "Stats port " + instance.statsPort : "Statistics listener unavailable";
      addProxy(key, title, subtitle + (instance.pid ? " · PID " + instance.pid : ""), instance);
    }
  } else {
    addProxy("native", "Native proxy", "Direct MTProxy connections", data.sources.native);
  }

  const grid = select("#service-grid");
  grid.dataset.nativeOnly = nativeOnly;
  const elements = cards.map(([, card]) => card);
  if (grid.children.length !== elements.length || elements.some((card, i) => grid.children[i] !== card)) {
    grid.replaceChildren(...elements);
  }
  const visible = new Set(cards.map(([key]) => key));
  for (const key of activeCards.keys()) if (!visible.has(key)) activeCards.delete(key);

  const picker = select("#sources");
  const signature = JSON.stringify(options.map(([key, title]) => [key, title]));
  if (signature !== rawOptions) {
    const previous = picker.value;
    picker.replaceChildren(...options.map(([key, title]) => {
      const option = document.createElement("option");
      option.value = key;
      option.textContent = title;
      return option;
    }));
    picker.value = options.some(([key]) => key === previous) ? previous : options[0][0];
    rawOptions = signature;
  }
  picker.hidden = options.length < 2;
  rawReports = new Map(options.map(([key, , raw]) => [key, raw]));
}

function selectedSource() {
  const key = select("#sources").value;
  return {key, report: rawReports.get(key) ?? ""};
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
    const nativeOnly = data.nativeOnly === true;
    renderClientIps(data.nativeClientIps, data.nativeSummary);
    renderServices(data, nativeOnly);
    select("#relay").hidden = nativeOnly;
    if (!nativeOnly) renderRelay(data.sources.relay);
    for (const element of document.querySelectorAll("[data-web-history]")) element.hidden = nativeOnly;
    select("#copy").hidden = nativeOnly && !globalThis.isSecureContext;
    renderHistory(data.history, nativeOnly);
    renderRaw();
    select("#last-sample").textContent = "Last poll · " + timestamp(data.sampledAt);
  } catch (error) {
    select("#last-sample").textContent = "Could not refresh statistics. Displayed values may be stale.";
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
