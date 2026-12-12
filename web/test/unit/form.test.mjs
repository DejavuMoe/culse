import assert from "node:assert/strict";
import { test } from "node:test";
import { LIMITS, QUOTA_MAX_GIB, clipBytes, normNum, parseIntRange, parseOptNonNeg, quotaGib, sameValues, utf8Len } from "../../src/form.ts";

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
