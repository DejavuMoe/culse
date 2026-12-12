import assert from "node:assert/strict";
import { test } from "node:test";
import { LIMITS, QUOTA_MAX_GIB, calendarKey, clipBytes, fieldsOf, nodeMatches, normNum, parseIntRange, parseOptNonNeg, quotaGib, sameValues, snapshotOf, utf8Len } from "../../src/form.ts";

test("clipBytes leaves text that fits and cuts ASCII at the byte limit", () => {
  assert.equal(clipBytes("hello", 63), "hello");
  assert.equal(clipBytes("a".repeat(70), 63), "a".repeat(63));
  assert.equal(clipBytes("", 5), "");
});

test("clipBytes counts UTF-8 bytes: 21 CJK characters fill a 63-byte name", () => {
  const cjk = "测".repeat(30);
  const out = clipBytes(cjk, LIMITS.nodeName);
  assert.equal(out, "测".repeat(21));
  assert.equal(utf8Len(out), 63);
});

test("clipBytes never ends inside a character", () => {
  assert.equal(clipBytes("ab测", 4), "ab");
  assert.equal(clipBytes("ab测", 5), "ab测");
  // an emoji is one character of four bytes, two UTF-16 units
  assert.equal(clipBytes("a😀", 4), "a");
  assert.equal(clipBytes("a😀", 5), "a😀");
  for (let max = 0; max < 12; max++) {
    const out = clipBytes("é测😀x测é", max);
    assert.ok(utf8Len(out) <= max, `max ${max}: ${utf8Len(out)} bytes`);
    assert.equal(new TextDecoder("utf-8", { fatal: true }).decode(new TextEncoder().encode(out)), out);
  }
});

test("every limit is a hub buffer minus its terminating byte", () => {
  assert.deepEqual(
    [LIMITS.nodeName, LIMITS.remark, LIMITS.targetName, LIMITS.host, LIMITS.siteTitle],
    [64 - 1, 128 - 1, 48 - 1, 128 - 1, 64 - 1]
  );
});

test("quotaGib converts to GiB and refuses anything above what the hub takes", () => {
  assert.equal(quotaGib("", "GiB"), 0);
  assert.equal(quotaGib("500", "GiB"), 500);
  assert.equal(quotaGib("2", "TiB"), 2048);
  assert.equal(quotaGib("1024", "TiB"), QUOTA_MAX_GIB);
  assert.equal(quotaGib("1025", "TiB"), null);
  assert.equal(quotaGib("1048577", "GiB"), null);
  assert.equal(quotaGib("-1", "GiB"), null);
  assert.equal(quotaGib("abc", "GiB"), null);
});

test("parseOptNonNeg and parseIntRange", () => {
  assert.equal(parseOptNonNeg(" "), 0);
  assert.equal(parseOptNonNeg("4.5"), 4.5);
  assert.equal(parseOptNonNeg("-1"), null);
  assert.equal(parseIntRange("28", 1, 28), 28);
  assert.equal(parseIntRange("29", 1, 28), null);
  assert.equal(parseIntRange("1.5", 1, 28), null);
  assert.equal(parseIntRange("", 1, 28), null);
});

test("sameValues compares flat records key by key", () => {
  assert.equal(sameValues({ a: 1, b: "x" }, { a: 1, b: "x" }), true);
  assert.equal(sameValues({ a: 1 }, { a: 2 }), false);
  assert.equal(sameValues({ a: 1 }, { a: 1, b: 1 }), false);
  assert.equal(sameValues({ a: 1, b: undefined }, { a: 1, c: undefined }), false);
  assert.equal(sameValues({ a: NaN }, { a: NaN }), true);
});

test("normNum makes equal numbers equal whatever their spelling", () => {
  assert.equal(normNum("4.50"), normNum("4.5"));
  assert.equal(normNum(" 12 "), 12);
  assert.equal(normNum(""), 0);
  assert.equal(normNum("abc"), "abc");
});

const node = (extra = {}) => ({
  id: "de-01", name: "Frankfurt", priority: 5, hidden: false, public_remark: "BGP", private_remark: "",
  price: 4.5, currency: "EUR", bill_cycle: "month", expires_at: "2027-06-15", auto_renew: true,
  cycle_quota_gb: 2048, reset_day: 3, cycle_mode: "max", ...extra
});
const dirty = (n, change) => !sameValues(snapshotOf({ ...fieldsOf(n), ...change }), snapshotOf(fieldsOf(n)));

test("the editor is clean as loaded and spelling the same value another way changes nothing", () => {
  const n = node();
  assert.equal(dirty(n, {}), false);
  assert.equal(dirty(n, { price: "4.50" }), false);
  assert.equal(dirty(n, { name: "  Frankfurt " }), false);
  assert.equal(dirty(n, { quota: "2048", quotaUnit: "GiB" }), false, "2 TiB is 2048 GiB");
  assert.equal(dirty(n, { priority: "05" }), false);
  assert.equal(fieldsOf(n).quotaUnit, "TiB");
});

test("the editor notices a changed value, however small", () => {
  const n = node();
  for (const change of [{ name: "Berlin" }, { price: "4.6" }, { hidden: true }, { expires: "" }, { quota: "3" }, { resetDay: "4" }, { mode: "both" }, { pubRemark: "x" }, { autoRenew: false }]) {
    assert.equal(dirty(n, change), true, JSON.stringify(change));
  }
});

test("a blank name counts as the node id, as the hub will store it", () => {
  const n = node({ name: "de-01" });
  assert.equal(dirty(n, { name: "" }), false);
  assert.equal(dirty(n, { name: "x" }), true);
});

test("a form that cannot be saved as typed still differs from the saved node", () => {
  const n = node();
  assert.equal(dirty(n, { price: "abc" }), true);
  assert.equal(dirty(n, { quota: "1048577", quotaUnit: "GiB" }), true);
});

test("the node search matches name, id, region and both addresses, ignoring case and padding", () => {
  const n = { name: "Frankfurt Edge", id: "de-01", region: "DE", ip4: "203.0.113.7", ip6: "2001:db8::1" };
  for (const q of ["frank", "DE-01", "de", " 203.0.113 ", "db8", ""]) assert.equal(nodeMatches(n, q), true, q);
  assert.equal(nodeMatches(n, "tokyo"), false);
  assert.equal(nodeMatches({ name: "x", id: "y" }, "null"), false, "missing fields are not text");
});

const ymd = (y, m, d) => ({ y, m, d });

test("calendar keys move a day, a week, a month and to the ends of a Monday-first week", () => {
  const c = ymd(2026, 2, 18); // Wednesday 2026-03-18
  assert.deepEqual(calendarKey(c, "ArrowLeft"), ymd(2026, 2, 17));
  assert.deepEqual(calendarKey(c, "ArrowRight"), ymd(2026, 2, 19));
  assert.deepEqual(calendarKey(c, "ArrowUp"), ymd(2026, 2, 11));
  assert.deepEqual(calendarKey(c, "ArrowDown"), ymd(2026, 2, 25));
  assert.deepEqual(calendarKey(c, "Home"), ymd(2026, 2, 16), "Monday");
  assert.deepEqual(calendarKey(c, "End"), ymd(2026, 2, 22), "Sunday");
  assert.equal(calendarKey(c, "Tab"), null);
  assert.equal(calendarKey(c, "a"), null);
});

test("calendar keys cross month and year ends and clamp the day on a month jump", () => {
  assert.deepEqual(calendarKey(ymd(2026, 0, 1), "ArrowLeft"), ymd(2025, 11, 31));
  assert.deepEqual(calendarKey(ymd(2026, 11, 31), "ArrowRight"), ymd(2027, 0, 1));
  assert.deepEqual(calendarKey(ymd(2026, 0, 31), "PageDown"), ymd(2026, 1, 28));
  assert.deepEqual(calendarKey(ymd(2028, 0, 31), "PageDown"), ymd(2028, 1, 29), "leap year");
  assert.deepEqual(calendarKey(ymd(2026, 2, 31), "PageUp"), ymd(2026, 1, 28));
  assert.deepEqual(calendarKey(ymd(2026, 0, 15), "PageUp"), ymd(2025, 11, 15));
  assert.deepEqual(calendarKey(ymd(2026, 2, 1), "Home"), ymd(2026, 1, 23), "week start before the 1st");
  assert.deepEqual(calendarKey(ymd(2026, 2, 30), "End"), ymd(2026, 3, 5), "Sunday after month end");
});
