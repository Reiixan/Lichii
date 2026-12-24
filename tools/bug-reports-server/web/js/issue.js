import { clean } from "./dom.js";
import { buildDetail } from "./words.js";

const short = (text, limit) => {
  const flat = clean(text).replace(/\s+/g, " ").trim();
  return flat.length > limit ? `${flat.slice(0, limit - 1)}…` : flat;
};

/** Text for a public GitHub issue. It leaves out what players wrote, their logs and the report IDs. */
export function publicIssue(problem) {
  const plain = (text, limit) => short(text, limit).replace(/[`@<>#[\]!]/g, "").trim();
  const failure = problem.failure;
  const stack = failure?.frames.slice(0, 16).map((f) => plain(`${f.module}+${f.offset}`, 100)) ?? [];
  const list = (items) => items.slice(0, 8).map((i) => `- ${plain(i.name, 80)}: ${i.reports}`).join("\n");
  const body = [
    `Game: ${plain(problem.game?.title, 100) || "none"} (${plain(problem.game?.program_id, 16) || "no program ID"})`,
    `Reports: ${problem.reports}, first on ${problem.first_seen.slice(0, 10)}`,
    problem.started_in ? `Started in: ${plain(buildDetail(problem.started_in.build), 120)}` : "",
    `\nBuilds:\n${problem.build_counts.filter((b) => b.reports).map((b) => `- ${plain(buildDetail(b), 120)}: ${b.reports}`).join("\n")}`,
    problem.gpus.length ? `\nGraphics cards:\n${list(problem.gpus)}` : "",
    stack.length ? `\nStack (offsets, newest report):\n\`\`\`\n${stack.join("\n")}\n\`\`\`` : "",
  ].filter(Boolean).join("\n");
  const title = [plain(problem.game?.title, 80), plain(problem.title, 120)].filter(Boolean).join(": ");
  return { title, body };
}
