import { ApiError, get, query } from "./api.js";
import { clean, h, icon } from "./dom.js";
import { inbox } from "./inbox.js";
import { button, buttonLink, iconButton, refreshTimes } from "./parts.js";
import { problemPage } from "./problem.js";
import { reportPage } from "./report.js";
import { reports } from "./reports.js";

const main = document.getElementById("main");
const topbar = document.getElementById("topbar");
const phone = matchMedia("(max-width: 760px)");
const ROUTES = [
  [/^\/$/, inbox],
  [/^\/reports\/?$/, reports],
  [/^\/problems\/(\d+)\/?$/, problemPage],
  [/^\/reports\/([^/]+)\/?$/, reportPage],
];

let turn = 0;
let shown = "";
let timer;
let me = "";

const badge = () => me === "local" && h("span", { class: "chip sample", title: "This server uses the local login, which is only for tests" }, "Local test");

function drawTopbar(page) {
  const onReports = location.pathname.startsWith("/reports");
  const search = h("input", { type: "search", name: "q", placeholder: "Game, error or report ID", "aria-label": "Search by game, error or report ID", maxlength: 200, enterkeyhint: "search", value: new URLSearchParams(location.search).get("q") ?? undefined });
  const form = h("form", { class: "search", role: "search", on: { submit: (event) => {
    event.preventDefault();
    const q = search.value.trim();
    const target = onReports || /^LR-/i.test(q) ? "/reports" : "/";
    go(q ? `${target}?${new URLSearchParams({ q })}` : target);
  } } }, icon("magnifying-glass", 16), search);
  const link = (href, label, on) => h("a", { href, "aria-current": on ? "page" : undefined }, label);
  const nav = h("nav", { class: "segments", "aria-label": "Pages" }, link("/", "Problems", !onReports), link("/reports", "All reports", onReports));
  const tools = iconButton("magnifying-glass", "Search and filters", { "aria-expanded": String(document.body.classList.contains("tools")), on: { click: () => {
    const open = document.body.classList.toggle("tools");
    tools.setAttribute("aria-expanded", String(open));
    if (open) search.focus();
  } } }, "tools-button");
  topbar.replaceChildren(
    h("a", { class: "brand", href: "/" }, h("img", { src: "/lichii.png", alt: phone.matches ? "Lichii" : "" }), " ",
      phone.matches ? h("span", { class: "display" }, "Bug reports") : [h("span", { class: "display" }, "Lichii"), " ", h("span", { class: "rule" }), h("span", { class: "product" }, "Bug reports")]),
    ...(phone.matches ? [h("span", { class: "grow" }), badge() || "", tools, form, nav] : [nav, h("span", { class: "grow" }), badge() || "", form,
      me ? h("span", { class: "avatar", role: "img", "aria-label": `Signed in as ${clean(me)}`, title: clean(me) }, [...clean(me)][0].toUpperCase()) : ""]));
  document.body.dataset.page = page;
}

function failed(error) {
  const [title, action] = error.status === 404 ? ["This isn't here", buttonLink("See all problems", "/")]
    : error.status === 401 ? ["Sign in again", button("Reload the page", { kind: "primary", on: { click: () => location.reload() } })]
      : ["This page couldn't load", button("Try again", { kind: "primary", on: { click: () => load() } })];
  const body = error.status === 404 ? "It may have been deleted, or it expired. A problem also goes away with its last report." : error instanceof ApiError ? error.message : "Something went wrong in this page. Reload it, and check the browser's console if it happens again.";
  if (!(error instanceof ApiError)) console.error(error);
  return h("section", { class: "notice warn", role: "alert" }, icon("warning-circle", 38, "warning"), h("div", { class: "push" }, h("h1", {}, title), h("p", { class: "body" }, clean(body))), h("div", { class: "actions" }, action));
}

const busy = () => document.querySelector("dialog[open], .menu") || (main.contains(document.activeElement) && document.activeElement.matches("select, input, textarea"));

/**
 * Loads and draws the page for the current address. `quiet` is a refresh in the background: it changes
 * nothing when the data is the same, and keeps the page when the server can't be reached for a moment.
 */
async function load({ quiet, moved, scroll } = {}) {
  const mine = ++turn;
  clearTimeout(timer);
  let view;
  let refresh = 60e3;
  try {
    const [, page, id] = ROUTES.map(([pattern, page]) => [pattern.exec(location.pathname), page]).filter(([found]) => found).map(([found, page]) => [found, page, found[1]])[0] ?? [];
    if (!page) throw new ApiError(404, "not_found", "not found");
    if (moved && !quiet) main.setAttribute("aria-busy", "true");
    const [{ builds }, person] = await Promise.all([get("/builds"), me || get("/me").then((answer) => answer.name)]);
    me = person;
    const ctx = { phone: phone.matches, builds, query: new URLSearchParams(location.search), go, filter, reload: () => load(), badge };
    view = await page(ctx, id && decodeURIComponent(id));
    if (mine !== turn) return;
    if (view.redirect) return go(view.redirect, { replace: true });
    refresh = view.refresh;
  } catch (error) {
    if (mine !== turn) return;
    if (quiet && error.status !== 401 && error.status !== 404) return schedule(refresh);
    view = { title: "Not available", data: String(error), nodes: [failed(error)] };
    refresh = 0;
  }
  main.removeAttribute("aria-busy");
  const data = JSON.stringify([location.href, phone.matches, view.data]);
  if (!(quiet && (data === shown || busy()))) {
    const key = document.activeElement?.dataset?.key;
    shown = data;
    document.title = `${view.title} · Lichii bug reports`;
    drawTopbar(view.page ?? "list");
    main.replaceChildren(...view.nodes.flat(Infinity).filter(Boolean));
    if (moved) main.focus({ preventScroll: true });
    else if (key) main.querySelector(`[data-key="${CSS.escape(key)}"]`)?.focus({ preventScroll: true });
    if (moved || scroll) scrollTo(0, scroll ?? 0);
  }
  schedule(refresh);
}

function schedule(delay) {
  clearTimeout(timer);
  if (delay) timer = setTimeout(() => (document.hidden ? schedule(delay) : load({ quiet: true })), delay);
}

/** Goes to a page of the dashboard. Filters replace the address, so Back leaves the list instead of undoing them. */
export function go(href, { replace } = {}) {
  const same = new URL(href, location.href).pathname === location.pathname;
  if (!same) document.body.classList.remove("tools");
  history.replaceState({ scroll: scrollY }, "");
  history[replace ? "replaceState" : "pushState"](null, "", href);
  return load(same ? {} : { moved: true });
}

/** Starts from the address and not from the page on screen, so a second change made while the first one loads keeps both. */
const filter = (change) => go(query(location.pathname, { ...Object.fromEntries(new URLSearchParams(location.search)), offset: "", ...change }), { replace: true });

document.querySelector(".skip").addEventListener("click", (event) => {
  event.preventDefault();
  main.focus();
});
document.addEventListener("click", (event) => {
  const link = event.target.closest?.("a[href]");
  if (!link || event.defaultPrevented || event.button || event.metaKey || event.ctrlKey || event.shiftKey || event.altKey) return;
  if (link.origin !== location.origin || link.target || link.hasAttribute("download") || link.pathname.startsWith("/api/") || link.getAttribute("href").startsWith("#")) return;
  event.preventDefault();
  go(link.href);
});
history.scrollRestoration = "manual";
addEventListener("popstate", (event) => load({ moved: true, scroll: event.state?.scroll }));
document.addEventListener("visibilitychange", () => { if (!document.hidden && shown) load({ quiet: true }); });
phone.addEventListener("change", () => load());
setInterval(refreshTimes, 30e3);
document.getElementById("starting").remove();
load({ scroll: 0 });
