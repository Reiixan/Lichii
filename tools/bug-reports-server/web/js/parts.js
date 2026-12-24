import { append, clean, h, icon } from "./dom.js";
import { ago, dayTime } from "./format.js";
import { gameTile } from "./games.js";

export const HAPPENED = {
  crash: ["Crashed", "warning-circle", "accent-light"],
  freeze: ["Froze", "pause", "info"],
  stuck: ["Stuck at loading", "circle-notch", "warning"],
  player: ["Player report", "chat-circle", "purple"],
};

export const happened = (kind) => {
  const [label, name, tone] = HAPPENED[kind] ?? HAPPENED.player;
  return h("span", { class: "happened" }, icon(name, 17, tone), label);
};

export const button = (label, { kind = "", icon: name, trail, extra, ...props } = {}) => {
  const node = h("button", { type: "button", class: `button ${kind} ${name ? "with-icon" : ""}`, ...props });
  return append(node, [name && icon(name, kind.includes("small-button") ? 16 : 17), label, extra, trail && icon(trail, 12)]);
};

/** A link that looks like a button. */
export const buttonLink = (label, href, { kind = "", icon: name, ...props } = {}) =>
  h("a", { class: `button ${kind} ${name ? "with-icon" : ""}`, href, ...props }, name && icon(name, 17), label);

export const iconButton = (name, label, props = {}, kind = "") =>
  h("button", { type: "button", class: `button round ${kind}`, "aria-label": label, title: label, ...props }, icon(name, 17));

export const outside = (href) => ({ href, target: "_blank", rel: "noopener noreferrer" });

/** Relative time that stays current while the page is open. */
export const time = (value, prefix = "") =>
  h("time", { datetime: value, title: dayTime(value), "data-ago": prefix }, prefix + ago(value));

export function refreshTimes(root = document) {
  for (const node of root.querySelectorAll("time[data-ago]")) node.textContent = node.dataset.ago + ago(node.dateTime);
}

export function tile(game, size) {
  const { short, background } = gameTile(game?.program_id, clean(game?.title));
  const dark = background === "#12131a";
  const big = size >= 88;
  const name = clean(game?.title) || "No game";
  const text = big ? name : short;
  const font = big ? (text.length > 22 ? 12 : 15) : Math.round(size * (short.length > 3 ? 0.27 : 0.31));
  return h("span", {
    class: `tile ${big ? "big" : ""} ${dark ? "dark" : ""}`,
    "aria-hidden": "true",
    style: { width: `${size}px`, height: `${size}px`, background, color: dark ? "#fff" : "#191a22", "font-size": `${font}px` },
  }, h("span", {}, text));
}

/** Small bar chart. The numbers it shows are in `label`, because the bars are silent to a screen reader. */
export function bars(values, { height, width, gap, top = Math.max(1, ...values), label, done }) {
  return h("span", { class: `bars ${done ? "done" : ""}`, role: "img", "aria-label": label, style: { height: `${height}px`, gap: `${gap}px` } },
    values.map((v) => h("span", {
      class: v ? "" : "none",
      style: { width: `${width}px`, height: `${v ? Math.max(4, Math.round((v / top) * height)) : 3}px`, "border-radius": `${Math.min(3, width / 2)}px` },
    })));
}

export const meter = (share, { stopped, label } = {}) =>
  h("span", {
    class: `meter ${stopped ? "stopped" : ""}`,
    ...(label ? { role: "progressbar", "aria-label": label, "aria-valuemin": 0, "aria-valuemax": 100, "aria-valuenow": Math.round(share * 100) } : { "aria-hidden": "true" }),
  }, h("span", { style: { width: `${Math.round(share * 100)}%` } }));

export function select(label, options, value, onChange, { lead, before, kind = "", ...props } = {}) {
  const field = h("select", { "aria-label": label, ...props, on: { change: () => onChange(field.value) } },
    options.map(([key, text]) => h("option", { value: key, selected: key === value }, text)));
  return h("span", { class: `select ${kind}` }, before, lead && lead, field, icon("caret-down", 12));
}

export const sectionHead = (title, ...right) =>
  h("div", { class: "section-head" }, h("h2", {}, title), h("span", { class: "grow" }), right);

let toastTimer;
export function toast(message) {
  const node = document.getElementById("toast");
  node.textContent = message;
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => { node.textContent = ""; }, 5000);
}

export async function copy(text, done) {
  try {
    await navigator.clipboard.writeText(text);
    toast(done);
    return true;
  } catch {
    toast("The browser blocked copying. Select the text and copy it yourself.");
    return false;
  }
}

/** Menu under a button. Items are `[label, icon, run]`; a falsy item is skipped. */
export function openMenu(anchor, items) {
  const menu = h("div", { class: "menu", popover: "auto", role: "menu" }, items.filter(Boolean).map(([label, name, run]) =>
    h("button", { type: "button", role: "menuitem", on: { click: () => { menu.hidePopover(); run(); } } }, icon(name, 17, "soft"), label)));
  document.getElementById("main").append(menu);
  anchor.setAttribute("aria-expanded", "true");
  menu.addEventListener("toggle", (event) => {
    if (event.newState !== "closed") return;
    anchor.setAttribute("aria-expanded", "false");
    if (menu.contains(document.activeElement) || document.activeElement === document.body) anchor.focus();
    menu.remove();
  });
  menu.addEventListener("keydown", (event) => {
    const all = [...menu.querySelectorAll("button")];
    const step = { ArrowDown: 1, ArrowUp: -1 }[event.key];
    const at = all.indexOf(document.activeElement);
    const to = event.key === "Home" ? 0 : event.key === "End" ? all.length - 1 : step ? (at + step + all.length) % all.length : -1;
    if (event.key === "Tab") menu.hidePopover();
    if (to < 0) return;
    event.preventDefault();
    all[to].focus();
  });
  menu.showPopover();
  const box = anchor.getBoundingClientRect();
  menu.style.top = `${Math.min(box.bottom + 8, innerHeight - menu.offsetHeight - 8)}px`;
  menu.style.left = `${Math.max(8, Math.min(box.left, innerWidth - menu.offsetWidth - 8))}px`;
  menu.querySelector("button")?.focus();
}

/** Opens a modal dialog. `build(close)` returns its contents; the dialog is gone once closed. */
export function openDialog(title, build, kind = "") {
  const heading = h("h2", { id: "dialog-title" }, title);
  const dialog = h("dialog", { class: `sheet ${kind}`, "aria-labelledby": "dialog-title" });
  const close = () => dialog.close();
  append(dialog, [heading, build(close)]);
  dialog.addEventListener("close", () => dialog.remove());
  dialog.addEventListener("click", (event) => { if (event.target === dialog) close(); });
  document.body.append(dialog);
  dialog.showModal();
  return dialog;
}

/**
 * The buttons at the bottom of a dialog. `run` does the work; when it fails the dialog stays open and
 * says why, so nothing looks done that is not.
 */
export function dialogActions(close, label, run, kind = "primary") {
  const failure = h("p", { class: "failure", role: "alert", hidden: true });
  const go = button(label, {
    kind,
    on: {
      click: async () => {
        go.disabled = true;
        failure.hidden = true;
        try {
          if ((await run()) !== false) close();
        } catch (error) {
          failure.textContent = error.message;
          failure.hidden = false;
        } finally {
          go.disabled = false;
        }
      },
    },
  });
  return [failure, h("div", { class: "actions" }, go, button("Cancel", { on: { click: close } }))];
}
