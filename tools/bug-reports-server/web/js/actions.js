import { publicIssue } from "./issue.js";
import { call, get, query, zoned } from "./api.js";
import { clean, h } from "./dom.js";
import { plural } from "./format.js";
import { buttonLink, copy, dialogActions, openDialog, openMenu, outside, tile, time, toast } from "./parts.js";
import { buildDetail, buildName, gameName, issueName, NEXT_NIGHTLY, quote } from "./words.js";

const NEW_ISSUE = "https://github.com/zortos293/lichii/issues/new";
const ISSUES = "https://github.com/zortos293/lichii/issues/";

const field = (label, input) => h("label", {}, label, input);

export async function patchProblem(ctx, problem, change, done) {
  await call("PATCH", zoned(`/problems/${problem.id}`), change);
  toast(done);
  await ctx.reload();
}

/** Runs an action that has no dialog, and says so when it fails. */
export const quickly = (work) => async () => {
  try {
    await work();
  } catch (error) {
    toast(error.message);
  }
};

export async function setStatus(ctx, problem, status) {
  if (status === "fixed") return markFixed(ctx, problem);
  const words = { new: "Marked as new", investigating: "Marked as in progress", ignored: "Ignored. It stays in the Ignored list" };
  return patchProblem(ctx, problem, { status }, words[status]);
}

export function markFixed(ctx, problem) {
  const released = ctx.builds.filter((b) => b.channel === "nightly" || b.channel === "stable");
  const newest = released[0];
  const tag = h("input", { "aria-label": "Build tag", list: "known-builds", placeholder: "build-740", autocomplete: "off", maxlength: 100 });
  const other = h("div", { class: "fields", hidden: true }, tag);
  const choose = (value) => { other.hidden = value !== "other"; if (!other.hidden) tag.focus(); };
  const choice = (value, label, aside, checked) =>
    h("label", { class: "choice" }, h("input", { type: "radio", name: "build", value, checked, on: { change: () => choose(value) } }), label, h("span", { class: "aside" }, aside));
  const dialog = openDialog("Which build fixes it?", (close) => [
    h("fieldset", { class: "choices" }, h("legend", { class: "sr" }, "Build with the fix"),
      choice(NEXT_NIGHTLY, "The next nightly", "not out yet", true),
      newest && choice(newest.tag, buildName(newest), "out now"),
      choice("other", "Another build", "choose")),
    other,
    h("datalist", { id: "known-builds" }, released.map((b) => h("option", { value: b.tag }, buildDetail(b)))),
    h("p", { class: "body" }, "If a matching report comes in from that build or a newer release, the problem opens again. Pick the next nightly once the fix is merged."),
    dialogActions(close, "Mark fixed", async () => {
      const picked = dialog.querySelector("input[name=build]:checked").value;
      const fixed_in = picked === "other" ? tag.value.trim() : picked;
      if (!fixed_in) throw new Error("Type the build's tag, for example build-740.");
      await patchProblem(ctx, problem, { status: "fixed", fixed_in }, "Marked as fixed");
    }),
  ]);
}

export function issueDialog(ctx, problem) {
  const { title, body } = publicIssue(problem);
  const url = h("input", { placeholder: `${ISSUES}123`, value: problem.issue || undefined, autocomplete: "off", inputmode: "url" });
  openDialog(problem.issue ? "Change the linked issue" : "GitHub issue", (close) => [
    h("p", { class: "body" }, "GitHub issues are public. This text has counts, builds and graphics cards. It leaves out what players wrote, their logs and the report IDs. Read it before you open it."),
    h("div", { class: "fields" }, h("textarea", { readonly: true, "aria-label": "Text for the new issue", rows: 10 }, `${title}\n\n${body}`)),
    h("div", { class: "actions" }, buttonLink("Open it on GitHub", "", { icon: "github-logo", ...outside(`${NEW_ISSUE}?${new URLSearchParams({ title, body })}`) })),
    h("div", { class: "fields" }, field("Then paste the link or number here, or use one that already exists", url)),
    dialogActions(close, "Link this issue", async () => {
      const value = url.value.trim();
      const issue = /^#?\d+$/.test(value) ? ISSUES + value.replace("#", "") : value;
      if (!issueName(issue)) throw new Error("That is not a link to a GitHub issue or pull request.");
      await patchProblem(ctx, problem, { issue }, `Linked ${issueName(issue)}`);
    }),
  ]);
}

export const unlinkIssue = (ctx, problem) => patchProblem(ctx, problem, { issue: "" }, "The issue is no longer linked");

/** Sends the brief to Capy when the server has a webhook. Without one, or with nothing left for today, it is there to copy. */
export async function capyDialog(ctx, problem) {
  const path = `/problems/${problem.id}`;
  const { text: brief, send } = await get(zoned(`${path}/brief`));
  const sending = send !== null && send.left > 0;
  const text = h("textarea", { "aria-label": "Brief for Capy", spellcheck: "false", readonly: sending });
  text.value = brief;
  text.setSelectionRange(0, 0);
  const contents = "It has the failure, the builds and the newest report summaries, with everything from players marked as data.";
  const copyBrief = async () => {
    if (await copy(text.value, "Copied. Paste it into a new Capy thread")) return true;
    text.select();
    return false;
  };
  if (sending) {
    const { last } = send;
    return openDialog("Send to Capy", (close) => [
      h("p", { class: "body" }, `This sends the brief below to Capy, which starts a new thread and uses credits. ${contents}`),
      last && h("p", { class: "body tone-warning" }, last.confirmed ? ["This problem was already sent ", time(last.at), ". Sending it again starts another thread."]
        : ["Capy didn't confirm the send from ", time(last.at), ". Look in Capy first: that thread may already be there."]),
      h("div", { class: "fields" }, text),
      dialogActions(close, "Send to Capy", async () => {
        await call("POST", zoned(`${path}/send`), { request_id: send.request_id });
        toast("Capy accepted the brief. The problem is now in progress");
        await ctx.reload();
      }),
      h("p", { class: "body" }, `${send.left} of ${plural(send.limit, "send")} left today. `, h("button", { type: "button", class: "link", on: { click: copyBrief } }, "Copy the brief instead")),
    ], "wide");
  }
  return openDialog("Brief for Capy", (close) => [
    h("p", { class: "body" }, send ? `Today's limit of ${plural(send.limit, "send")} is reached. It resets at midnight UTC. You can still copy this into a new Capy thread. ${contents}`
      : `Nothing is sent from here. Copy this into a new Capy thread. ${contents}`),
    h("div", { class: "fields" }, text),
    dialogActions(close, "Copy the brief", copyBrief),
    problem.status === "new" && h("p", { class: "body" }, "After you start the thread, set the status to In progress so this stops being the one to fix next."),
  ], "wide");
}

function rename(ctx, problem) {
  const title = h("input", { value: clean(problem.title), maxlength: 200 });
  openDialog("Rename this problem", (close) => [
    h("div", { class: "fields" }, field("Title", title)),
    dialogActions(close, "Save", () => patchProblem(ctx, problem, { title: title.value }, "Renamed")),
  ]);
}

function editNote(ctx, problem) {
  const note = h("textarea", { maxlength: 2000, rows: 6 });
  note.value = clean(problem.note);
  openDialog("Note", (close) => [
    h("div", { class: "fields" }, field("For example what you found out so far", note)),
    dialogActions(close, "Save", () => patchProblem(ctx, problem, { note: note.value }, "Saved the note")),
  ]);
}

/** Radio list of problems with a filter, for merging and moving. */
function problemChoices(problems, label) {
  const list = h("fieldset", { class: "choices choice-list" }, h("legend", { class: "sr" }, label), problems.map((p) =>
    h("label", { class: "choice", "data-text": `${p.title} ${gameName(p.game)}`.toLowerCase() },
      h("input", { type: "radio", name: "problem", value: p.id }), tile(p.game, 32),
      h("span", { class: "two grow" }, h("span", { class: "untrusted" }, clean(p.title)), h("span", { class: "small soft untrusted" }, gameName(p.game))),
      h("span", { class: "aside" }, plural(p.reports, "report")))));
  const filter = h("input", { type: "search", "aria-label": "Filter by title or game", placeholder: "Filter by title or game", on: { input: () => {
    for (const item of list.querySelectorAll(".choice")) item.hidden = !item.dataset.text.includes(filter.value.trim().toLowerCase());
  } } });
  const picked = () => {
    const value = list.querySelector("input:checked")?.value;
    if (!value) throw new Error("Pick a problem first.");
    return Number(value);
  };
  return { nodes: [h("div", { class: "fields" }, filter), list], picked };
}

async function otherProblems(id, game) {
  const problems = [];
  for (let offset = 0; offset !== null; ) {
    const page = await get(zoned("/problems", { limit: 200, sort: "last_seen", offset }));
    problems.push(...page.problems);
    offset = page.next_offset;
  }
  const same = (p) => (p.game?.program_id === game?.program_id ? 0 : 1);
  return problems.filter((p) => p.id !== id).sort((a, b) => same(a) - same(b));
}

async function merge(ctx, problem) {
  const problems = await otherProblems(problem.id, problem.game);
  if (!problems.length) return toast("There is no other problem to merge with");
  const { nodes, picked } = problemChoices(problems, "Merge into");
  openDialog("Merge into which problem?", (close) => [
    h("p", { class: "body" }, `All ${plural(problem.reports, "report")} move to the problem you pick, and this one goes away. Later reports with either failure go there too.`),
    nodes,
    dialogActions(close, "Merge", async () => {
      const into = picked();
      await call("POST", zoned(`/problems/${problem.id}/merge`), { into });
      toast("Merged");
      ctx.go(`/problems/${into}`);
    }),
  ]);
}

async function split(ctx, problem) {
  const { reports, next_offset: more } = await get(query("/reports", { problem: problem.id, limit: 200 }));
  if (problem.reports < 2) return toast("A problem with one report can't be split");
  const title = h("input", { maxlength: 200, placeholder: "What is different about these" });
  const list = h("fieldset", { class: "choices choice-list" }, h("legend", { class: "sr" }, "Reports to split off"), reports.map((r) =>
    h("label", { class: "choice" }, h("input", { type: "checkbox", value: r.id }),
      h("span", { class: "two grow" }, h("span", { class: "mono" }, r.id), h("span", { class: "small soft untrusted clip" }, r.description ? quote(r.description) : "No description")),
      h("span", { class: "aside" }, time(r.upload_started_at)))));
  openDialog("Split off reports", (close) => [
    h("p", { class: "body" }, "The reports you pick become a new problem.", more ? " Only the newest 200 are listed." : ""),
    list,
    h("div", { class: "fields" }, field("Title of the new problem", title)),
    dialogActions(close, "Split off", async () => {
      const report_ids = [...list.querySelectorAll("input:checked")].map((box) => box.value);
      if (!report_ids.length) throw new Error("Pick at least one report.");
      if (report_ids.length === problem.reports) throw new Error("Leave at least one report behind, or rename the problem instead.");
      if (!title.value.trim()) throw new Error("Give the new problem a title.");
      const made = await call("POST", zoned("/problems"), { report_ids, title: title.value });
      toast("Split off");
      ctx.go(`/problems/${made.id}`);
    }),
  ]);
}

export function problemMenu(ctx, problem, anchor, phone) {
  openMenu(anchor, [
    phone && ["Send to Capy", "sparkle", quickly(() => capyDialog(ctx, problem))],
    phone && problem.newest_zip && ["Download the newest ZIP", "download-simple", () => location.assign(problem.newest_zip)],
    problem.status !== "investigating" && ["Mark as in progress", "clock", quickly(() => setStatus(ctx, problem, "investigating"))],
    problem.status !== "new" && ["Mark as new", "arrow-counter-clockwise", quickly(() => setStatus(ctx, problem, "new"))],
    problem.status !== "ignored" && ["Ignore", "prohibit", quickly(() => setStatus(ctx, problem, "ignored"))],
    [problem.note ? "Edit the note" : "Add a note", "chat-circle", () => editNote(ctx, problem)],
    ["Rename", "info", () => rename(ctx, problem)],
    ["Merge into another problem", "arrows-in", quickly(() => merge(ctx, problem))],
    problem.reports > 1 && ["Split off reports", "arrows-out", quickly(() => split(ctx, problem))],
  ]);
}

export async function moveReport(ctx, report) {
  const problems = await otherProblems(report.problem_id, report.game);
  if (!problems.length) return toast("There is no other problem to move it to");
  const { nodes, picked } = problemChoices(problems, "Move to");
  openDialog("Move to which problem?", (close) => [
    nodes,
    dialogActions(close, "Move", async () => {
      await call("PATCH", `/reports/${report.id}`, { problem_id: picked() });
      toast("Moved");
      await ctx.reload();
    }),
  ]);
}

export async function detachReport(ctx, report) {
  await call("PATCH", `/reports/${report.id}`, { problem_id: null });
  toast("Taken out of the problem");
  await ctx.reload();
}

export function newProblem(ctx, report) {
  const title = h("input", { maxlength: 200, value: clean(report.description).replace(/\s+/g, " ").trim().slice(0, 120) });
  openDialog("Make this a problem", (close) => [
    h("p", { class: "body" }, "It then shows up under Problems with a status of its own. You can move other reports into it."),
    h("div", { class: "fields" }, field("Title", title)),
    dialogActions(close, "Make it a problem", async () => {
      if (!title.value.trim()) throw new Error("Give the problem a title.");
      const made = await call("POST", zoned("/problems"), { report_ids: [report.id], title: title.value });
      toast("Made a new problem");
      ctx.go(`/problems/${made.id}`);
    }),
  ]);
}

export async function setPinned(ctx, report, pinned) {
  await call("PATCH", `/reports/${report.id}`, { pinned });
  toast(pinned ? "Pinned. Its ZIP is not deleted to make room" : "No longer pinned");
  await ctx.reload();
}

export function deleteReport(ctx, report) {
  openDialog("Delete this report?", (close) => [
    h("p", { class: "body" }, `${report.id} and its ZIP are deleted for good.`,
      report.problem ? " Its problem goes away too if this is the last report in it." : ""),
    dialogActions(close, "Delete it", async () => {
      await call("DELETE", `/reports/${report.id}`);
      toast(`Deleted ${report.id}`);
      ctx.go(report.problem ? `/problems/${report.problem.id}` : "/reports", { replace: true });
    }, "danger"),
  ]);
}

