"use strict";

const filters = document.querySelector(".filters");
const studies = [...document.querySelectorAll("[data-topic]")];
const status = document.querySelector("#filter-status");
filters.hidden = false;
filters.addEventListener("click", event => {
  const button = event.target.closest("[data-filter]");
  if (!button) return;
  const topic = button.dataset.filter;
  for (const candidate of filters.querySelectorAll("button")) {
    candidate.setAttribute("aria-pressed", String(candidate === button));
  }
  for (const study of studies) study.hidden = topic !== "all" && study.dataset.topic !== topic;
  const visible = studies.filter(study => !study.hidden).length;
  status.textContent = visible === 1 ? "One study shown." : `${visible} studies shown.`;
});
