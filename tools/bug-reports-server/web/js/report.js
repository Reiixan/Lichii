import { deleteReport, detachReport, moveReport, newProblem, quickly, setPinned } from "./actions.js";
import { filePath, get, readText, zipPath } from "./api.js";
import { clean, h, icon } from "./dom.js";
import { bytes, count, dayTime, plural } from "./format.js";
import { logViewer } from "./log.js";
import { button, buttonLink, copy, happened, iconButton, meter, openMenu, tile, time } from "./parts.js";
import { uploadState } from "./reports.js";
import { buildDetail, buildName, findBuild, gameName, gpuName, quote } from "./words.js";

const MANIFEST = "frame/manifest.jsonl";
const MANIFEST_LIMIT = 4 << 20;
const THUMBS = 60;
const MATCHED = {
  log: "Matched by the failure in this session's log",
  previous_log: "Matched by the failure in the previous session's log",
  person: "Put there by hand",
};
const STATE = { loading: "It was still loading", stuck: "It was frozen", menu: "No game was running", paused: "It was paused" };

// bundle.json comes from the player's PC, so any value can be missing or of the wrong type.
const number = (value) => (typeof value === "number" && Number.isFinite(value) && value >= 0 ? value : null);
const text = (value) => (typeof value === "string" ? clean(value) : "");
const object = (value) => (value && typeof value === "object" && !Array.isArray(value) ? value : {});
const array = (value) => (Array.isArray(value) ? value : []);

function modsText(mods) {
  const on = array(mods).map(object).filter((m) => m.enabled === true);
  const of = (type) => on.filter((m) => m.type === type);
  if (!Array.isArray(mods)) return "";
  return [of("update").length && "update installed", of("dlc").length && `${of("dlc").length} DLC`, of("mod").length ? `${plural(of("mod").length, "mod")} on` : "no mods"].filter(Boolean).join(", ");
}

const row = (name, value, ...below) => value && h("div", {}, h("dt", {}, name), h("dd", {}, h("span", { class: "untrusted" }, value), below.filter(Boolean).map((line) => h("span", { class: "small soft untrusted" }, line))));

function summary(ctx, report) {
  const bundle = object(report.summary.bundle);
  const system = object(bundle.system);
  const pace = object(bundle.frame_times);
  const build = findBuild(ctx.builds, report.build);
  const threads = number(system.threads);
  const memory = number(system.ram_mib);
  const mods = array(report.summary.mods).map(object).filter((m) => m.type === "mod" && m.enabled === true).map((m) => text(m.name)).filter(Boolean);
  const problem = report.problem;
  return h("section", { class: "grow" }, h("h2", { class: "summary-title" }, "Summary"), h("dl", { class: "summary" },
    row("Problem", problem ? h("a", { class: "underline", href: `/problems/${problem.id}` }, clean(problem.title)) : "Not in a problem yet",
      problem ? MATCHED[report.matched_by] ?? clean(problem.reason) : h("button", { type: "button", class: "link", on: { click: () => newProblem(ctx, report) } }, "Make this a problem")),
    row("Build", buildName(build), buildName(build) !== clean(build.tag) && clean(build.tag)),
    row("Game", report.game ? [clean(report.game.version), modsText(report.summary.mods), STATE[report.game_state]?.toLowerCase()].filter(Boolean).join(", ") || gameName(report.game) : "No game was running", report.game && clean(report.game.program_id), mods.length > 0 && `Mods: ${mods.slice(0, 5).join(", ")}${mods.length > 5 ? ` and ${mods.length - 5} more` : ""}`),
    row("Graphics card", gpuName(report.gpu?.name) || "Unknown", [report.gpu?.driver && `Driver ${clean(report.gpu.driver)}`, report.gpu?.api && `Vulkan ${clean(report.gpu.api)}`].filter(Boolean).join(", ")),
    row("System", [clean(report.platform.os_version || report.platform.os), text(system.cpu)].filter(Boolean).join(", "), [threads && `${threads} threads`, memory && `${Math.round(memory / 1024)} GiB RAM`].filter(Boolean).join(", ")),
    number(pace.frames) > 0 && number(pace.fps) !== null && row(`Last ${number(pace.seconds) ?? 10} seconds`, `${number(pace.fps).toFixed(1)} fps${number(pace.stutters) === null ? "" : `, ${plural(pace.stutters, "stutter")}`}`,
      number(pace.p99_ms) !== null && `Slowest 1% of frames take ${pace.p99_ms.toFixed(1)} ms`)));
}

function screenshotOf(report) {
  if (report.has_screenshot && report.zip.stored) {
    return h("a", { href: filePath(report.id, "screenshot.png"), target: "_blank", rel: "noopener noreferrer", "aria-label": "Open the screenshot at full size" },
      h("img", { class: "shot", src: filePath(report.id, "screenshot.png"), alt: "Screenshot the player sent" }));
  }
  return h("div", { class: "empty-shot tall" }, icon("image", 28, "secondary"), h("p", { class: "strong" }, report.zip.stored ? "No screenshot in this ZIP" : "The screenshot went with the ZIP"));
}

const plainName = (name) => typeof name === "string" && /^[A-Za-z0-9_.-]{1,200}\.(jpg|png)$/.test(name) && !name.includes("..");

/** Picks the images worth showing from the capture's index: what passes drew, and what reached the screen. */
export function captures(manifest) {
  const images = [];
  for (const line of manifest.split("\n")) {
    let entry;
    try { entry = object(JSON.parse(line)); } catch { continue; }
    const file = entry.preview ?? entry.png;
    if ((entry.kind !== "pass" && entry.kind !== "present") || entry.skipped || !plainName(file)) continue;
    const format = text(entry.format);
    const depth = /^D(16|24|32)|DEPTH/i.test(format);
    const size = number(entry.width) && number(entry.height) ? `, ${entry.width}×${entry.height}` : "";
    images.push(entry.kind === "present" ? { file, name: "On screen", detail: `Present source${size}` }
      : { file, name: depth ? "Depth" : `Colour ${number(entry.slot) ?? ""}`.trim(), detail: `Pass ${number(entry.pass) ?? "?"}${size}` });
  }
  return { images: images.slice(-THUMBS), total: images.length };
}

function frameCapture(report) {
  const frame = object(object(report.summary.bundle).frame);
  const dropped = array(object(report.summary.bundle).dropped).map(object);
  const head = [number(frame.frame) !== null && `Frame ${frame.frame}`, number(frame.passes) !== null && plural(frame.passes, "pass", "passes"), number(frame.draws) !== null && plural(frame.draws, "draw"), number(frame.dispatches) !== null && plural(frame.dispatches, "dispatch", "dispatches")].filter(Boolean).join(", ");
  const strip = h("ul", { class: "thumbs", "aria-label": "Captured images" });
  const large = h("div", { class: "capture-large", hidden: true });
  const note = h("p", { class: "quiet", role: "status" });
  const section = (link, ...body) => h("section", { class: "captures" }, h("div", { class: "section-head" }, h("h2", {}, "Frame capture"), h("span", { class: "soft wide" }, head), h("span", { class: "grow" }), link), body);
  if (frame.captured !== true) return section(null, h("div", { class: "missing" }, icon("info", 22, "secondary"), h("p", { class: "body untrusted" }, "No frame was captured. ", text(frame.error))));
  if (!report.zip.stored) return section(null, h("div", { class: "missing" }, icon("info", 22, "secondary"), h("p", { class: "body" }, "The images went with the ZIP.")));

  function show(image, thumb) {
    const on = thumb.getAttribute("aria-pressed") === "true";
    for (const other of strip.querySelectorAll(".thumb")) other.setAttribute("aria-pressed", "false");
    thumb.setAttribute("aria-pressed", String(!on));
    large.hidden = on;
    large.replaceChildren(...(on ? [] : [h("img", { src: filePath(report.id, `frame/${image.file}`), alt: `${image.name}, ${image.detail}` })]));
  }
  note.textContent = "Reading the capture";
  readText(filePath(report.id, MANIFEST), MANIFEST_LIMIT).then((manifest) => {
    const { images, total } = captures(manifest);
    strip.replaceChildren(...images.map((image) => {
      const thumb = h("button", { type: "button", class: "thumb", "aria-pressed": "false", on: { click: () => show(image, thumb) } },
        h("span", { class: "frame" }, h("img", { loading: "lazy", src: filePath(report.id, `frame/${image.file}`), alt: "" })), h("span", { class: "two" }, h("span", { class: "small strong" }, image.name), h("span", { class: "small soft clip" }, image.detail)));
      return h("li", {}, thumb);
    }));
    strip.scrollLeft = strip.scrollWidth;
    note.textContent = !total ? "The capture has no pictures of what the passes drew." : total > images.length ? `The last ${images.length} of ${count(total)} images are shown.` : "";
  }).catch((error) => { note.textContent = error.status === 404 ? "The capture's index is missing from the ZIP." : error.message; });
  return section(h("a", { class: "link", href: filePath(report.id, MANIFEST), target: "_blank", rel: "noopener noreferrer" }, "Open the full frame index", icon("arrow-square-out", 14)),
    strip, large, note, dropped.filter((d) => number(d.files) !== null && number(d.bytes) !== null).slice(0, 5).map((d) =>
      h("p", { class: "dropped quiet" }, icon("info", 15), h("span", { class: "untrusted" }, `${count(d.files)} ${text(d.what) || "files"} (${bytes(d.bytes)}) were left out${d.reason === "size limit" ? " to keep the ZIP under its size limit" : ""}.`))));
}

function settings(report) {
  const list = array(report.summary.settings);
  return h("section", { class: "section" }, h("div", { class: "section-head" }, h("h2", {}, "Changed settings"), h("span", { class: "grow" }), list.length > 0 && h("span", { class: "quiet" }, `${count(list.length)} changed`)),
    list.length ? h("ul", { class: "settings" }, list.map((s) => h("li", {},
      h("div", { class: "two grow" }, h("span", { class: "mono untrusted" }, clean(s.name)), h("span", { class: "quiet" }, s.global !== null ? "This game only" : "All games")),
      h("div", { class: "two value" }, h("span", { class: "strong untrusted" }, clean(s.value) || "empty"), h("span", { class: "small soft untrusted" }, s.default !== null ? `Default ${clean(s.default) || "empty"}` : `All games ${clean(s.global) || "empty"}`)))))
      : h("p", { class: "body" }, "This ZIP marks no setting as changed. Older builds only mark the ones set for this game."));
}

/** While the ZIP isn't here or can't be read, the page shows what came with the first message. */
function waiting(ctx, report) {
  const { zip } = report;
  const top = [h("div", { class: "kind" }, happened("player"), h("span", { class: "grow" }), h("span", { class: "mono small soft" }, report.id)),
    h("div", { class: "kind waiting-game" }, tile(report.game, 48), h("div", { class: "two" }, h("span", { class: "strong untrusted" }, [gameName(report.game), clean(report.game?.version)].filter(Boolean).join(" ")),
      h("span", { class: "small soft untrusted" }, [buildName(findBuild(ctx.builds, report.build)), gpuName(report.gpu?.name)].filter(Boolean).join(", "))))];
  if (report.upload) {
    const { share, amount, label } = uploadState(report);
    const stopped = report.upload.stopped;
    return h("section", { class: "notice waiting", "aria-label": label }, top,
      h("div", { class: "upload" }, h("div", { class: "line" }, h("span", { class: `strong ${stopped ? "tone-warning" : ""}` }, label), h("span", { class: "small soft" }, amount)), meter(share, { stopped, label }),
        h("p", { class: "body" }, stopped ? ["The last part came ", time(report.upload.last_part_at), ". The player may have closed Lichii. It can still continue until ", dayTime(report.expires_at), "."]
          : "The details came first. The screenshot, log and frame appear here when the ZIP is in.")),
      stopped ? h("p", { class: "body push" }, "The build and graphics card are already here, so this report counts.")
        : h("div", { class: "push skeleton", "aria-hidden": "true" }, h("span", { class: "placeholder block" }), h("span", {}, [210, 170, 120].map((width) => h("span", { class: "placeholder", style: { width: `${width}px` } })))));
  }
  const [title, body] = report.state === "rejected" ? ["The ZIP can't be used", `The server refused it: ${clean(zip.reject_reason) || "no reason given"}. You can still download it, but unpack it with care.`]
    : zip.reading === "failed" ? ["The ZIP couldn't be read", "The server tried several times. You can still download it."]
      : ["The ZIP is in", "The server is reading it. The screenshot, log and frame appear here in a moment."];
  return h("section", { class: "notice waiting", "aria-label": title }, top, h("div", { class: "upload" }, h("p", { class: "strong" }, title), h("p", { class: "body untrusted" }, body)));
}

export async function reportPage(ctx, id) {
  const report = await get(`/reports/${encodeURIComponent(id)}`);
  const ready = report.zip.reading === "done" && report.state === "received";
  const written = clean(report.description).trim();
  const long = written.length > 120 || written.includes("\n");
  const title = !written ? `Report ${report.id}` : long ? `“${written.replace(/\s+/g, " ").slice(0, 110).trim()}…”` : quote(written);
  const download = report.zip.stored && !report.upload && buttonLink(`Download ZIP, ${bytes(report.zip.bytes)}`, zipPath(report.id), { kind: "primary", icon: "download-simple", download: true });
  const pin = iconButton("push-pin", report.pinned ? "Unpin" : "Pin, so the ZIP is never deleted to make room", { "aria-pressed": String(report.pinned), "data-key": "pin", on: { click: quickly(() => setPinned(ctx, report, !report.pinned)) } }, report.pinned ? "on" : "");
  const menu = iconButton("dots-three", "More actions", { "aria-haspopup": "menu", "aria-expanded": "false", "data-key": "menu", on: { click: (event) => openMenu(event.currentTarget, [
    ["Move to a problem", "arrows-in", quickly(() => moveReport(ctx, report))],
    ["Make this a problem", "arrows-out", () => newProblem(ctx, report)],
    report.problem && ["Take out of its problem", "x", quickly(() => detachReport(ctx, report))]]) } });
  const back = report.problem ? [`/problems/${report.problem.id}`, clean(report.problem.title)] : ["/reports", "All reports"];
  return {
    title: report.id,
    page: "report",
    refresh: report.upload || report.zip.reading === "pending" ? 5e3 : 0,
    data: report,
    nodes: [
      h("nav", { class: "crumbs", "aria-label": "Breadcrumb" }, h("a", { href: back[0], class: "untrusted" }, icon("arrow-left", 16), h("span", { class: "clip" }, back[1])), h("span", { class: "slash", "aria-hidden": "true" }, "/"), h("span", { class: "strong" }, report.id)),
      h("div", { class: "report-head" }, h("div", { class: "grow" },
        h("div", { class: "meta" }, happened("player"), h("span", { class: "soft untrusted" }, gameName(report.game)), h("span", { class: "soft" }, dayTime(report.upload_started_at)), h("span", { class: "soft" }, "Sent with Ctrl+F12"),
          h("span", { class: "quiet" }, `${report.upload ? "Expires" : "Kept until"} ${dayTime(report.expires_at)}`)),
        h("h1", { class: "untrusted" }, title)),
      h("div", { class: "actions" }, download, button("Copy ID", { icon: "copy", on: { click: () => copy(report.id, "Copied the report ID") } }), pin, menu,
        iconButton("trash", "Delete this report", { on: { click: () => deleteReport(ctx, report) } }))),
      long && h("section", { class: "written card" }, h("h2", { class: "sr" }, "What the player wrote"), h("p", { class: "body untrusted lines" }, written)),
      !ready ? h("div", { class: "overview" }, waiting(ctx, report), summary(ctx, report)) : [
        h("div", { class: "overview" }, screenshotOf(report), summary(ctx, report)),
        frameCapture(report),
        h("div", { class: "lower" }, logViewer(report), settings(report)),
      ],
    ],
  };
}
