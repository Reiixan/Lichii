import { filePath, get, query } from "./api.js";
import { clean, h, icon } from "./dom.js";
import { bytes, count } from "./format.js";

const LIMIT = 200;
const TONES = { Critical: "accent-light", Error: "warning", Warning: "warning" };
const FILES = { current: "logs/eden_log.txt", previous: "logs/eden_log.txt.old" };

/** Splits text around matches of `term`, so a match can be marked without building HTML. */
function marked(text, term) {
  if (!term) return text;
  const lower = text.toLowerCase();
  // Some letters change length in lower case, which would shift every match after them.
  if (lower.length !== text.length) return text;
  const parts = [];
  let from = 0;
  for (let at = lower.indexOf(term); at >= 0; at = lower.indexOf(term, from)) {
    parts.push(text.slice(from, at), h("mark", {}, text.slice(at, at + term.length)));
    from = at + term.length;
  }
  return [...parts, text.slice(from)];
}

export function logLine(line, failure, term = "") {
  const hot = line.number === failure;
  const seconds = /^(\d+\.\d{3})\d*$/.exec(line.time)?.[1] ?? line.time;
  return h("li", { class: hot ? "hot" : "", "data-line": line.number },
    h("span", { class: "number" }, line.number), h("span", { class: "tone-secondary" }, clean(seconds)),
    h("span", { class: `clip tone-${TONES[line.level] ?? "secondary"}`, title: clean(line.level) }, clean(line.class), line.level && h("span", { class: "sr" }, ` ${clean(line.level)}`)),
    h("span", { class: `message untrusted ${hot || TONES[line.level] ? "" : "soft"}` }, marked(clean(line.message), term)));
}

/** The log of one session, a piece at a time: filtered by level, searched, and read backwards from the end. */
export function logViewer(report) {
  const { log, previous_log: previous } = report.summary;
  const digests = { current: log, previous };
  const failureIn = (session) => digests[session]?.failure?.line_number;
  let session = (report.matched_by === "previous_log" && previous) || !log ? "previous" : "current";
  let level = "";
  let term = "";
  let turn = 0;

  const list = h("ol", { class: "log-lines", tabindex: "0", "aria-label": "Log lines" });
  const status = h("span", { class: "quiet", role: "status" });
  const raw = h("a", { class: "link", target: "_blank", rel: "noopener noreferrer" });
  const chips = h("div", { class: "actions", role: "group", "aria-label": "Level" });
  const sessions = h("div", { class: "segments compact", role: "group", "aria-label": "Session" });
  const find = h("input", { type: "search", placeholder: "Find in log", "aria-label": "Find in log", maxlength: 200 });

  const more = (label, load) => {
    const go = h("button", { type: "button", class: "link more", on: { click: () => load(go) } }, label);
    return h("li", { class: "more-line" }, go);
  };
  const read = (values) => get(query(`/reports/${report.id}/log`, { session, level, q: term, limit: LIMIT, ...values }));
  const lines = (answer) => answer.lines.map((line) => logLine(line, failureIn(session), term.toLowerCase()));

  function earlier(first) {
    return more("Show earlier lines", async (go) => {
      const mine = turn;
      const answer = await read({ before: first }).catch((error) => { status.textContent = error.message; });
      if (mine !== turn || !answer) return;
      const height = list.scrollHeight;
      go.parentElement.replaceWith(...(answer.more ? [earlier(answer.lines[0].number)] : []), ...lines(answer));
      list.scrollTop += list.scrollHeight - height;
      list.focus();
    });
  }

  function later(last) {
    return more("Show later lines", async (go) => {
      const mine = turn;
      const answer = await read({ after: last }).catch((error) => { status.textContent = error.message; });
      if (mine !== turn || !answer) return;
      go.parentElement.replaceWith(...lines(answer), ...(answer.more ? [later(answer.lines.at(-1).number)] : []));
      list.focus();
    });
  }

  async function load() {
    const mine = ++turn;
    const failure = failureIn(session);
    const around = failure && !level && !term;
    status.textContent = "Reading the log";
    let answer;
    try {
      answer = await read(around ? { before: failure + 50 } : {});
    } catch (error) {
      if (mine !== turn) return;
      // The ZIP may be gone while its summary, with the last lines, is still here.
      const kept = digests[session]?.last_lines ?? [];
      list.replaceChildren(...kept.map((text) => h("li", { class: "whole" }, h("span", { class: "message untrusted" }, clean(text)))));
      status.textContent = error.status !== 404 ? error.message : kept.length ? `Only the last ${count(kept.length)} lines were kept.` : "This log isn't there.";
      raw.hidden = true;
      return;
    }
    if (mine !== turn) return;
    const last = answer.lines.at(-1)?.number;
    const rest = around && last < answer.line_count;
    list.replaceChildren(...(answer.more ? [earlier(answer.lines[0].number)] : []), ...lines(answer), ...(rest ? [later(last)] : []));
    status.textContent = level || term ? `${count(answer.match_count)} of ${count(answer.line_count)} lines match` : rest ? `${count(answer.line_count)} lines` : `End of the log, ${count(answer.line_count)} lines`;
    raw.hidden = false;
    raw.href = filePath(report.id, FILES[session]);
    raw.replaceChildren(`Open raw file, ${bytes(answer.bytes)}`, icon("arrow-square-out", 14));
    const hot = list.querySelector(".hot");
    list.scrollTop = hot ? hot.offsetTop - list.clientHeight / 2 : list.scrollHeight;
  }

  function draw() {
    const digest = digests[session];
    const options = [["", "All", ""], ["critical", `Critical ${count(digest?.criticals)}`, "accent-light"], ["error", `Error ${count(digest?.errors)}`, "warning"], ["warning", `Warning ${count(digest?.warnings)}`, ""]];
    chips.replaceChildren(...options.map(([key, label, tone]) => h("button", { type: "button", class: `chip ${tone && key !== level ? `tone-${tone}` : ""}`, "aria-pressed": String(key === level),
      on: { click: () => { level = key; draw(); chips.children[options.findIndex(([k]) => k === key)].focus(); } } }, label)));
    sessions.replaceChildren(...[["current", "This session"], ["previous", "Previous session"]].map(([key, label], i) => h("button", { type: "button", "aria-pressed": String(key === session), disabled: !digests[key],
      on: { click: () => { session = key; draw(); sessions.children[i].focus(); } } }, label)));
    load();
  }

  let typing;
  find.addEventListener("input", () => {
    clearTimeout(typing);
    typing = setTimeout(() => { term = find.value.trim(); load(); }, 250);
  });
  if (log || previous) draw();

  return h("section", { class: "section" },
    h("div", { class: "section-head" }, h("h2", {}, "Log"), (log || previous) && sessions, h("span", { class: "grow" }), h("span", { class: "quiet" }, "Private. A log can still contain file paths")),
    log || previous ? h("div", { class: "panel" },
      h("div", { class: "log-tools" }, chips, h("span", { class: "grow" }), h("div", { class: "find" }, icon("magnifying-glass", 14), find)),
      list, h("div", { class: "panel-foot" }, status, h("span", { class: "grow" }), raw))
      : h("div", { class: "missing" }, icon("info", 22, "secondary"), h("p", { class: "body" }, "There is no log in this ZIP.")));
}
