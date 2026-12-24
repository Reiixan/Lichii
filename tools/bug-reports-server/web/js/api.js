const BASE = "/api/v1";

export class ApiError extends Error {
  constructor(status, code, message) {
    super(message);
    this.status = status;
    this.code = code;
  }
}

const zone = Intl.DateTimeFormat().resolvedOptions().timeZone || "UTC";

/** `/problems` with `{status: "open"}` becomes `/problems?status=open`. Empty values are left out. */
export function query(path, values = {}) {
  const params = new URLSearchParams(Object.entries(values).filter(([, v]) => v !== "" && v !== null && v !== undefined));
  return params.size ? `${path}?${params}` : path;
}

/** The time zone decides what "today" is, on the calls that count days. */
export const zoned = (path, values) => query(path, { ...values, tz: zone });

export async function call(method, path, body) {
  let answer;
  try {
    answer = await fetch(BASE + path, {
      method,
      redirect: "manual",
      headers: body === undefined ? {} : { "Content-Type": "application/json" },
      body: body === undefined ? undefined : JSON.stringify(body),
    });
  } catch {
    throw new ApiError(0, "unreachable", "The server didn't answer. Check your connection and try again.");
  }
  // Cloudflare Access sends an expired login to its own sign-in page.
  if (answer.type === "opaqueredirect") throw new ApiError(401, "login_required", "Your login has expired. Reload the page to sign in again.");
  if (answer.status === 204) return null;
  const value = await answer.json().catch(() => null);
  if (answer.ok && value) return value;
  const message = value?.error?.message;
  throw new ApiError(answer.status, value?.error?.code ?? "", message ? `The server said: ${message}.` : `The server answered with error ${answer.status}.`);
}

export const get = (path) => call("GET", path);

export const filePath = (id, path) => `${BASE}/reports/${encodeURIComponent(id)}/files/${path.split("/").map(encodeURIComponent).join("/")}`;
export const zipPath = (id) => `${BASE}/reports/${encodeURIComponent(id)}/zip`;

/** Reads at most `limit` bytes of a text file from a ZIP. A hostile file can unpack to gigabytes. */
export async function readText(url, limit) {
  const answer = await fetch(url, { redirect: "manual" });
  if (!answer.ok) throw new ApiError(answer.status, "", `The server answered with error ${answer.status}.`);
  const reader = answer.body.getReader();
  const decoder = new TextDecoder();
  let text = "";
  for (let size = 0; size < limit; ) {
    const { done, value } = await reader.read();
    if (done) return text + decoder.decode();
    size += value.length;
    text += decoder.decode(value, { stream: true });
  }
  await reader.cancel();
  return text;
}
