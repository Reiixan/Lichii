// Short names and tile colours for the games players report most. Any other game gets its initials
// and a colour picked from its program ID, so it looks the same everywhere.
const PINK = "#ff6b95";
const ROSE = "#ff8fae";
const SAND = "#ffd37a";
const MINT = "#7ee2a8";
const WHITE = "#ffffff";
const DARK = "#12131a";
const PALETTE = [PINK, SAND, MINT, "#8fb5ff", "#c9b3ff", WHITE, ROSE];

const KNOWN = {
  "0400C3F00006E000": ["MKW", PINK],
  "040077201BE50000": ["KAR", ROSE],
  "040074A01BF12000": ["DKB", SAND],
  "040019A01E2F2001": ["MP4", DARK],
  "010019A01E2F2000": ["MP4", DARK],
  "0400F2C0115B6001": ["TotK", MINT],
  "0100F2C0115B6000": ["TotK", MINT],
  "0100C2500FC20000": ["SPL3", SAND],
  "010015100B514000": ["SMW", WHITE],
  "040015100B514001": ["SMW", WHITE],
  "0400B7C00933A000": ["PK4", MINT],
  "01006F8002326000": ["ACNH", WHITE],
  "040074F013262001": ["XC3", DARK],
};

const SMALL_WORDS = new Set(["the", "of", "and", "a", "an", "in", "to", "for", "nintendo", "switch", "edition"]);

export function gameTile(programId, title) {
  const known = KNOWN[programId];
  if (known) return { short: known[0], background: known[1] };
  const words = (title ?? "").match(/[\p{L}\p{N}]+/gu) ?? [];
  const main = words.filter((word) => !SMALL_WORDS.has(word.toLowerCase()));
  const short = (main.length ? main : words).map((word) => (/^\d+$/.test(word) ? word : [...word][0].toUpperCase()));
  let hash = 0;
  for (const char of programId || title || "") hash = (hash * 31 + char.codePointAt(0)) >>> 0;
  return { short: short.join("").slice(0, 4) || "?", background: PALETTE[hash % PALETTE.length] };
}
