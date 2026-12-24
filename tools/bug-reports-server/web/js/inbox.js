import { capyDialog, problemMenu, quickly } from "./actions.js";
import { get, query, zoned } from "./api.js";
import { clean, h, icon } from "./dom.js";
import { ago, bytes, count, day, plural } from "./format.js";
import { bars, button, buttonLink, happened, iconButton, openDialog, select, tile, time } from "./parts.js";
import { barLabel, buildDetail, buildName, buildNote, buildRange, gameName, HAPPENED_KIND, inText, sinceDay, statusOf, VENDORS } from "./words.js";

const STATES = [["open", "Open"], ["fixed", "Fixed"], ["ignored", "Ignored"]];
const PAGE = 50;
const LOOSE = 100;
const EXPLAIN = "The problem with the most reports in 7 days that nobody has picked up. Ties go to today's reports, then the latest one.";

function chart(problem) {
  const now = Date.now();
  const shown = problem.three_hour_bars.filter((bar) => new Date(bar.from) <= now);
  const top = Math.max(7, ...shown.map((b) => b.reports));
  const start = problem.started_in?.build;
  const from = new Date(shown[0].from).getTime();
  const at = start?.date_from === "release" ? (new Date(start.date) - from) / (shown.length * 3 * 36e5) : -1;
  const days = Map.groupBy(shown, (bar) => day(bar.from));
  return h("figure", { class: "trend" },
    h("header", {},
      h("div", { class: "two" }, h("span", { class: "display total" }, count(problem.reports)), h("span", { class: "soft" }, `reports, ${count(problem.reports_today)} of them today`)),
      h("span", { class: "quiet" }, h("span", {}, "Last one ", time(problem.last_seen)), h("span", {}, "Each bar is 3 hours"))),
    h("div", { class: "chart", role: "img", "aria-label": `Reports since ${day(shown[0].from)}: ${[...days].map(([name, list]) => `${name} ${list.reduce((a, b) => a + b.reports, 0)}`).join(", ")}` },
      h("div", { class: "bars" }, shown.map((b) => h("span", { class: b.reports ? "" : "none", title: `${day(b.from)}, from ${new Date(b.from).getHours()}:00: ${b.reports}`,
        style: { height: `${b.reports ? Math.max(4, Math.round((b.reports / top) * 86)) : 3}px` } }))),
      at >= 0 && at <= 1 && h("span", { class: `marker ${at > 0.6 ? "left" : ""}`, style: { left: `${at * 100}%` } }, `${buildName(start)} goes out`)),
    h("div", { class: "axis quiet", "aria-hidden": "true" }, [...days].map(([name, list]) => h("span", { style: { flex: `${list.length} 1 0` } }, name))));
}

function fixNext(ctx, { problem, reasons }) {
  const tag = h("abbr", { class: "chip accent", title: EXPLAIN }, "Fix next");
  const menu = (event) => problemMenu(ctx, problem, event.currentTarget);
  const title = problem.game ? gameName(problem.game) : clean(problem.title);
  const started = problem.started_in && `Started in ${inText(buildName(problem.started_in.build))}`;
  const open = `/problems/${problem.id}`;
  if (ctx.phone) {
    const last = problem.days.slice(-8);
    return h("section", { class: "fix-next", "aria-labelledby": "fix-next" },
      h("div", { class: "lead" }, tag, happened(HAPPENED_KIND[problem.happened])),
      h("h1", { id: "fix-next", class: "untrusted" }, title),
      problem.game && h("p", { class: "problem-title untrusted" }, clean(problem.title)),
      h("div", { class: "phone-trend" },
        h("div", { class: "two grow" }, h("span", { class: "n" }, `${plural(problem.reports, "report")}, ${count(problem.reports_today)} today`),
          started ? h("span", { class: "tone-accent-light" }, started) : h("span", { class: "soft" }, "Last one ", time(problem.last_seen))),
        bars(last, { height: 44, width: 10, gap: 4, label: barLabel(last) })),
      h("p", { class: "sr" }, reasons.join(" ")),
      h("div", { class: "actions" }, buttonLink("Open problem", open, { kind: "primary large stretch" }),
        iconButton("sparkle", "Send to Capy", { on: { click: quickly(() => capyDialog(ctx, problem)) } }, "large")));
  }
  return h("section", { class: "fix-next", "aria-labelledby": "fix-next" },
    h("div", { class: "grow" },
      h("div", { class: "lead" }, tag, happened(HAPPENED_KIND[problem.happened]), started && h("span", { class: "soft", title: buildDetail(problem.started_in.build) }, started)),
      h("h1", { id: "fix-next", class: "untrusted" }, title),
      problem.game && h("p", { class: "problem-title untrusted" }, clean(problem.title)),
      h("p", { class: "reason" }, clean(reasons.join(" "))),
      h("div", { class: "actions" }, buttonLink("Open problem", open, { kind: "primary" }),
        button("Send to Capy", { icon: "sparkle", on: { click: quickly(() => capyDialog(ctx, problem)) } }),
        iconButton("dots-three", "More actions", { "aria-haspopup": "menu", "aria-expanded": "false", on: { click: menu } }))),
    ctx.overview.quiet ? quietNotice(ctx) : chart(problem));
}

const notice = (warn, art, title, body, ...actions) =>
  h("section", { class: `notice ${warn ? "warn" : ""}` }, art, h("div", { class: "push" }, h("h2", {}, title), h("p", { class: "body" }, body)), h("div", { class: "actions" }, actions));

function quietNotice(ctx) {
  const { overview, server } = ctx;
  return notice(true, icon("warning-circle", 38, "warning"), `No reports since ${sinceDay(overview.last_report_at)}`,
    `On a normal day about ${count(Math.round(overview.reports_per_day))} come in, so something may be keeping them out. Lichii keeps unsent reports on the player's PC and tries again for 7 days.`,
    button("Check the server", { on: { click: () => serverDialog(server) } }));
}

function serverDialog(server) {
  const { storage, uploads, today } = server;
  const row = (name, value) => h("div", {}, h("dt", {}, name), h("dd", {}, value));
  openDialog("The server", (close) => [
    h("p", { class: "body" }, "This page reached the server, so the dashboard side works. Uploads use a different address. If players can't reach that one, nothing shows up here."),
    h("dl", { class: "summary" },
      row("Uploads", server.paused ? "Paused in the server's settings" : "Accepted"),
      row("Stored", `${bytes(storage.used)} of ${bytes(storage.limit)}`),
      row("Free on the disk", `${bytes(storage.disk_free)}, ${bytes(storage.disk_reserve)} kept free`),
      row("Left for today", `${bytes(today.left)} of ${bytes(today.limit)}`),
      row("Unfinished uploads", `${uploads.unfinished} of ${uploads.limit}`),
      row("ZIPs waiting to be read", count(server.waiting_to_read))),
    h("div", { class: "actions" }, button("Close", { on: { click: close } })),
  ]);
}

function nothingOpen({ overview }) {
  const { fixed, ignored } = overview.counts;
  const art = h("img", { src: "/lichii.png", alt: "" });
  if (!overview.last_report_at) return notice(false, art, "No reports yet", "Reports show up here a moment after a player sends one with Ctrl+F12.");
  const known = ignored ? `All ${plural(fixed + ignored, "known problem")} are fixed or ignored.` : fixed ? `All ${plural(fixed, "known problem")} are marked fixed.` : "No report has been grouped into a problem yet.";
  return notice(false, art, "Nothing to fix right now",
    `${known} The last report came in ${ago(overview.last_report_at)}${overview.quiet ? "." : ", so the server is receiving."}`,
    fixed ? buttonLink("See fixed problems", "/?status=fixed") : buttonLink("See all reports", "/reports"));
}

export function problemRow(ctx, p) {
  const [label, tone] = statusOf(p, ctx.builds, ctx.phone);
  const link = h("a", { class: "row-link title untrusted", href: `/problems/${p.id}`, "data-key": `problem-${p.id}` }, clean(p.title));
  const state = h("span", { class: "state" }, h("span", { class: `dot tone-${tone}` }), h("span", { class: "clip", title: label }, label));
  const what = happened(HAPPENED_KIND[p.happened]);
  const days = ctx.phone ? p.days.slice(-8) : p.days;
  const trend = bars(days, { height: ctx.phone ? 22 : 32, width: 5, gap: 3, top: Math.max(6, ...p.days), done: p.status === "fixed", label: barLabel(days) });
  if (ctx.phone) {
    return h("li", { class: "problem-row" }, h("div", { class: "name" }, tile(p.game, 44),
      h("div", { class: "phone-lines" }, link, h("span", { class: "sr" }, gameName(p.game)), what, h("span", { class: "small soft" }, `${plural(p.reports, "report")}, ${count(p.reports_today)} today`))),
    h("div", { class: "side" }, state, trend));
  }
  const started = p.started_in;
  return h("li", { class: "problem-row" },
    h("div", { class: "name" }, tile(p.game, 48), h("div", { class: "two" }, h("span", { class: "clip title", title: clean(p.title) }, link), h("span", { class: "small soft untrusted clip" }, gameName(p.game)))),
    what,
    h("div", { class: "two" }, h("span", { class: "n" }, count(p.reports), h("span", { class: "sr" }, " reports")), h("span", { class: "small soft" }, `${count(p.reports_today)} today`)),
    h("div", { class: "two builds" }, h("span", { class: "clip", title: [p.builds.first, p.builds.last].map(buildDetail).filter(Boolean).join(" to ") }, buildRange(p.builds)),
      started ? h("span", { class: "small tone-accent-light" }, icon("arrow-up", 13), h("span", { class: "clip" }, `Started in ${inText(buildName(started.build))}`))
        : h("span", { class: "small soft clip" }, buildNote(p))),
    h("div", { class: "two seen" }, time(p.last_seen), h("span", { class: "small soft" }, `First ${day(p.first_seen)}`)),
    h("div", { class: "days" }, trend), state);
}

export async function inbox(ctx) {
  const values = Object.fromEntries(ctx.query);
  const search = values.q ?? "";
  const status = STATES.some(([key]) => key === values.status) ? values.status : search ? "" : "open";
  const offset = Number(values.offset) || 0;
  const [overview, list, { games }, server, loose] = await Promise.all([
    get(zoned("/overview")),
    get(zoned("/problems", { status, q: search, program_id: values.program_id, gpu_vendor: values.gpu_vendor, sort: values.sort, limit: PAGE, offset })),
    get("/games"), get("/server"), get(query("/reports", { problem: "none", limit: LOOSE })),
  ]);
  Object.assign(ctx, { overview, server });
  const filtered = search || values.program_id || values.gpu_vendor;
  const to = (change) => query("/", { ...values, offset: "", ...change });
  const set = (name) => (value) => ctx.filter({ [name]: value });
  const nothing = !overview.counts.open && !filtered && status === "open";
  const alone = loose.reports.length;
  const game = games.find((g) => g.program_id === values.program_id);

  const head = h("div", { class: "list-head" },
    h("h2", { class: search ? "untrusted" : "" }, search ? `Problems with “${clean(search)}”` : "Problems"),
    h("span", { class: "soft wide" }, search ? plural(list.total, "problem") : `${plural(overview.reports, "report")} in ${overview.days} days, ${plural(overview.causes, "cause")} found`),
    h("span", { class: "grow" }),
    h("nav", { class: "segments states", "aria-label": "Status" }, STATES.map(([key, label]) =>
      h("a", { href: to({ status: key }), "aria-current": key === status ? "page" : undefined, "data-key": `state-${key}` }, label, h("span", { class: "count" }, count(overview.counts[key]))))),
    h("div", { class: "filters" },
      select("Game", [["", "All games"], ...games.filter((g) => g.program_id).map((g) => [g.program_id, gameName(g)])], game?.program_id ?? "", set("program_id"), { "data-key": "game" }),
      select("Graphics card maker", [["", "All GPUs"], ...VENDORS.map((v) => [v, v])], values.gpu_vendor ?? "", set("gpu_vendor"), { "data-key": "gpu" }),
      select("Sort by", [["", "Fix next first"], ["last_seen", "Last seen first"], ["reports", "Most reports first"]], values.sort ?? "", set("sort"), { "data-key": "sort", lead: icon("sort-ascending", 15, "soft lead") })));
  const none = h("p", { class: "empty soft" }, filtered ? "No problem matches. " : `No ${status || "open"} problems. `,
    filtered && h("a", { class: "link", href: query("/reports", { q: search, program_id: values.program_id }) }, "Look through all reports"));

  return {
    title: search ? `“${clean(search)}”` : "Problems",
    refresh: 60e3,
    data: [overview, list, games, loose, server.paused],
    nodes: [
      search ? h("h1", { class: "sr" }, "Search") : nothing ? h("div", { class: "notices" }, h("h1", { class: "sr" }, "Problems"), nothingOpen(ctx), overview.quiet && quietNotice(ctx))
        : overview.fix_next ? fixNext(ctx, overview.fix_next)
          : h("div", { class: overview.quiet ? "notices" : "" }, h("h1", { class: "sr" }, "Problems"), overview.quiet && quietNotice(ctx)),
      !nothing && [head,
        h("div", { class: "grid-head quiet", "aria-hidden": "true" }, ["Problem", "What happened", "Reports", "Builds", "Last seen", "Last 14 days", "Status"].map((name) => h("span", {}, name))),
        h("ul", { class: "rows", "aria-label": "Problems" }, list.problems.map((p) => problemRow(ctx, p))),
        !list.problems.length && none,
        pager(offset, PAGE, list.next_offset, (at) => to({ offset: at || "" }))],
      h("footer", { class: "foot quiet" },
        h("span", { class: `dot tone-${server.paused || overview.quiet ? "warning" : "success"}` }),
        h("span", {}, server.paused ? "Uploads are paused in the server's settings." : overview.last_report_at ? [overview.quiet ? "Last report " : "Receiving reports. Last one ", time(overview.last_report_at), "."] : "Ready for the first report."),
        alone > 0 && h("a", { class: "link", href: "/reports?problem=none" }, `${alone}${loose.next_offset ? "+" : ""} ${alone === 1 ? "report isn't" : "reports aren't"} in a problem`),
        h("span", { class: "grow" }), h("span", {}, `Storage: ${bytes(server.storage.used)} of ${Math.round(server.storage.limit / 1024 ** 3)} GiB used`)),
    ],
  };
}

export function pager(offset, size, next, link) {
  if (!offset && next === null) return null;
  return h("nav", { class: "pager", "aria-label": "Pages of this list" },
    offset > 0 && buttonLink("Newer", link(Math.max(0, offset - size)), { icon: "caret-left" }),
    h("span", { class: "quiet" }, next === null ? `From ${count(offset + 1)}` : `${count(offset + 1)} to ${count(next)}`),
    next !== null && buttonLink("Older", link(next), { icon: "caret-right" }));
}
