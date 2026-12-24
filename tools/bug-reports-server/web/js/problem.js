import { capyDialog, issueDialog, markFixed, problemMenu, quickly, setStatus, unlinkIssue } from "./actions.js";
import { filePath, get, query, zipPath, zoned } from "./api.js";
import { clean, h, icon } from "./dom.js";
import { ago, count, dayTime, plural } from "./format.js";
import { logLine } from "./log.js";
import { button, buttonLink, happened, iconButton, meter, outside, sectionHead, select, tile, time } from "./parts.js";
import { reportRow } from "./reports.js";
import { buildDetail, buildName, fixedIn, gameName, gpuName, HAPPENED_KIND, inText, issueName, onlyVendor, quote, STATUS } from "./words.js";

const NEWEST = 5;
const SHOWN_FRAMES = 7;
const SHOWN_SHARES = 6;
const KIND_TITLE = { crashed: "Where it crashed", froze: "Where it froze", stuck_at_loading: "What the log says", player_report: "What the log says" };

function builds(problem) {
  const start = problem.started_in;
  const list = problem.build_counts;
  if (!list.length) return null;
  const top = Math.max(...list.map((b) => b.reports), 1);
  const older = start && start.older_reports > start.previous_build_reports ? ` All older builds together sent ${count(start.older_reports)}.` : "";
  return h("section", { class: "section" },
    sectionHead(start ? `Started in ${inText(buildName(start.build))}` : "Builds",
      start?.compare_url && h("a", { class: "link", ...outside(start.compare_url) }, "Compare the two builds", icon("arrow-square-out", 14))),
    h("p", { class: "body" }, start
      ? `${buildName(start.previous_build)} sent ${plural(start.previous_build_reports, "report")} about this game and none about this problem.${older}`
      : problem.builds.unknown ? `${plural(problem.builds.unknown, "report has", "reports have")} an unknown build, so it isn't clear where this started.`
        : "There aren't enough reports from older builds to say where this started."),
    h("ul", { class: "build-bars", tabindex: 0, "aria-label": "Reports in each build" }, list.map((b) => h("li", { title: buildDetail(b) },
      h("div", { class: "area" }, h("span", { class: b.reports ? "" : "none", style: { height: `${b.reports ? Math.max(4, Math.round((b.reports / top) * 56)) : 3}px` } })),
      h("div", { class: "small strong clip" }, buildName(b)),
      h("div", { class: `small ${b.reports ? "tone-accent-light" : "soft"}` }, `${count(b.reports)} of these`),
      h("div", { class: "quiet" }, `${count(b.other_reports)} other ${b.other_reports === 1 ? "report" : "reports"}`)))));
}

function stackPanel(problem, failure) {
  const list = h("ol", { class: "frames", start: 0 });
  const code = /exception (0x[0-9a-fA-F]+)/.exec(failure.line)?.[1];
  const add = (frames, from) => list.append(...frames.map((f, i) => h("li", { class: from + i === 0 ? "hot" : "" },
    h("span", { class: "index" }, from + i), h("span", { class: "untrusted" }, clean(f.module)), h("span", { class: "grow" }), h("span", { class: "where" }, `+${clean(f.offset)}`))));
  add(failure.frames.slice(0, SHOWN_FRAMES), 0);
  const rest = failure.frames.slice(SHOWN_FRAMES);
  const more = rest.length > 0 && h("button", { type: "button", class: "link", on: { click: () => { add(rest, SHOWN_FRAMES); more.remove(); list.children[SHOWN_FRAMES].setAttribute("tabindex", "-1"); list.children[SHOWN_FRAMES].focus(); } } },
    `Show ${plural(rest.length, "more frame", "more frames")}`, icon("caret-down", 12));
  return h("div", { class: "panel" },
    h("div", { class: "panel-head" }, icon("warning-circle", 18, "accent-light"),
      h("span", { class: "strong untrusted" }, code === "0xc0000005" ? "Access violation" : clean(failure.title), failure.thread && ` on thread ${clean(failure.thread)}`),
      h("span", { class: "grow" }), code && h("span", { class: "mono quiet" }, code)),
    failure.frames.length ? list : h("p", { class: "log-lines untrusted pad" }, clean(failure.line)),
    h("div", { class: "panel-foot" }, more, h("span", { class: "grow" }),
      h("span", { class: "quiet" }, failure.frames.length ? "Module and offset only. Function names aren't available yet" : `Line ${count(failure.line_number)} of the ${failure.session === "previous" ? "previous" : "current"} session's log`)));
}

/** The few log lines around the failure, read when the tab opens. */
async function logPanel(failure) {
  const { lines } = await get(query(`/reports/${failure.report_id}/log`, { session: failure.session, before: failure.line_number + 4, limit: 12 }));
  return h("div", { class: "panel" },
    h("ol", { class: "log-lines" }, lines.map((line) => logLine(line, failure.line_number))),
    h("div", { class: "panel-foot" }, h("span", { class: "quiet" }, `From ${failure.report_id}, ${failure.session === "previous" ? "previous" : "same"} session`), h("span", { class: "grow" }),
      h("a", { class: "link", href: `/reports/${failure.report_id}` }, "Open the whole log", icon("caret-right", 12))));
}

function failureSection(problem) {
  const failure = problem.failure;
  const title = KIND_TITLE[problem.happened] ?? KIND_TITLE.player_report;
  if (!failure) {
    return h("section", { class: "section" }, sectionHead(title), h("div", { class: "missing" }, icon("info", 22, "secondary"),
      h("p", { class: "body" }, "None of the logs name a known failure. ", problem.happened === "stuck_at_loading" || problem.happened === "froze" ? "What each thread was waiting for isn't recorded yet." : "Open a report to read its log.")));
  }
  const body = h("div", {}, stackPanel(problem, failure));
  const tabs = [["stack", failure.frames.length ? "Stack" : "Failure"], ["log", "Log from the ZIP"]].map(([key, label], i) =>
    h("button", { type: "button", "aria-pressed": i ? "false" : "true", on: { click: async () => {
      for (const tab of tabs) tab.setAttribute("aria-pressed", String(tab === tabs[i]));
      const panel = key === "stack" ? stackPanel(problem, failure)
        : await logPanel(failure).catch((error) => h("div", { class: "missing" }, h("p", { class: "body" }, error.status === 404 ? "The ZIP with this log is gone." : error.message)));
      if (tabs[i].getAttribute("aria-pressed") === "true") body.replaceChildren(panel);
    } } }, label));
  return h("section", { class: "section" }, sectionHead(title, h("div", { class: "segments compact", role: "group", "aria-label": "Show" }, tabs)), body);
}

function shares(title, note, items, total) {
  if (!items.length) return null;
  const shown = items.slice(0, SHOWN_SHARES);
  return h("div", {}, h("div", { class: "group" }, h("h3", {}, title), note && h("span", { class: "quiet" }, note)),
    h("ul", {}, shown.map((item) => h("li", { class: "share" }, h("span", { class: "clip untrusted", title: clean(item.name) }, gpuName(item.name)), meter(item.reports / total), h("span", { class: "n" }, count(item.reports))))),
    items.length > shown.length && h("p", { class: "quiet" }, `and ${count(items.length - shown.length)} more`));
}

function whereItHappens(ctx, problem) {
  const total = problem.reports;
  const vendor = onlyVendor(problem);
  const detail = [shares("Graphics card", vendor && `All ${vendor}`, problem.gpus, total), shares("Driver", "", problem.drivers, total),
    shares("System", "", problem.systems, total), problem.game_versions.length > 1 && shares("Game version", "", problem.game_versions, total)];
  if (!problem.gpus.length && !problem.systems.length) return null;
  const brands = ctx.phone && problem.gpu_vendors.length > 1;
  return h("section", { class: "section" }, sectionHead("Where it happens", h("span", { class: "quiet" }, plural(total, "report"))),
    h("div", { class: "shares" }, brands ? [shares("Brand", "", problem.gpu_vendors, total), h("details", {}, h("summary", { class: "link" }, "Cards, drivers and systems"), h("div", { class: "shares" }, detail))] : detail));
}

function screenshot(problem) {
  const shot = problem.screenshot;
  if (!shot) {
    return h("section", { class: "section" }, sectionHead("Screenshot"), h("div", { class: "missing" }, icon("image", 22, "secondary"),
      h("p", { class: "body" }, "None yet. It appears when a ZIP with a screenshot comes in.")));
  }
  return h("section", { class: "section shot-section", "aria-label": "Newest screenshot" },
    h("a", { href: `/reports/${shot.report_id}`, tabindex: "-1", "aria-hidden": "true" }, h("img", { class: "shot", src: filePath(shot.report_id, "screenshot.png"), alt: "" })),
    h("div", { class: "shot-line" }, h("div", { class: "two grow" }, h("span", { class: "strong clip untrusted" }, shot.description ? quote(shot.description) : "No description"), h("span", { class: "small soft" }, `From ${shot.report_id}, sent with Ctrl+F12`)),
      buttonLink("Open", `/reports/${shot.report_id}`, { kind: "small-button", "aria-label": `Open ${shot.report_id}` })));
}

const linkedIssue = (problem) => h("a", { class: "linked", ...outside(problem.issue) }, icon("github-logo", 18, "soft"), h("span", { class: "grow" }, `${issueName(problem.issue)}, linked`), icon("arrow-square-out", 16, "soft"));

function issueCard(ctx, problem) {
  return h("section", { class: "section" }, sectionHead("GitHub issue"), h("div", { class: "card issue" },
    problem.issue ? linkedIssue(problem) : h("p", { class: "soft" }, "No issue is linked."),
    h("div", { class: "actions" }, button(problem.issue ? "Change" : "Link an issue", { kind: "small-button", on: { click: () => issueDialog(ctx, problem) } }),
      problem.issue && button("Unlink", { kind: "small-button ghost", on: { click: quickly(() => unlinkIssue(ctx, problem)) } }))));
}

function progress(problem) {
  const working = problem.status === "investigating";
  if (!working && !problem.note) return null;
  return h("section", { class: "card progress", "aria-label": working ? "In progress" : "Note" },
    h("div", { class: "kind" }, icon(working ? "clock" : "chat-circle", 20, "purple"), h("span", { class: "strong grow" }, working ? "In progress" : "Note"), working && h("span", { class: "small soft" }, time(problem.status_at))),
    h("p", { class: "body untrusted lines" }, problem.note ? clean(problem.note) : "Nobody has added a note yet."),
    working && problem.issue && [h("hr", {}), linkedIssue(problem)]);
}

function reportList(ctx, problem, reports) {
  return h("section", { class: "section" }, sectionHead("Reports",
    h("a", { class: "link", href: `/reports?problem=${problem.id}` }, `All ${count(problem.reports)}${problem.zips < problem.reports ? `, ${count(problem.zips)} with a ZIP` : ""}`, icon("caret-right", 14))),
  h("ul", { "aria-label": "Newest reports" }, reports.slice(0, NEWEST).map((r) => reportRow(ctx, r))));
}

const number = (value, label) => h("div", {}, h("dt", {}, label), h("dd", {}, value));

export async function problemPage(ctx, id) {
  const [problem, { reports }, order] = await Promise.all([
    get(zoned(`/problems/${id}`)), get(query("/reports", { problem: id, limit: 50 })), get(zoned("/problems", { status: "open", limit: 200 }))]);
  const at = order.problems.findIndex((p) => p.id === problem.id);
  const withZip = reports.find((r) => r.zip.stored && r.state !== "uploading");
  problem.newest_zip = withZip && zipPath(withZip.id);
  const [, tone] = STATUS[problem.status];
  const kind = happened(HAPPENED_KIND[problem.happened]);
  const start = problem.started_in && buildName(problem.started_in.build);
  const menu = (event) => problemMenu(ctx, problem, event.currentTarget, ctx.phone);
  const dots = iconButton("dots-three", "More actions", { "aria-haspopup": "menu", "aria-expanded": "false", "data-key": "menu", on: { click: menu } });
  const step = (to, name, label) => (order.problems[to] ? h("a", { class: "button round small-button", href: `/problems/${order.problems[to].id}`, "aria-label": label, title: label, "data-key": name }, icon(name, 16))
    : h("span", { class: "button round small-button", "aria-disabled": "true" }, icon(name, 16)));
  const title = h("h1", { class: "untrusted" }, clean(problem.title));
  const card = progress(problem);
  const common = { title: clean(problem.title), page: "problem", refresh: 60e3, data: [problem, reports, at] };

  if (ctx.phone) {
    return { ...common, nodes: [
      h("nav", { class: "crumbs", "aria-label": "Breadcrumb" }, h("a", { class: "button round", href: "/", "aria-label": "Back to the problems" }, icon("arrow-left", 17)), h("span", { class: "grow" }), ctx.badge(), dots),
      h("div", { class: "problem-head" }, h("div", { class: "phone-game" }, tile(problem.game, 44), h("div", { class: "two" }, h("span", { class: "strong untrusted" }, gameName(problem.game)), h("span", { class: "small" }, kind))), title,
        problem.status !== "investigating" && problem.status !== "new" && h("div", { class: "tags" }, h("span", { class: "chip" }, h("span", { class: `dot tone-${tone}` }), problem.fixed_in ? `Fixed in ${fixedIn(problem, ctx.builds)}` : STATUS[problem.status][0]))),
      h("dl", { class: "numbers" }, number(count(problem.reports), "reports"), number(count(problem.reports_today), "today"), number(count(problem.builds.count), problem.builds.count === 1 ? "build" : "builds"), number(ago(problem.last_seen).replace(/ ago$/, ""), "since last")),
      h("div", { class: "stack phone-stack" }, card, failureSection(problem), builds(problem), screenshot(problem), whereItHappens(ctx, problem), reportList(ctx, problem, reports), !(card && problem.issue) && issueCard(ctx, problem)),
      h("div", { class: "bottom-bar" },
        problem.status === "fixed" ? button("Mark as new", { kind: "primary large stretch", icon: "arrow-counter-clockwise", on: { click: quickly(() => setStatus(ctx, problem, "new")) } })
          : button("Mark fixed in build", { kind: "primary large stretch", icon: "check-circle", on: { click: () => markFixed(ctx, problem) } }),
        iconButton("github-logo", "GitHub issue", { on: { click: () => issueDialog(ctx, problem) } }, "large")),
    ] };
  }

  const version = problem.game_versions.length === 1 ? ` ${clean(problem.game_versions[0].name)}` : "";
  return { ...common, nodes: [
    h("nav", { class: "crumbs", "aria-label": "Breadcrumb" }, h("a", { href: "/" }, icon("arrow-left", 16), "Problems"), h("span", { class: "grow" }),
      at >= 0 && [h("span", { class: "quiet" }, `${at + 1} of ${order.total}`), step(at - 1, "caret-left", "Previous problem"), step(at + 1, "caret-right", "Next problem")]),
    h("div", { class: "problem-head" }, tile(problem.game, 104), h("div", { class: "grow" },
      h("div", { class: "meta" }, kind, h("span", { class: "soft untrusted" }, gameName(problem.game) + version), problem.game && h("span", { class: "mono quiet" }, clean(problem.game.program_id))),
      title,
      h("div", { class: "tags" },
        select("Status", Object.entries(STATUS).map(([key, [label]]) => [key, key === "fixed" && problem.fixed_in ? `Fixed in ${fixedIn(problem, ctx.builds)}` : label]), problem.status, async (value) => {
          await quickly(() => setStatus(ctx, problem, value))();
          const field = document.querySelector("[data-key=status]");
          if (field && value === "fixed") field.value = problem.status;
        }, { kind: "status", before: h("span", { class: `dot tone-${tone}` }), "data-key": "status" }),
        start && h("span", { class: "chip started", title: buildDetail(problem.started_in.build) }, icon("arrow-up", 14), `Started in ${inText(start)}`),
        problem.status === "new" && problem.reopened_in && h("span", { class: "chip started" }, `Came back in ${inText(buildName(ctx.builds.find((b) => b.tag === problem.reopened_in) ?? { tag: problem.reopened_in }))}`)))),
    h("div", { class: "action-bar" },
      button("Send to Capy", { kind: "primary", icon: "sparkle", on: { click: quickly(() => capyDialog(ctx, problem)) } }),
      button(problem.issue ? issueName(problem.issue) : "Open an issue", { icon: "github-logo", on: { click: () => issueDialog(ctx, problem) } }),
      button("Mark fixed in build", { icon: "check-circle", trail: "caret-down", on: { click: () => markFixed(ctx, problem) } }),
      problem.newest_zip && buttonLink("Download ZIP", problem.newest_zip, { icon: "download-simple", download: true, title: `The newest ZIP, from ${withZip.id}` }),
      dots, h("span", { class: "grow" }), h("span", { class: "quiet" }, "The brief for Capy has the failure, the builds and the newest report summaries")),
    h("dl", { class: "numbers" }, number(count(problem.reports), problem.reports === 1 ? "report" : "reports"), number(count(problem.reports_today), "of them today"),
      number(count(problem.builds.count), problem.builds.count === 1 ? "build affected" : "builds affected"), number(dayTime(problem.first_seen), "first seen"), number(time(problem.last_seen), "last seen")),
    h("div", { class: "columns" }, h("div", { class: "stack" }, builds(problem), failureSection(problem), reportList(ctx, problem, reports)),
      h("div", { class: "stack" }, card, screenshot(problem), whereItHappens(ctx, problem), issueCard(ctx, problem))),
  ] };
}
