"use strict";

const select = value => document.querySelector(value);
const number = new Intl.NumberFormat("fa-IR");
const time = new Intl.DateTimeFormat("fa-IR", {hour: "2-digit", minute: "2-digit", second: "2-digit"});
const activeCards = new Map();
const label = {
  web: ["بک‌اند WEB", "اتصال‌های MTProto پشت رله"],
  native: ["پروکسی عادی", "اتصال‌های مستقیم MTProxy"],
};
const missing = {
  unconfigured: "پورت آمار این سرویس در تنظیمات پنل وارد نشده است.",
  offline: "سرویس آمار روی پورت تنظیم‌شده پاسخ نمی‌دهد.",
  invalid: "پاسخ سرویس با قالب آمار MTProxy سازگار نیست.",
};
let sources = {};
let updating = false;

for (const [source, [title, subtitle]] of Object.entries(label)) {
  const card = select("#service-card").content.firstElementChild.cloneNode(true);
  card.querySelector("h2").textContent = title;
  card.querySelector(".source-caption").textContent = subtitle;
  card.querySelector(".badge").textContent = "در حال بررسی";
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
  if (hours) parts.push(format(hours) + " ساعت");
  if (minutes) parts.push(format(minutes) + " دقیقه");
  if (!hours) parts.push(format(seconds) + " ثانیه");
  return parts.join(" و ");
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
  badge.textContent = source?.available ? (hasFailures ? "فعال با خطای ثبت‌شده" : "فعال") : "آمار در دسترس نیست";
}

function renderService(card, source) {
  const ok = source?.available;
  const info = source?.values ?? {};
  markStatus(card, source, info.connectionFailures > 0);
  card.querySelector(".summary").hidden = !ok;
  const message = card.querySelector(".service-message");
  message.hidden = Boolean(ok);
  message.textContent = missing[source?.reason] || "هنوز آماری دریافت نشده است.";
  if (!ok) return;

  entries(card.querySelector(".metrics"), [
    ["کل اتصال‌های فعال", format(info.active)],
    ["اتصال‌های خروجی آماده", format(info.ready)],
    ["مدت فعالیت", duration(info.uptime)],
    ["حافظهٔ RAM", bytes(info.memory)],
    ["خطاهای اتصال", format(info.connectionFailures)],
    ["شناسهٔ فرایند (PID)", format(info.pid)],
  ]);
  const incoming = info.incoming ?? 0;
  const outgoing = info.outgoing ?? 0;
  const bar = card.querySelectorAll(".bar span");
  bar[0].style.flexGrow = String(incoming);
  bar[1].style.flexGrow = String(outgoing);
  card.querySelector(".inbound").textContent = format(info.incoming) + " ورودی";
  card.querySelector(".outbound").textContent = format(info.outgoing) + " خروجی";
  entries(card.querySelector(".traffic"), [
    ["TCP دریافتی ↓", bytes(info.rxBytes)], ["TCP ارسالی ↑", bytes(info.txBytes)],
  ]);
}

function renderRelay(source) {
  const card = select("#relay");
  markStatus(card, source);
  const info = source?.values ?? {};
  entries(card.querySelector(".relay-metrics"), [
    ["نشست فعال", format(info.sessions)], ["استریم فعال", format(info.streams)],
    ["دادهٔ ورودی", bytes(info.rxBytes)], ["دادهٔ خروجی", bytes(info.txBytes)],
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
    ? report.split("\n").filter(line => line.toLowerCase().includes(search)).join("\n") || "نتیجه‌ای پیدا نشد."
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
    if (!response.ok) throw Error("قرائت آمار ناموفق بود.");
    const data = await response.json();
    sources = data.sources;
    for (const [name, card] of activeCards) renderService(card, sources[name]);
    renderRelay(sources.relay);
    renderRaw();
    select("#last-sample").textContent = "آخرین دریافت " + time.format(new Date(data.sampledAt));
  } catch (error) {
    select("#last-sample").textContent = "دریافت آمار انجام نشد. دوباره تلاش کنید.";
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
    select("#copy-status").textContent = "متن کامل کپی شد.";
  } catch (error) {
    select("#copy-status").textContent = "مرورگر اجازهٔ کپی نداد. از دانلود TXT استفاده کنید.";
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
