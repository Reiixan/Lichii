// Turns API values into the words on the page. A sentence here must never say more than the data shows.
import { clean } from "./dom.js";
import { count, day, plural } from "./format.js";

/** Stored as the build with the fix when that nightly isn't out yet, so its tag isn't known. */
export const NEXT_NIGHTLY = "next-nightly";
export const VENDORS = ["NVIDIA", "AMD", "Intel", "Apple", "Qualcomm", "Arm", "Other"];

export function buildName(build) {
  const name = clean(build?.name);
  const nightly = /^Nightly · (\d{1,2} [A-Z][a-z]{2}) /.exec(name);
  if (nightly) return `Nightly ${nightly[1]}`;
  const stable = /^Lichii ([\d.]+)/.exec(name);
  return stable ? stable[1] : clean(build?.tag) || "Unknown build";
}

export const buildDetail = (build) => [clean(build?.name), clean(build?.tag)].filter(Boolean).join(", ");

/** For the middle of a sentence. */
export const inText = (name) => name.replace(/^Nightly /, "nightly ");

export const findBuild = (builds, build) => builds.find((b) => b.tag === (build?.tag ?? build)) ?? (typeof build === "string" ? { tag: build } : build);

export function buildRange({ count: n, first, last }) {
  if (!first) return "Unknown build";
  const from = buildName(first);
  const to = buildName(last);
  if (n === 1) return from;
  if (n === 2) return `${from}, ${from.startsWith("Nightly ") ? to.replace(/^Nightly /, "") : inText(to)}`;
  return `${from} to ${inText(to)}`;
}

/** "All NVIDIA" from two reports would mean nothing, so it needs three, like the server's own reason. */
export function onlyVendor(problem) {
  const [first] = problem.gpu_vendors;
  return problem.gpu_vendors.length === 1 && first.reports === problem.reports && problem.reports >= 3 ? first.name : "";
}

export function buildNote(problem) {
  const vendor = onlyVendor(problem);
  return [problem.builds.count && plural(problem.builds.count, "build"), vendor && `${vendor} only`].filter(Boolean).join(", ");
}

export const HAPPENED_KIND = { crashed: "crash", froze: "freeze", stuck_at_loading: "stuck", player_report: "player" };

export function issueName(url) {
  const found = /^https:\/\/github\.com\/[^/]+\/([^/]+)\/(?:issues|pull)\/(\d+)$/.exec(url ?? "");
  return found ? `${found[1]}#${found[2]}` : "";
}

export const fixedIn = (problem, builds) =>
  problem.fixed_in === NEXT_NIGHTLY ? "next nightly" : inText(buildName(findBuild(builds, problem.fixed_in)));

export const STATUS = { new: ["New", "accent-light"], investigating: ["In progress", "purple"], fixed: ["Fixed", "success"], ignored: ["Ignored", "secondary"] };

/** The label and colour in the Status column. */
export function statusOf(problem, builds, short) {
  if (problem.status === "fixed" && problem.fixed_in) {
    const build = fixedIn(problem, builds);
    return [short ? `Fixed, ${build.replace(/^nightly /, "")}` : `Fixed in ${build}`, "success"];
  }
  if (problem.status === "new" && problem.reopened_in) return [`Back in ${inText(buildName(findBuild(builds, problem.reopened_in)))}`, "warning"];
  if (problem.status === "new" && problem.issue) return [`${short ? "" : "Issue "}${issueName(problem.issue)}`, "info"];
  return STATUS[problem.status] ?? [clean(problem.status), "secondary"];
}

export const quote = (text) => `“${clean(text).replace(/\s+/g, " ").trim()}”`;

export const gameName = (game) => clean(game?.title) || clean(game?.program_id) || "No game running";

export const gpuName = (name) => clean(name).replace(/\((R|TM)\)/g, "").replace(/^(NVIDIA|AMD) (?=\S)/, "").replace(/ (Laptop) GPU$| Graphics$/, " $1").trim();

export const barLabel = (days) => `Last ${days.length} days: ${count(days.reduce((a, b) => a + b, 0))} reports, ${count(days.at(-1))} today`;

export function sinceDay(value) {
  const d = new Date(value);
  const clock = d.toLocaleTimeString("en-GB", { hour: "2-digit", minute: "2-digit" });
  const midnight = new Date();
  midnight.setHours(0, 0, 0, 0);
  if (d >= midnight) return clock;
  return d >= midnight - 864e5 ? `yesterday, ${clock}` : `${day(d)}, ${clock}`;
}
