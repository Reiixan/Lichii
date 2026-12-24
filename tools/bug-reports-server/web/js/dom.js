import { ICONS } from "./icons.js";

const SVG = "http://www.w3.org/2000/svg";

// Reports hold text that strangers wrote. Everything becomes a text node or an attribute set here;
// nothing in these pages parses HTML, and the content security policy blocks it too.
const HIDDEN = /[\u0000-\u0008\u000b-\u001f\u007f-\u009f\u200b\u200e\u200f\u202a-\u202e\u2060-\u2069\ufeff]/g;

/** Text from a player, a log or a ZIP, with control and text-direction characters made visible. */
export const clean = (value) => String(value ?? "").replace(HIDDEN, "\ufffd");

/** Builds an element. `props` takes attributes, `on: {event: fn}`, `style: {property: value}` and `ref`. */
export function h(tag, props, ...children) {
  const node = document.createElement(tag);
  for (const [name, value] of Object.entries(props ?? {})) {
    if (value === undefined || value === null || value === false) continue;
    if (name === "on") for (const [event, fn] of Object.entries(value)) node.addEventListener(event, fn);
    else if (name === "style") for (const [key, v] of Object.entries(value)) node.style.setProperty(key, v);
    else if (name === "ref") value(node);
    else node.setAttribute(name, value === true ? "" : String(value));
  }
  append(node, children);
  return node;
}

export function append(node, children) {
  for (const child of [children].flat(Infinity)) {
    if (child === undefined || child === null || child === false || child === "") continue;
    node.append(child instanceof Node ? child : document.createTextNode(String(child)));
  }
  return node;
}

/** Decorative icon. Anything it means must also be in text or in the control's label. */
export function icon(name, size = 16, tone) {
  const svg = document.createElementNS(SVG, "svg");
  svg.setAttribute("viewBox", "0 0 256 256");
  svg.setAttribute("width", size);
  svg.setAttribute("height", size);
  svg.setAttribute("aria-hidden", "true");
  svg.setAttribute("class", tone ? `icon tone-${tone}` : "icon");
  const path = document.createElementNS(SVG, "path");
  path.setAttribute("d", ICONS[name]);
  svg.append(path);
  return svg;
}
