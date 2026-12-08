"use strict";

const get = id => document.getElementById(id);
const root = document.documentElement;
const dialog = get("request-dialog");
const box = get("message");
const kind = get("kind");
const search = get("search");
const policy = get("policy-sections");
let matches = [], selected = -1, pending;

function stored(key) {
  try { return localStorage.getItem("privacy-" + key); } catch { return null; }
}

function remember(key, value) {
  try { localStorage.setItem("privacy-" + key, value); } catch { /* The controls still work. */ }
}

function setTheme(dark) {
  root.dataset.theme = dark ? "dark" : "light";
  const button = get("theme");
  button.setAttribute("aria-pressed", String(dark));
  button.textContent = dark ? "Light mode" : "Dark mode";
}

function setSize(large) {
  document.body.classList.toggle("large-text", large);
  get("text-size").setAttribute("aria-pressed", String(large));
}

setTheme(stored("theme") === "dark");
setSize(stored("large") === "true");
get("theme").addEventListener("click", () => {
  const dark = root.dataset.theme !== "dark";
  setTheme(dark);
  remember("theme", dark ? "dark" : "light");
});
get("text-size").addEventListener("click", () => {
  const large = !document.body.classList.contains("large-text");
  setSize(large);
  remember("large", String(large));
});

function clearMatches() {
  for (const mark of matches) mark.replaceWith(document.createTextNode(mark.textContent));
  policy.normalize();
  matches = [];
  selected = -1;
}

function updateSearchStatus(query) {
  get("previous").disabled = !matches.length;
  get("next").disabled = !matches.length;
  get("search-status").textContent = matches.length
    ? selected < 0 ? matches.length + " matches" : "Match " + (selected + 1) + " of " + matches.length
    : query ? "No matches found" : "Search all sections";
}

function matchText() {
  clearMatches();
  const query = search.value.trim().toLowerCase();
  if (query) {
    const walker = document.createTreeWalker(policy, NodeFilter.SHOW_TEXT, {
      acceptNode: node => node.parentElement.closest("h3,p,dt,dd") ? NodeFilter.FILTER_ACCEPT : NodeFilter.FILTER_REJECT,
    });
    const textNodes = [];
    while (walker.nextNode()) textNodes.push(walker.currentNode);
    for (const node of textNodes) {
      const original = node.textContent;
      const canonical = original.toLowerCase();
      const pieces = document.createDocumentFragment();
      let start = 0, index;
      while ((index = canonical.indexOf(query, start)) >= 0) {
        pieces.append(original.slice(start, index));
        const mark = document.createElement("mark");
        mark.className = "search-hit";
        start = index + query.length;
        mark.textContent = original.slice(index, start);
        matches.push(mark);
        pieces.append(mark);
      }
      if (start) {
        pieces.append(original.slice(start));
        node.replaceWith(pieces);
      }
    }
  }
  updateSearchStatus(query);
}

function move(step) {
  if (pending) {
    clearTimeout(pending);
    pending = null;
    matchText();
  }
  if (!matches.length) return;
  matches[selected]?.classList.remove("current");
  selected = selected < 0 ? (step < 0 ? matches.length - 1 : 0) : (selected + step + matches.length) % matches.length;
  matches[selected].classList.add("current");
  matches[selected].scrollIntoView({block: "center"});
  updateSearchStatus(search.value.trim());
}

search.addEventListener("input", () => {
  clearTimeout(pending);
  pending = setTimeout(() => { pending = null; matchText(); }, 120);
});
search.addEventListener("keydown", event => {
  if (event.key === "Enter") {
    event.preventDefault();
    move(event.shiftKey ? -1 : 1);
  } else if (event.key === "Escape") {
    search.value = "";
    clearTimeout(pending);
    pending = null;
    matchText();
  }
});
get("previous").addEventListener("click", () => move(-1));
get("next").addEventListener("click", () => move(1));
document.addEventListener("keydown", event => {
  if ((event.ctrlKey || event.metaKey) && event.key.toLowerCase() === "k" && !dialog.open) {
    event.preventDefault();
    search.focus();
  }
});

function loadMessage() {
  box.value = get("request-" + kind.value).content.textContent.trim();
  get("copy-status").textContent = "";
}

let opener;
document.querySelectorAll("[data-request]").forEach(button => button.addEventListener("click", () => {
  opener = button;
  loadMessage();
  dialog.showModal();
  kind.focus();
}));
kind.addEventListener("change", loadMessage);
get("close").addEventListener("click", () => dialog.close());
dialog.addEventListener("close", () => {
  box.value = "";
  get("copy-status").textContent = "";
  opener?.focus();
});
get("copy").addEventListener("click", async () => {
  try {
    await navigator.clipboard.writeText(box.value);
    get("copy-status").textContent = "Message copied.";
  } catch {
    box.focus();
    box.select();
    get("copy-status").textContent = "The message is selected. Use your browser's Copy command.";
  }
});

const bot = (document.body.dataset.supportBot || new URLSearchParams(location.search).get("bot") || "").replace(/^@/, "");
if (/^[A-Za-z][A-Za-z0-9_]{4,31}$/.test(bot)) {
  get("bot-link").href = "https://t.me/" + bot;
  get("bot-link").hidden = false;
}

const faq = [...document.querySelectorAll(".faq details")];
let printState = [];
get("print").addEventListener("click", () => window.print());
window.addEventListener("beforeprint", () => {
  printState = faq.map(item => item.open);
  faq.forEach(item => { item.open = true; });
});
window.addEventListener("afterprint", () => faq.forEach((item, index) => { item.open = printState[index]; }));

const toc = get("toc");
const compact = matchMedia("(max-width: 760px)");
toc.open = !compact.matches;
compact.addEventListener("change", () => { toc.open = !compact.matches; });
toc.addEventListener("click", event => {
  if (compact.matches && event.target.closest("a")) toc.open = false;
});
root.classList.add("enhanced");
