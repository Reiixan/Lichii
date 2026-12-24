import { get, query } from "./api.js";
import { clean, h, icon } from "./dom.js";
import { bytes, count } from "./format.js";
import { pager } from "./inbox.js";
import { meter, select, tile, time } from "./parts.js";
import { buildDetail, buildName, findBuild, gameName, gpuName, quote, VENDORS } from "./words.js";

const PAGE = 50;
const REPORT_ID = /^LR-[0-9A-Z]{4}-[0-9A-Z]{4}$/;

export function uploadState(report) {
  const { upload, zip } = report;
  const share = zip.bytes ? Math.min(1, upload.received_bytes / zip.bytes) : 0;
  const amount = zip.bytes < 1024 ** 2 ? `${bytes(upload.received_bytes)} of ${bytes(zip.bytes)}`
    : `${(upload.received_bytes / 1024 ** 2).toFixed(1)} of ${(zip.bytes / 1024 ** 2).toFixed(1)} MiB`;
  const label = upload.stopped ? "Upload stopped" : "ZIP still uploading";
  return { share, amount, label };
}

/** What came with a report, in one line. */
function kind(report) {
  if (report.upload) {
    const { share, amount, label } = uploadState(report);
    return h("div", { class: "uploading" },
      h("div", { class: "line" }, h("span", { class: `strong ${report.upload.stopped ? "tone-warning" : ""}` }, label), h("span", { class: "small soft" }, amount)),
      meter(share, { stopped: report.upload.stopped, label }));
  }
  const pin = report.pinned && icon("push-pin", 14, "secondary");
  if (report.description) return h("div", { class: "kind" }, icon("chat-circle", 16, "purple"), h("span", { class: "clip untrusted" }, quote(report.description)), pin);
  const zip = report.state === "rejected" ? "The ZIP can't be used" : report.zip.stored ? `ZIP, ${bytes(report.zip.bytes)}` : "ZIP deleted, summary kept";
  return h("div", { class: "kind soft" }, h("span", { class: "clip" }, `No description. ${zip}`), pin);
}

export function reportRow(ctx, report, withGame) {
  const build = findBuild(ctx.builds, report.build);
  return h("li", { class: `report-row ${withGame ? "with-game" : ""}` },
    h("a", { class: "row-link mono", href: `/reports/${report.id}`, "data-key": report.id }, report.id),
    withGame && h("span", { class: "game" }, tile(report.game, 32), h("span", { class: "clip untrusted" }, gameName(report.game))),
    h("span", { class: "soft" }, time(report.upload_started_at)),
    h("span", { class: "clip", title: buildDetail(build) }, buildName(build)),
    h("span", { class: "gpu clip untrusted" }, gpuName(report.gpu?.name) || "Unknown card"),
    kind(report), icon("caret-right", 14, "secondary"));
}

export async function reports(ctx) {
  const values = Object.fromEntries(ctx.query);
  const search = values.q ?? "";
  if (REPORT_ID.test(search.trim().toUpperCase())) {
    const found = await get(`/reports/${search.trim().toUpperCase()}`).catch(() => null);
    if (found) return { redirect: `/reports/${found.id}` };
  }
  const offset = Number(values.offset) || 0;
  const [list, { games }, problem] = await Promise.all([
    get(query("/reports", { ...values, limit: PAGE, offset })), get("/games"),
    /^\d+$/.test(values.problem ?? "") ? get(`/problems/${values.problem}`).catch(() => null) : null,
  ]);
  const to = (change) => query("/reports", { ...values, offset: "", ...change });
  const set = (name) => (value) => ctx.filter({ [name]: value });
  const filtered = Object.entries(values).some(([name, value]) => name !== "offset" && value);
  const shown = values.state === "uploading" ? "uploading" : values.pinned === "yes" ? "pinned" : values.problem === "none" ? "none" : "";
  const views = [["", "All", {}], ["none", "Not in a problem", { problem: "none" }], ["uploading", "Uploading", { state: "uploading" }], ["pinned", "Pinned", { pinned: "yes" }]];
  const title = search ? `Reports with “${clean(search)}”` : problem ? `Reports for “${clean(problem.title)}”` : "All reports";
  return {
    title: search ? `“${clean(search)}”` : "All reports",
    refresh: 30e3,
    data: [list, games, problem?.title],
    nodes: [
      h("div", { class: "list-head reports-head" },
        h("h1", { class: "untrusted" }, title),
        problem && h("a", { class: "link", href: `/problems/${problem.id}` }, "Open the problem"),
        h("span", { class: "grow" }),
        h("nav", { class: "segments states", "aria-label": "Show" }, views.map(([key, label, change]) =>
          h("a", { href: to({ problem: "", state: "", pinned: "", ...change }), "aria-current": key === shown && !problem ? "page" : undefined, "data-key": `view-${key}` }, label))),
        h("div", { class: "filters" },
          select("Game", [["", "All games"], ...games.filter((g) => g.program_id).map((g) => [g.program_id, gameName(g)])], values.program_id ?? "", set("program_id"), { "data-key": "game" }),
          select("Graphics card maker", [["", "All GPUs"], ...VENDORS.map((v) => [v, v])], values.gpu_vendor ?? "", set("gpu_vendor"), { "data-key": "gpu" }),
          select("Build", [["", "All builds"], ...ctx.builds.map((b) => [b.tag, buildName(b)])], values.build ?? "", set("build"), { "data-key": "build" }))),
      h("ul", { class: "rows", "aria-label": "Reports" }, list.reports.map((r) => reportRow(ctx, r, true))),
      !list.reports.length && h("p", { class: "empty soft" }, filtered ? "No report matches. " : "No reports yet. They show up here a moment after a player sends one with Ctrl+F12. ",
        filtered && h("a", { class: "link", href: "/reports" }, "Show all reports")),
      pager(offset, PAGE, list.next_offset, (at) => to({ offset: at || "" })),
      h("footer", { class: "foot quiet" }, h("span", {}, `${count(list.reports.length)} on this page. Counts are reports, not players.`)),
    ],
  };
}
