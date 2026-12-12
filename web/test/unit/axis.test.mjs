import assert from "node:assert/strict";
import { test } from "node:test";
import { axisTicks, decimalAxis, pctAxis, pickTicks, rateAxis, rateTickLabel, timeTickSets } from "../../src/axis.ts";

const at = (...a) => Math.floor(new Date(...a).getTime() / 1000);
const local = (t) => { const d = new Date(t * 1000); return [d.getMonth() + 1, d.getDate(), d.getHours(), d.getMinutes()]; };

test("1h: every 10 minutes on the local clock first, coarser steps after", () => {
  const t1 = at(2026, 11, 12, 14, 37, 20), t0 = t1 - 3600;
  const sets = timeTickSets(t0, t1, "1h");
  assert.deepEqual(sets[0].map((t) => local(t)[3]), [40, 50, 0, 10, 20, 30]);
  assert.deepEqual(sets[1].map((t) => local(t)[3]), [45, 0, 15, 30]);
  assert.ok(sets.every((s) => s.every((t) => t >= t0 && t <= t1 && t % 60 === 0)));
});

test("24h: on the hour every 4 hours counted from local midnight", () => {
  const t1 = at(2026, 11, 12, 9, 15), t0 = t1 - 86400;
  const [four, six] = timeTickSets(t0, t1, "24h");
  assert.deepEqual(four.map((t) => local(t).slice(1, 3)), [[11, 12], [11, 16], [11, 20], [12, 0], [12, 4], [12, 8]]);
  assert.deepEqual(six.map((t) => local(t)[2]), [12, 18, 0, 6]);
  assert.ok(four.every((t) => local(t)[3] === 0));
});

test("7d and 30d: local midnights; 30d thins to every 5th day of the month without crowding the month's end", () => {
  const t1 = at(2026, 11, 12, 9, 0), t0 = t1 - 7 * 86400;
  const days = timeTickSets(t0, t1, "7d")[0];
  assert.deepEqual(days.map((t) => local(t).slice(1)), [[6, 0, 0], [7, 0, 0], [8, 0, 0], [9, 0, 0], [10, 0, 0], [11, 0, 0], [12, 0, 0]]);
  const m1 = at(2026, 0, 30, 12, 0), m0 = m1 - 30 * 86400;
  const five = timeTickSets(m0, m1, "30d")[2];
  assert.deepEqual(five.map((t) => local(t).slice(0, 2)), [[1, 1], [1, 6], [1, 11], [1, 16], [1, 21], [1, 26]]);
  const d1 = at(2026, 1, 10, 12, 0), d0 = d1 - 30 * 86400;
  const fiveAcross = timeTickSets(d0, d1, "30d")[2];
  assert.deepEqual(fiveAcross.map((t) => local(t).slice(0, 2)), [[1, 16], [1, 21], [1, 26], [2, 1], [2, 6]], "Jan 31 is left out: it sits a day before Feb 1");
  assert.ok(fiveAcross.every((t) => local(t)[2] === 0 && local(t)[3] === 0));
});

test("1y: month starts, every month or every 2, 3, 6 months from January", () => {
  const t1 = at(2026, 11, 12), t0 = t1 - 366 * 86400;
  const [one, two] = timeTickSets(t0, t1, "1y");
  assert.equal(one.length, 12);
  assert.deepEqual(one.map((t) => local(t)[1]), Array(12).fill(1));
  assert.deepEqual(two.map((t) => local(t)[0]), [1, 3, 5, 7, 9, 11]);
});

test("pickTicks: the finest set that fits, else the coarsest", () => {
  const sets = [[1, 2, 3, 4], [1, 3], [1]];
  assert.deepEqual(pickTicks(sets, (s) => s.length <= 2), [1, 3]);
  assert.deepEqual(pickTicks(sets, () => false), [1]);
  assert.deepEqual(pickTicks([], () => true), []);
});

test("pctAxis: 0-100 above a peak of 50, otherwise a cap of 10 to 50", () => {
  assert.deepEqual(pctAxis(64), { cap: 100, step: 25 });
  assert.deepEqual(pctAxis(50), { cap: 100, step: 25 }, "50 needs head room");
  assert.deepEqual(pctAxis(30), { cap: 40, step: 10 });
  assert.deepEqual(pctAxis(9), { cap: 10, step: 5 });
  assert.deepEqual(pctAxis(0), { cap: 10, step: 5 });
  assert.deepEqual(axisTicks(pctAxis(0)), [0, 5, 10]);
});

test("rateAxis: binary steps, the top a gridline in the unit it is written in", () => {
  const mi = 1024 ** 2;
  const a = rateAxis(1.4 * mi);
  assert.deepEqual(a, { cap: 1.5 * mi, step: 0.5 * mi, unit: 2 });
  assert.deepEqual(axisTicks(a).map((v) => rateTickLabel(v, a.unit)), ["0", "0.5", "1", "1.5"]);
  const b = rateAxis(900 * 1024);
  assert.deepEqual(axisTicks(b).map((v) => rateTickLabel(v, b.unit)), ["0", "0.25", "0.5", "0.75", "1"]);
  const c = rateAxis(700 * 1024);
  assert.equal(c.unit, 1);
  assert.deepEqual(axisTicks(c).map((v) => rateTickLabel(v, c.unit)), ["0", "256", "512", "768"]);
  const z = rateAxis(0);
  assert.equal(z.cap, 1024);
  for (const p of [1, 5000, 123456, 9e8, 3e10]) {
    const r = rateAxis(p);
    assert.ok(Number.isInteger(Math.log2(r.step)), `step is a power of two for ${p}`);
    assert.ok(r.cap >= p && r.cap / r.step <= 5, `cap above the peak in at most five steps for ${p}`);
  }
});

test("decimalAxis: 1, 2, 2.5, 5 steps with the top a gridline above the peak", () => {
  assert.deepEqual(decimalAxis(180), { cap: 200, step: 50 });
  assert.deepEqual(decimalAxis(95), { cap: 100, step: 20 });
  assert.ok(decimalAxis(0).cap >= 1);
});
