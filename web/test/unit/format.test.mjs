import assert from "node:assert/strict";
import { test } from "node:test";
import { bytesParts, daysLeft, pingGrade, rateUnit, spanGrade } from "../../src/format.ts";

test("pingGrade: good below 120 ms, fair below 220 ms, slow beyond, x for a timeout", () => {
  assert.equal(pingGrade(0), "g");
  assert.equal(pingGrade(119.9), "g");
  assert.equal(pingGrade(120), "m");
  assert.equal(pingGrade(219.9), "m");
  assert.equal(pingGrade(220), "b");
  assert.equal(pingGrade(-1), "x");
});

test("spanGrade: loss raises the grade, half lost or nothing answered counts as down", () => {
  assert.equal(spanGrade(50, 0), "g");
  assert.equal(spanGrade(50, 0.99), "g");
  assert.equal(spanGrade(50, 1), "m");
  assert.equal(spanGrade(50, 5), "b");
  assert.equal(spanGrade(150, 1), "m");
  assert.equal(spanGrade(250, 1), "b");
  assert.equal(spanGrade(50, 50), "x");
  assert.equal(spanGrade(null, 0), "x");
});

test("rateUnit: picks the unit, then holds it between 0.85 and 1200 of that unit", () => {
  assert.equal(rateUnit(0), 0);
  assert.equal(rateUnit(1023), 0);
  assert.equal(rateUnit(1024), 1);
  assert.equal(rateUnit(5 * 1024 ** 2), 2);
  assert.equal(rateUnit(1100 * 1024, 1), 1, "1100 KiB/s stays in KiB/s");
  assert.equal(rateUnit(1300 * 1024, 1), 2, "1300 KiB/s moves up");
  assert.equal(rateUnit(0.9 * 1024 ** 2, 2), 2, "0.9 MiB/s stays in MiB/s");
  assert.equal(rateUnit(0.8 * 1024 ** 2, 2), 1, "0.8 MiB/s moves down");
  assert.equal(rateUnit(3, 0), 0, "bytes never move down");
  assert.equal(rateUnit(5000 * 1024 ** 3, 3), 3, "GiB/s is the last unit");
});

test("daysLeft: whole days to the end of the expiry date in local time", () => {
  const noon = new Date(2026, 11, 12, 12, 0, 0).getTime();
  assert.equal(daysLeft("2026-12-12", noon), 0);
  assert.equal(daysLeft("2026-12-13", noon), 1);
  assert.equal(daysLeft("2027-01-11", noon), 30);
  assert.equal(daysLeft("2026-12-11", noon), -1);
  assert.equal(daysLeft("", noon), null);
  assert.equal(daysLeft(undefined, noon), null);
  assert.equal(daysLeft("12/12/2026", noon), null);
  const lastSecond = new Date(2026, 11, 12, 23, 59, 58).getTime();
  assert.equal(daysLeft("2026-12-12", lastSecond), 0);
});

test("bytesParts: three significant figures in binary units", () => {
  assert.deepEqual(bytesParts(0), ["0", "B"]);
  assert.deepEqual(bytesParts(1023), ["1023", "B"]);
  assert.deepEqual(bytesParts(1024), ["1.00", "KiB"]);
  assert.deepEqual(bytesParts(1536), ["1.50", "KiB"]);
  assert.deepEqual(bytesParts(10.5 * 1024 ** 2), ["10.5", "MiB"]);
  assert.deepEqual(bytesParts(220 * 1024 ** 3), ["220", "GiB"]);
  assert.deepEqual(bytesParts(3 * 1024 ** 5), ["3.00", "PiB"]);
  assert.deepEqual(bytesParts(5000 * 1024 ** 5), ["5000", "PiB"]);
  assert.deepEqual(bytesParts(-5), ["0", "B"]);
});
