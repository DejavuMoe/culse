/** Pure helpers of the back-office forms: byte limits, number parsing, change detection. No DOM, no JSX. */

/** The hub keeps text in fixed buffers of bytes (UTF-8): each limit is its buffer's size minus the terminating NUL. */
export const LIMITS = {
  nodeName: 63,
  remark: 127,
  targetName: 47,
  host: 127,
  siteTitle: 63,
  chatId: 63,
  webhookUrl: 255,
  secret: 127,
  mmdbUrl: 511
} as const;

/** The largest traffic quota the hub takes, in GiB. */
export const QUOTA_MAX_GIB = 1048576;

const enc = new TextEncoder();

/** Length of a string in UTF-8 bytes. */
export const utf8Len = (s: string): number => enc.encode(s).length;

/** The longest prefix of `s` that fits in `max` UTF-8 bytes and never ends in the middle of a character. */
export function clipBytes(s: string, max: number): string {
  let bytes = 0;
  let end = 0;
  for (const ch of s) {
    const cp = ch.codePointAt(0) ?? 0;
    const n = cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
    if (bytes + n > max) break;
    bytes += n;
    end += ch.length;
  }
  return end === s.length ? s : s.slice(0, end);
}

type InputEv = Event & { currentTarget: HTMLInputElement };

/**
 * Props for a text input whose value may be at most `max` UTF-8 bytes: what is typed or pasted beyond
 * that is cut off at once. Text being composed (an IME) is left alone until the composition ends.
 */
export function limited(set: (v: string) => void, max: number) {
  const apply = (el: HTMLInputElement) => {
    const v = clipBytes(el.value, max);
    if (v !== el.value) el.value = v;
    set(v);
  };
  return {
    onInput: (e: InputEv) => {
      if ((e as unknown as InputEvent).isComposing) set(e.currentTarget.value);
      else apply(e.currentTarget);
    },
    onCompositionEnd: (e: Event & { currentTarget: HTMLInputElement }) => apply(e.currentTarget)
  };
}

/** Parses an optional non-negative decimal string; empty yields 0, invalid yields null. */
export function parseOptNonNeg(raw: string): number | null {
  const s = raw.trim();
  if (s === "") return 0;
  const n = Number(s);
  return Number.isFinite(n) && n >= 0 ? n : null;
}

/** Parses an integer inside [min, max]; null when empty or outside. */
export function parseIntRange(raw: string, min: number, max: number): number | null {
  const s = raw.trim();
  if (s === "") return null;
  const n = Number(s);
  return Number.isInteger(n) && n >= min && n <= max ? n : null;
}

/** A quota typed in `unit`, as whole GiB; null when it is not a number of 0 or more or exceeds what the hub takes. */
export function quotaGib(raw: string, unit: "GiB" | "TiB"): number | null {
  const n = parseOptNonNeg(raw);
  if (n === null) return null;
  const gib = Math.round(n * (unit === "TiB" ? 1024 : 1));
  return gib <= QUOTA_MAX_GIB ? gib : null;
}

/** True when two flat records hold the same values (compared with Object.is, key by key). */
export function sameValues(a: Record<string, unknown>, b: Record<string, unknown>): boolean {
  const ka = Object.keys(a);
  if (ka.length !== Object.keys(b).length) return false;
  return ka.every((k) => k in b && Object.is(a[k], b[k]));
}

/** A number written the way the form shows it, so "4.50" and "4.5" count as one value; anything else stays as typed. */
export function normNum(raw: string): string | number {
  const s = raw.trim();
  if (s === "") return 0;
  const n = Number(s);
  return Number.isFinite(n) ? n : s;
}
