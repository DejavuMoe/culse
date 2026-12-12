/**
 * culse — Standardized Chromium E2E UI/UX & Performance Invariant Suite
 *
 * Mechanically guards against visual regressions and runtime inefficiencies:
 *   E2E-UI-01: Zero clipped borders, outer box-shadows, or focus-visible rings inside overflow containers
 *              (specifically guards against .atlas-i clipping .atlas-l button.on & .fold-i clipping inputs/buttons)
 *   E2E-UI-02: Zero blurry/stretched Canvas/SVG sparklines, globes, or charts at DPR=2 across 100x traffic swings,
 *              plus continuous silky frame progression between 2s WebSocket ticks
 *   E2E-UI-03: Zero horizontal overflow across 4 viewports (1440, 1088, 800, 375) x all routes x Light/Dark
 *   E2E-UI-04: Zero viewport-clipped tooltips ([data-tip]) and popovers (Select .sel-m, DateField .cal)
 *   E2E-UI-05: Zero sibling overlaps, zero crushed table/TCPing columns, and working chart hover readouts
 *   E2E-UI-06: Runtime perf & resource invariants (0 background-tab rAF, paused compact globe, 0 console/page errors)
 *
 * The suite runs once per UI language (CULSE_E2E_LANGS, default "zh,en"), so every layout invariant
 * holds for English copy too. E2E-I18N covers browser detection, the manual switch and leftover copy.
 */
import assert from "node:assert/strict";
import { after, before, describe, test } from "node:test";
import { launchBrowser } from "./cdp.mjs";
import { startMockHub } from "./mock-hub.mjs";

const VIEWPORTS = [
  { name: "desktop-1440", w: 1440, h: 900 },
  { name: "laptop-1088", w: 1088, h: 800 },
  { name: "tablet-800", w: 800, h: 900 },
  { name: "mobile-375", w: 375, h: 812 }
];

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

const LANGS = (process.env.CULSE_E2E_LANGS || "zh,en").split(",").map((l) => l.trim()).filter(Boolean);
const LANG_KEY = "culse.lang";
/** Words a reader may see for "no price" on a card, per language. */
const FREE_WORDS = ["免费", "Free"];

/** Loads the board fresh in `lang` (stored as the visitor's choice) and feeds it a few live ticks. */
async function openBoardIn(lang) {
  hub.setAdmin(false);
  await page.setViewport(1440, 900, 2);
  await page.goto(hub.url);
  await page.eval(`localStorage.setItem(${JSON.stringify(LANG_KEY)}, ${JSON.stringify(lang)});`);
  await page.goto(hub.url);
  await page.waitFor("document.querySelectorAll('.nc').length >= 10");
  for (let i = 0; i < 4; i++) {
    hub.pushTick(1);
    await sleep(60);
  }
}

/**
 * Every piece of UI copy on the page that still contains CJK once user data (node and target names,
 * remarks) has been taken out: visible text plus the accessible names, hints and placeholders.
 */
const LEFTOVER_CJK_FN = `
async function leftoverCjk() {
  const st = await (await fetch("/api/state")).json();
  const userText = [
    ...st.nodes.flatMap((n) => [n.name, n.public_remark, n.private_remark, n.region_name]),
    ...st.ping_targets.map((t) => t.name)
  ].filter(Boolean).sort((a, b) => b.length - a.length);
  const cjk = /[\\u3400-\\u9fff\\uf900-\\ufaff\\u3000-\\u303f\\uff00-\\uffef]/;
  const strip = (t) => userText.reduce((acc, u) => acc.split(u).join(""), t);
  const found = new Set();
  const walker = document.createTreeWalker(document.body, NodeFilter.SHOW_TEXT);
  for (let n = walker.nextNode(); n; n = walker.nextNode()) {
    const t = strip(n.nodeValue || "");
    if (cjk.test(t)) found.add(t.trim());
  }
  for (const el of document.querySelectorAll("[aria-label], [data-tip], [placeholder], [title]")) {
    for (const a of ["aria-label", "data-tip", "placeholder", "title"]) {
      const v = el.getAttribute(a);
      if (v && cjk.test(strip(v))) found.add(a + "=" + v);
    }
  }
  return [...found];
}
`;

/** Shared in-page audit helper: checks whether an element's visual box (incl. outer shadow & optional focus ring) is clipped by any overflow ancestor. */
const CHECK_CLIP_FN = `
function auditElementNotClipped(el, includeFocusRing) {
  const r = el.getBoundingClientRect();
  if (r.width === 0 || r.height === 0) return { ok: false, reason: "zero-sized" };
  const cs = getComputedStyle(el);
  // Compute outer box-shadow bleed (ignore inset shadows)
  let bleed = 0;
  if (cs.boxShadow && cs.boxShadow !== "none") {
    for (const part of cs.boxShadow.split(/,(?![^(]*\\))/)) {
      if (/\\binset\\b/.test(part)) continue;
      const px = [...part.matchAll(/(-?\\d+(?:\\.\\d+)?)px/g)].map((m) => parseFloat(m[1]));
      const blur = px[2] || 0;
      const spread = px[3] || 0;
      bleed = Math.max(bleed, Math.max(0, blur + spread));
    }
  }
  if (includeFocusRing) {
    // :focus-visible uses outline: 2px solid ...; outline-offset: 2px -> 4px total
    bleed = Math.max(bleed, 4);
  }
  const vis = { top: r.top - bleed, bottom: r.bottom + bleed, left: r.left - bleed, right: r.right + bleed };
  let cur = el.parentElement;
  while (cur && cur !== document.documentElement) {
    const pcs = getComputedStyle(cur);
    const clipX = /^(hidden|clip|auto|scroll)$/.test(pcs.overflowX);
    const clipY = /^(hidden|clip|auto|scroll)$/.test(pcs.overflowY);
    if (clipX || clipY) {
      const pr = cur.getBoundingClientRect();
      if (clipY && (vis.top < pr.top - 0.5 || vis.bottom > pr.bottom + 0.5)) {
        return { ok: false, reason: "vertical-clip by ." + cur.className, vis, pr };
      }
      if (clipX && (vis.left < pr.left - 0.5 || vis.right > pr.right + 0.5)) {
        return { ok: false, reason: "horizontal-clip by ." + cur.className, vis, pr };
      }
    }
    cur = cur.parentElement;
  }
  return { ok: true };
}
`;

/** In-page helper: the x of a time on a history chart canvas (rect = its client rect), as the chart draws it. */
const CHART_X_FN = `
function chartX(h, ts, r) {
  const span = { "1h": 3600, "24h": 86400, "7d": 604800, "30d": 2592000, "1y": 366 * 86400 }[h.range];
  return r.left + 48 + ((ts - (h.now - span)) / span) * (r.width - 64);
}
`;

let hub;
let page;

before(async () => {
  hub = await startMockHub();
  page = await launchBrowser();
});

after(async () => {
  if (page) await page.close();
  if (hub) await hub.close();
});

for (const LANG of LANGS) describe(`culse E2E UI/UX & Performance Invariants [${LANG}]`, () => {
  // Fresh board in this language, with a few WS ticks so Spark and Globe have active samples
  before(async () => { await openBoardIn(LANG); });

  test("E2E-UI-01: Zero clipped borders, outer shadows, or focus rings inside overflow containers (.atlas-i, .fold-i)", async () => {
    for (const theme of ["light", "dark"]) {
      await page.eval(`document.documentElement.dataset.theme = ${JSON.stringify(theme)};`);
      for (const vp of [VIEWPORTS[0], VIEWPORTS[2], VIEWPORTS[3]]) {
        await page.setViewport(vp.w, vp.h, 2);
        await sleep(60);

        // Select the very first region tile (DE 德国, top row of .atlas-l)
        const activeBtn = await page.eval(`
          const btn = document.querySelector(".atlas-l button");
          if (!btn) return null;
          if (!btn.classList.contains("on")) btn.click();
          return btn.textContent;
        `);
        assert.ok(activeBtn && activeBtn.includes("DE"), `Expected DE region button in ${vp.name}`);
        await sleep(50);

        const clipAudit = await page.eval(`
          ${CHECK_CLIP_FN}
          const issues = [];
          for (const btn of document.querySelectorAll(".atlas-l button")) {
            const res = auditElementNotClipped(btn, true);
            if (!res.ok) issues.push({ text: btn.textContent?.trim(), ...res });
          }
          // Verify selected tile uses inset shadow or inner border (never uncontained outer ring)
          const on = document.querySelector(".atlas-l button.on");
          const onShadow = on ? getComputedStyle(on).boxShadow : "";
          const onBorder = on ? parseFloat(getComputedStyle(on).borderTopWidth) : 0;
          const hasVisibleFrame = onShadow.includes("inset") || onBorder >= 1;
          return { issues, hasVisibleFrame, onShadow };
        `);
        assert.equal(clipAudit.hasVisibleFrame, true, `Selected region button must have intact frame (${theme}/${vp.name}): ${clipAudit.onShadow}`);
        assert.deepEqual(clipAudit.issues, [], `Clipped region button in ${theme}/${vp.name}: ${JSON.stringify(clipAudit.issues)}`);
      }
    }
    // Reset region filter
    await page.eval(`const on = document.querySelector(".atlas-l button.on"); if (on) on.click();`);
  });

  test("E2E-UI-02: Zero blurry/stretched canvases at DPR=2 across 100x traffic swings + continuous smooth scrolling", async () => {
    await page.setViewport(1440, 900, 2);
    await page.eval(`document.documentElement.dataset.theme = "light";`);
    await sleep(60);

    // Reproduce Image #2 trigger: 100x traffic spike followed by steep drop to low baseline
    hub.pushTick(100);
    await sleep(80);
    hub.pushTick(100);
    await sleep(80);
    hub.pushTick(1);
    await sleep(80);
    hub.pushTick(0.6);
    await sleep(120);

    const canvasAudit = await page.eval(`
      const dpr = window.devicePixelRatio || 1;
      const issues = [];
      const canvases = [...document.querySelectorAll("canvas")];
      let visibleSparks = 0;
      for (const cv of canvases) {
        const r = cv.getBoundingClientRect();
        if (r.width < 4 || r.height < 4) continue;
        if (r.bottom < 0 || r.top > window.innerHeight) continue;
        const minW = Math.floor(r.width * dpr) - 1;
        const minH = Math.floor(r.height * dpr) - 1;
        if (cv.width < minW || cv.height < minH) {
          issues.push({ cls: cv.className, reason: "low-res-buffer", cw: cv.width, ch: cv.height, rw: r.width, rh: r.height, dpr });
        }
        const bufAR = cv.width / Math.max(1, cv.height);
        const cssAR = r.width / Math.max(1, r.height);
        if (Math.abs(bufAR - cssAR) / Math.max(bufAR, cssAR) > 0.05) {
          issues.push({ cls: cv.className, reason: "aspect-distortion", bufAR, cssAR });
        }
        if (cv.classList.contains("spark")) {
          visibleSparks++;
          const tf = getComputedStyle(cv).transform;
          if (tf && tf !== "none") {
            issues.push({ cls: cv.className, reason: "css-transform-on-spark", tf });
          }
          const ctx = cv.getContext("2d");
          const data = ctx.getImageData(0, 0, cv.width, cv.height).data;
          let nonZero = 0;
          for (let i = 3; i < data.length; i += 4) if (data[i] > 10) nonZero++;
          if (nonZero < 20) {
            issues.push({ cls: cv.className, reason: "blank-spark", nonZero });
          }
        }
      }
      return { total: canvases.length, visibleSparks, issues };
    `);

    assert.ok(canvasAudit.visibleSparks >= 2, `Expected visible Spark canvases, got ${canvasAudit.visibleSparks}`);
    assert.deepEqual(canvasAudit.issues, [], `Canvas blur/stretch defects: ${JSON.stringify(canvasAudit.issues)}`);

    // Verify smooth sub-pixel progression between two WS ticks (silky scrolling, zero freeze)
    hub.pushTick(2.5);
    const sig1 = await page.eval(`
      const cv = document.querySelector(".strip-tr canvas.spark");
      const d = cv.getContext("2d").getImageData(0, 0, cv.width, cv.height).data;
      let h = 0;
      for (let i = 3; i < d.length; i += 16) h = ((h * 31) + d[i]) | 0;
      return h;
    `);
    await sleep(180);
    const sig2 = await page.eval(`
      const cv = document.querySelector(".strip-tr canvas.spark");
      const d = cv.getContext("2d").getImageData(0, 0, cv.width, cv.height).data;
      let h = 0;
      for (let i = 3; i < d.length; i += 16) h = ((h * 31) + d[i]) | 0;
      return h;
    `);
    assert.notEqual(sig1, sig2, "Hero sparkline should smoothly advance pixels between WS ticks");
  });

  test("E2E-UI-03 & 04 & 05: Zero overflow, clipped tooltips/popovers, crushed columns, or overlaps across all routes & 4 viewports", async () => {
    const assertNoPageOverflow = async (label) => {
      const ov = await page.eval(`return { sw: document.documentElement.scrollWidth, iw: window.innerWidth };`);
      assert.ok(ov.sw <= ov.iw, `Horizontal overflow on ${label}: scrollWidth=${ov.sw} > innerWidth=${ov.iw}`);
    };

    // 1. Board cards + table across all 4 viewports
    for (const vp of VIEWPORTS) {
      await page.setViewport(vp.w, vp.h, 2);
      await sleep(50);
      await assertNoPageOverflow(`board-cards@${vp.name}`);

      // Check .strip children never overflow .strip horizontally
      const stripCheck = await page.eval(`
        const st = document.querySelector(".strip");
        const sr = st.getBoundingClientRect();
        const bad = [];
        for (const ch of st.children) {
          const r = ch.getBoundingClientRect();
          if (r.right > window.innerWidth + 1 || r.left < -1) bad.push({ cls: ch.className, r });
        }
        return bad;
      `);
      assert.deepEqual(stripCheck, [], `.strip child overflow at ${vp.name}: ${JSON.stringify(stripCheck)}`);

      // Verify uniform single-glyph currency symbols (no CLDR US$ / JP¥ prefixes)
      const badMoney = await page.eval(`
        const bad = [];
        for (const el of document.querySelectorAll(".nc-bill span:first-child")) {
          const t = (el.textContent || "").trim();
          if (t && !${JSON.stringify(FREE_WORDS)}.includes(t) && (/US\\$|JP¥/.test(t) || !/^[$¥€£]\\d/.test(t))) bad.push(t);
        }
        return bad;
      `);
      assert.deepEqual(badMoney, [], `Non-uniform currency formatting: ${JSON.stringify(badMoney)}`);

      // Check every [data-tip] tooltip box fits inside viewport width (its text measured in the tooltip's own font)
      const tipAudit = await page.eval(`
        const bad = [];
        const ctx = document.createElement("canvas").getContext("2d");
        ctx.font = "500 11.5px " + getComputedStyle(document.body).fontFamily;
        for (const el of document.querySelectorAll("[data-tip]")) {
          const er = el.getBoundingClientRect();
          if (er.width === 0) continue;
          const align = el.getAttribute("data-tip-align") || (el.classList.contains("bk") ? "start" : "center");
          const txt = el.getAttribute("data-tip") || "";
          const estW = Math.max(40, Math.ceil(ctx.measureText(txt).width) + 16);
          const left = align === "start" ? er.left : align === "end" ? er.right - estW : er.left + er.width / 2 - estW / 2;
          const right = left + estW;
          if (left < -1 || right > window.innerWidth + 1) {
            bad.push({ tip: txt, align, left: Math.round(left), right: Math.round(right), vw: window.innerWidth });
          }
        }
        return bad;
      `);
      assert.deepEqual(tipAudit, [], `Tooltip clipped at ${vp.name}: ${JSON.stringify(tipAudit)}`);

      // Open Sort <Select> popover and verify it stays inside viewport
      await page.click(".bar-h .sel-b");
      await sleep(40);
      const selPos = await page.eval(`
        const m = document.querySelector(".sel-m");
        if (!m) return null;
        const r = m.getBoundingClientRect();
        return { left: r.left, right: r.right, top: r.top, bottom: r.bottom, vw: window.innerWidth, vh: window.innerHeight };
      `);
      assert.ok(selPos, `Sort select menu did not open at ${vp.name}`);
      assert.ok(selPos.left >= -1 && selPos.right <= selPos.vw + 1, `Sort select overflows X at ${vp.name}: ${JSON.stringify(selPos)}`);
      await page.click(".bar-h .sel-b"); // close
      await sleep(30);
    }

    // Check Board Table at 1088px laptop width (regression guard for crushed Node Name column!)
    await page.setViewport(1088, 800, 2);
    await page.click(".bar-h .seg button:nth-of-type(2)"); // list view
    await sleep(60);
    await assertNoPageOverflow("board-table@laptop-1088");
    const nameColW = await page.eval(`
      const th = document.querySelector(".tbl.nodes th:first-child");
      return th ? th.getBoundingClientRect().width : 0;
    `);
    assert.ok(nameColW >= 180, `Table node name column too narrow at 1088px: ${nameColW}px`);
    await page.click(".bar-h .seg button:nth-of-type(1)"); // card view
    await sleep(50);

    // 2. DetailView + 4 bespoke Canvas2D ScopeCharts + hover readout + mobile 375px Seg bar
    await page.click(".nc");
    await page.waitFor("document.querySelectorAll('.chart-cv canvas').length === 4");
    await sleep(80);

    // Verify all 4 ScopeCharts are DPR-crisp, non-blank, and show hover readout
    const chartsAudit = await page.eval(`
      const dpr = window.devicePixelRatio || 1;
      const cvs = [...document.querySelectorAll(".chart-cv canvas")];
      return cvs.map((cv) => {
        const r = cv.getBoundingClientRect();
        const data = cv.getContext("2d").getImageData(0, 0, cv.width, cv.height).data;
        let px = 0;
        for (let i = 3; i < data.length; i += 8) if (data[i] > 10) px++;
        return { okSize: cv.width >= Math.floor(r.width * dpr) - 1 && cv.height >= Math.floor(r.height * dpr) - 1, px };
      });
    `);
    assert.equal(chartsAudit.length, 4);
    for (const c of chartsAudit) {
      assert.equal(c.okSize, true, "ScopeCharts canvas must be DPR-native");
      assert.ok(c.px > 50, "ScopeCharts canvas must draw visible data");
    }

    // Hover over first chart and confirm synced hover readout renders in .chart-ro
    const chartPt = await page.eval(`
      const el = document.querySelector(".chart-cv");
      el.scrollIntoView({ block: "center", inline: "nearest" });
      const r = el.getBoundingClientRect();
      return { x: r.left + r.width * 0.55, y: r.top + r.height * 0.5 };
    `);
    await page.mouseMove(chartPt.x, chartPt.y);
    await sleep(60);
    const readoutCount = await page.eval(`return document.querySelectorAll(".chart-ro").length;`);
    assert.ok(readoutCount >= 3, `Expected synced hover readouts across charts, got ${readoutCount}`);

    // Verify DetailView at 375px mobile (including 5-button .charts-h .seg & .bk left-aligned tooltip)
    await page.setViewport(375, 812, 2);
    await sleep(60);
    await assertNoPageOverflow("detail@mobile-375");
    const segOv = await page.eval(`
      const seg = document.querySelector(".charts-h .seg");
      const r = seg.getBoundingClientRect();
      return { left: r.left, right: r.right, vw: window.innerWidth };
    `);
    assert.ok(segOv.right <= segOv.vw + 1, `Detail range Seg overflows 375px viewport: ${JSON.stringify(segOv)}`);

    // 3. Admin routes: Login -> Nodes -> Edit Node (+ Fold + DateField) -> Alerts (+ inline edit + Armed) -> Settings
    hub.setAdmin(true);
    await page.setViewport(1440, 900, 2);
    await page.goto(`${hub.url}/admin/nodes`);
    await page.waitFor("document.querySelector('.tbl.stack')");
    await sleep(60);

    // Visit NodeEditor, open the traffic correction Fold & DateField calendar, audit clipping at Desktop + Mobile 375px
    await page.click('.tbl.stack a.btn');
    await page.waitFor("document.querySelector('.fold-b')");
    await page.click(".fold-b");
    await sleep(300); // wait for 240ms grid-template-rows reveal

    for (const vp of [VIEWPORTS[0], VIEWPORTS[3]]) {
      await page.setViewport(vp.w, vp.h, 2);
      await sleep(50);
      await assertNoPageOverflow(`admin-node-edit@${vp.name}`);

      // Verify inputs & button inside .fold-i are not clipped (incl. focus ring)
      const foldClip = await page.eval(`
        ${CHECK_CLIP_FN}
        const issues = [];
        for (const el of document.querySelectorAll(".fold-i input, .fold-i button")) {
          const res = auditElementNotClipped(el, true);
          if (!res.ok) issues.push({ tag: el.tagName, ...res });
        }
        return issues;
      `);
      assert.deepEqual(foldClip, [], `Clipped control inside .fold-i at ${vp.name}: ${JSON.stringify(foldClip)}`);

      // Open DateField calendar and assert it stays inside viewport
      await page.click(".date-b");
      await sleep(40);
      const calRect = await page.eval(`
        const c = document.querySelector(".cal");
        if (!c) return null;
        const r = c.getBoundingClientRect();
        return { left: r.left, right: r.right, vw: window.innerWidth };
      `);
      assert.ok(calRect, `Calendar did not open at ${vp.name}`);
      assert.ok(calRect.left >= -1 && calRect.right <= calRect.vw + 1, `Calendar overflows viewport at ${vp.name}: ${JSON.stringify(calRect)}`);
      await page.click(".date-b");
      await sleep(30);
    }

    // Visit Settings (home of the TCPing targets) & test inline TCPing edit + ArmedButton at 1440, 800, 375
    await page.setViewport(1440, 900, 2);
    await page.goto(`${hub.url}/admin/settings`);
    await page.waitFor("document.querySelector('.tg')");
    await sleep(50);

    // Click the first target's edit button in .tg (the plain button beside the armed remove button)
    await page.eval(`
      const btn = document.querySelector(".tg-r:not(.tg-f) .tg-a > button.btn");
      if (btn) btn.click();
    `);
    await sleep(50);

    for (const vp of [VIEWPORTS[0], VIEWPORTS[2], VIEWPORTS[3]]) {
      await page.setViewport(vp.w, vp.h, 2);
      await sleep(50);
      await assertNoPageOverflow(`admin-settings-targets@${vp.name}`);
      const tgAudit = await page.eval(`
        const bad = [];
        for (const row of document.querySelectorAll(".tg-r")) {
          const rr = row.getBoundingClientRect();
          if (rr.width === 0) continue;
          // The row's cells, and the buttons inside the action cell, all stay inside the row
          for (const ch of [...row.children, ...row.querySelectorAll(".tg-a > *, .tg-a .arm")]) {
            const cr = ch.getBoundingClientRect();
            if (cr.right > rr.right + 1.5 || cr.left < rr.left - 1.5) {
              bad.push({ rowCls: row.className, chCls: ch.className, cr, rr });
            }
          }
        }
        return bad;
      `);
      assert.deepEqual(tgAudit, [], `TCPing row overflow at ${vp.name}: ${JSON.stringify(tgAudit)}`);
    }

    // Alerts at 375px mobile (settings was audited above, with the targets list open for editing)
    await page.goto(`${hub.url}/admin/alerts`);
    await page.waitFor("document.querySelector('.pane.sheet')");
    await sleep(50);
    await assertNoPageOverflow("admin-alerts@mobile-375");
  });

  test("E2E-UI-07: Range switches keep charts crisp, the latency strip follows the range, the ledger fits the head slot, a node ID is optional", async () => {
    hub.setAdmin(false);
    await page.setViewport(1440, 900, 2);
    await page.goto(hub.url);
    await page.waitFor("document.querySelectorAll('.nc').length >= 10");

    // Traffic totals: this cycle and all time, upload and download, inside the 36px head slot
    const ledger = await page.eval(`
      const l = document.querySelector(".strip .ledger");
      if (!l) return null;
      const r = l.getBoundingClientRect();
      const st = document.querySelector(".strip").getBoundingClientRect();
      return { h: r.height, rows: l.querySelectorAll("dt").length, figs: l.querySelectorAll(".bytes").length, inside: r.top >= st.top - 0.5 && r.bottom <= st.bottom + 0.5 };
    `);
    assert.ok(ledger, "The board strip must carry the traffic totals");
    assert.equal(ledger.rows, 2);
    assert.equal(ledger.figs, 4);
    assert.ok(ledger.h <= 36.5 && ledger.inside, `Traffic totals must sit in the 36px head slot: ${JSON.stringify(ledger)}`);

    // Detail: every range keeps 24 bars per target drawn from its own history, and the charts stay DPR-native
    await page.click(".nc");
    await page.waitFor("document.querySelectorAll('.chart-cv canvas').length === 4");
    const ranges = [
      { nth: 1, label: "1h", re: /^\d\d:\d\d – \d\d:\d\d$/ },
      { nth: 3, label: "7d", re: /^\d\d-\d\d \d\d:\d\d – (\d\d-\d\d )?\d\d:\d\d$/ },
      { nth: 5, label: "1y", re: /^\d\d-\d\d – \d\d-\d\d$/ }
    ];
    // 1h lost nothing in the mock, 7d and 1y did: the strips must not move between them
    let place = null;
    for (const r of ranges) {
      await page.click(`.charts-h .seg > button:nth-of-type(${r.nth})`);
      await sleep(80);
      await page.waitFor("!document.querySelector('.chart-cv.stale, .pings.wide.stale')");
      const res = await page.eval(`
        const dpr = window.devicePixelRatio || 1;
        const charts = [...document.querySelectorAll(".chart-cv canvas")].map((cv) => {
          const b = cv.getBoundingClientRect();
          return { cw: cv.width, ch: cv.height, rw: b.width, rh: b.height };
        });
        const strips = [...document.querySelectorAll(".pings.wide .strip-p")].map((s) => s.children.length);
        const filled = document.querySelectorAll(".pings.wide .strip-p i[class*='p-']").length;
        const s = document.querySelector(".pings.wide .strip-p").getBoundingClientRect();
        const lost = [...document.querySelectorAll(".pings.wide .l")].filter((l) => l.textContent.trim()).length;
        return { dpr, charts, strips, filled, sx: s.left, sw: s.width, lost };
      `);
      assert.equal(res.charts.length, 4);
      // The four charts span the same time and put their time labels in the same places
      const strips = await page.eval(`
        return [...document.querySelectorAll(".chart-cv canvas")].map((cv) => {
          const dpr = devicePixelRatio, y0 = Math.round((cv.clientHeight - 16) * dpr), hgt = Math.round(14 * dpr);
          const d = cv.getContext("2d").getImageData(0, y0, cv.width, hgt).data;
          const cols = [];
          for (let x = 0; x < cv.width; x++) {
            let on = 0;
            for (let yy = 0; yy < hgt; yy++) if (d[(yy * cv.width + x) * 4 + 3] > 60) on = 1;
            cols.push(on);
          }
          return cols.join("");
        });
      `);
      assert.ok(strips[0].includes("1"), `time labels are drawn at ${r.label}`);
      assert.ok(strips.every((s) => s === strips[0]), `the four charts must share their time axis at ${r.label}`);
      const netTitle = await page.eval(`return document.querySelector(".chart:nth-child(3) .chart-h .t").textContent;`);
      assert.match(netTitle, /· (B|KiB|MiB|GiB)\/s$/, `the network chart names its unit: ${netTitle}`);
      for (const c of res.charts) {
        assert.ok(c.cw >= Math.floor(c.rw * res.dpr) - 1 && c.ch >= Math.floor(c.rh * res.dpr) - 1, `Blurry chart after switching to ${r.label}: ${JSON.stringify(c)}`);
      }
      assert.equal(res.strips.length, 4, `One latency row per target at ${r.label}`);
      assert.ok(res.strips.every((n) => n === 24), `Latency strips keep 24 bars at ${r.label}: ${res.strips}`);
      assert.ok(res.filled >= 80, `Latency bars must come from the ${r.label} history: ${res.filled} filled`);
      assert.equal(res.lost > 0, r.label !== "1h", `Loss figures only where the ${r.label} history lost probes: ${res.lost}`);
      place ??= { sx: res.sx, sw: res.sw };
      assert.ok(Math.abs(res.sx - place.sx) < 0.5 && Math.abs(res.sw - place.sw) < 0.5, `Switching to ${r.label} moved the latency strips: ${JSON.stringify({ place, now: res })}`);

      // Pointing at the strip names the slot's time and marks it in every row, and nothing moves
      const before = await page.eval(`
        const s = document.querySelector(".pings.wide .strip-p");
        s.scrollIntoView({ block: "center" });
        const b = s.getBoundingClientRect();
        return { x: b.left + b.width * 0.5, y: b.top + b.height / 2, sl: b.left, sw: b.width, hh: document.querySelector(".lat-h").getBoundingClientRect().height, ph: document.querySelector(".pings.wide").getBoundingClientRect().height };
      `);
      await page.mouseMove(before.x, before.y);
      await sleep(60);
      const hov = await page.eval(`
        const b = document.querySelector(".pings.wide .strip-p").getBoundingClientRect();
        return { ro: document.querySelector(".lat-h .chart-ro")?.textContent || "", on: document.querySelectorAll(".pings.wide .strip-p i.on").length, sl: b.left, sw: b.width, hh: document.querySelector(".lat-h").getBoundingClientRect().height, ph: document.querySelector(".pings.wide").getBoundingClientRect().height };
      `);
      assert.match(hov.ro, r.re, `The latency readout must name a ${r.label} slot: "${hov.ro}"`);
      assert.equal(hov.on, 4, "Pointing at the strip marks the same slot in every row");
      for (const k of ["sl", "sw", "hh", "ph"]) {
        assert.ok(Math.abs(hov[k] - before[k]) < 0.5, `Pointing at the latency strip moved ${k}: ${JSON.stringify({ before, hov })}`);
      }
      await page.mouseMove(4, 4);
      await sleep(40);
    }

    // On a phone each target takes two lines and its strip a whole line, edge to edge with the section
    await page.setViewport(375, 812, 2);
    await sleep(120);
    const narrow = await page.eval(`
      const g = document.querySelector(".pings.wide").getBoundingClientRect();
      const strips = [...document.querySelectorAll(".pings.wide .strip-p")].map((s) => s.getBoundingClientRect());
      const ks = [...document.querySelectorAll(".pings.wide .k")].map((k) => k.getBoundingClientRect());
      return { gw: g.width, gl: g.left, strips: strips.map((s) => [s.left, s.width]), below: strips.every((s, i) => s.top >= ks[i].bottom), over: document.documentElement.scrollWidth - innerWidth };
    `);
    assert.ok(narrow.over <= 0, `The detail page overflows at 375px by ${narrow.over}px`);
    assert.ok(narrow.below && narrow.strips.every(([l, w]) => Math.abs(l - narrow.gl) < 0.5 && Math.abs(w - narrow.gw) < 0.5), `Latency strips must take a full line on a phone: ${JSON.stringify(narrow)}`);
    await page.setViewport(1440, 900, 2);

    // Adding a node: the ID may be left blank, a taken one is refused next to the button and marked
    hub.setAdmin(true);
    await page.goto(`${hub.url}/admin/add`);
    await page.waitFor("document.querySelector('form.pane.sheet input.mono')");
    const setInput = (sel, v) => page.eval(`
      const inp = document.querySelector(${JSON.stringify(sel)});
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, "value").set.call(inp, ${JSON.stringify(v)});
      inp.dispatchEvent(new Event("input", { bubbles: true }));
    `);
    const idSel = "form.pane.sheet .field input.mono";
    const idField = await page.eval(`
      const inp = document.querySelector(${JSON.stringify(idSel)});
      return { ph: inp.placeholder, hint: inp.closest(".field").querySelector(".lb em")?.textContent || "" };
    `);
    assert.ok(idField.ph && idField.hint, `The ID field must say it may be left blank and is permanent: ${JSON.stringify(idField)}`);
    await setInput(idSel, "de-01");
    await page.click(".sheet-f .btn.primary");
    await page.waitFor(`document.querySelector(${JSON.stringify(idSel)}).getAttribute("aria-invalid") === "true"`);
    await setInput(idSel, "");
    await setInput("form.pane.sheet .field:nth-child(2) input", "Tokyo Test");
    await page.click(".sheet-f .btn.primary");
    await page.waitFor(`(document.querySelector(".ph h1")?.textContent || "").includes("Tokyo Test")`);
    await page.click(".sheet-f a.btn.primary"); // done: leaves through the router, so no unload prompt
    await page.waitFor("document.querySelector('.tbl.stack')");
    // Preact runs an unmounted component's effect cleanups after the next paint: until then the
    // install step's leave-page guard is still registered, and a navigation would raise its prompt.
    await page.eval(`await new Promise((r) => requestAnimationFrame(() => setTimeout(r, 60)));`);
    hub.setAdmin(false);
    hub.reset(); // the mock keeps what was added
  });

  test("E2E-UI-08: An offline node shows dashes for its live figures, how long it has been away, and keeps its layout", async () => {
    hub.setAdmin(false);
    await page.setViewport(1440, 900, 2);
    await page.goto(hub.url);
    await page.waitFor("document.querySelectorAll('.nc').length >= 10");
    const away = LANG === "en" ? /^Offline 3 h$/ : /^离线 3 小时$/;

    // The mock's offline node still carries its last CPU, RAM and connection figures, as the hub does
    const card = await page.eval(`
      const box = (el) => { const r = el.getBoundingClientRect(); return [Math.round(r.height * 10) / 10]; };
      const off = document.querySelector('.nc[href="/node/au-01"]');
      const on = document.querySelector('.nc[href="/node/de-01"]');
      off.scrollIntoView({ block: "center" });
      const read = (c) => ({
        pill: c.querySelector(".nc-sub .pill").textContent.trim(),
        v: [...c.querySelectorAll(".mx .m-t .v")].map((e) => e.textContent.trim()),
        sub: [...c.querySelectorAll(".mx .m-s")].map((e) => e.textContent.trim()),
        meters: [...c.querySelectorAll(".mx .bar")].map((e) => e.getAttribute("aria-valuenow")),
        rates: [...c.querySelectorAll(".net .rate-n")].map((e) => e.textContent.trim()),
        pings: [...c.querySelectorAll(".pings .v")].map((e) => e.textContent.trim()),
        mx: box(c.querySelector(".mx")), net: box(c.querySelector(".net")), pg: box(c.querySelector(".pings"))
      });
      return { off: read(off), on: read(on) };
    `);
    const { off, on } = card;
    assert.match(off.pill, away, `offline pill must say how long: ${off.pill}`);
    assert.deepEqual(off.v.slice(0, 2), ["—", "—"], `CPU and RAM of an offline node: ${off.v}`);
    assert.match(off.v[2], /^\d+%$/, "disk stays");
    assert.deepEqual(off.meters.slice(0, 2), ["0", "0"], "CPU and RAM meters are empty");
    assert.match(off.sub[0], /—$/, `load is a dash: ${off.sub[0]}`);
    assert.match(off.sub[1], /^— \/ 4\.0 GiB$/, `memory in use is a dash: ${off.sub[1]}`);
    assert.deepEqual(off.rates, ["—", "—"]);
    assert.ok(off.pings.every((p) => p === "—"), `latest pings of an offline node are dashes: ${off.pings}`);
    for (const k of ["mx", "net", "pg"]) assert.deepEqual(off[k], on[k], `the offline card's ${k} box must keep the online size`);

    // The list says the same in its uptime column
    await page.click(".bar-h .seg button:nth-of-type(2)");
    await sleep(60);
    const row = await page.eval(`
      const a = document.querySelector('.tbl.nodes a[href="/node/au-01"]');
      const tr = a.closest("tr");
      const td = tr.lastElementChild, t = td.firstElementChild.getBoundingClientRect(), c = td.getBoundingClientRect();
      const fits = t.left >= c.left + parseFloat(getComputedStyle(td).paddingLeft) - 0.5 && t.right <= c.right + 0.5;
      return { last: td.textContent.trim(), fits, cells: [...tr.children].slice(1, 4).map((td) => td.textContent.trim()) };
    `);
    assert.match(row.last, away);
    assert.ok(row.fits, "how long a node has been away fits its column");
    assert.deepEqual(row.cells.slice(0, 2), ["—", "—"]);
    assert.match(row.cells[2], /^\d+%$/, "disk stays in the list too");
    await page.click(".bar-h .seg button:nth-of-type(1)");

    // The detail page
    await page.goto(`${hub.url}/node/au-01`);
    await page.waitFor("document.querySelectorAll('.chart-cv canvas').length === 4");
    const det = await page.eval(`
      return {
        pill: document.querySelector(".ph .pill").textContent.trim(),
        gv: [...document.querySelectorAll(".gz .g-v")].map((e) => e.textContent.trim()),
        gs: [...document.querySelectorAll(".gz .g-s")].map((e) => e.textContent.trim()),
        rates: [...document.querySelectorAll(".d-net .rate-n")].map((e) => e.textContent.trim()),
        conns: document.querySelector(".duo > .pane:nth-child(2) .kv > div:first-child dd").textContent.trim()
      };
    `);
    assert.match(det.pill, away);
    assert.deepEqual(det.gv.slice(0, 2), ["—", "—"], `detail gauges: ${det.gv}`);
    assert.match(det.gv[2], /^\d+%$/);
    assert.match(det.gs[0], /—$/);
    assert.match(det.gs[1], /^— \/ 4\.0 GiB$/);
    assert.deepEqual(det.rates, ["—", "—"]);
    assert.equal(det.conns, "—");
  });

  test("E2E-UI-09: TCPing history series use their own palette, never the status colours, in both themes", async () => {
    hub.setAdmin(false);
    await page.setViewport(1440, 900, 2);
    await page.goto(`${hub.url}/node/de-01`);
    await page.waitFor("document.querySelectorAll('.chart-cv canvas').length === 4");
    for (const theme of ["light", "dark"]) {
      await page.eval(`document.documentElement.dataset.theme = ${JSON.stringify(theme)};`);
      await sleep(40);
      const res = await page.eval(`
        const probe = document.createElement("i");
        document.body.append(probe);
        const rgb = (v) => { probe.style.color = v; return getComputedStyle(probe).color; };
        const status = ["--ok", "--warn", "--err"].map((t) => rgb("var(" + t + ")"));
        const palette = [1, 2, 3, 4, 5, 6, 7, 8].map((i) => rgb("var(--s" + i + ")"));
        probe.remove();
        const lg = [...document.querySelectorAll(".chart:nth-child(4) .lg i")].map((i) => getComputedStyle(i).color);
        return { status, palette, lg };
      `);
      assert.equal(res.lg.length, 4, "one legend entry per target");
      assert.deepEqual(res.lg, res.palette.slice(0, 4), `TCPing legend follows the series palette in order (${theme})`);
      assert.equal(new Set(res.palette).size, 8, `eight distinct series colours (${theme})`);
      for (const c of res.palette) assert.ok(!res.status.includes(c), `series colour ${c} must not be a status colour (${theme})`);
    }
    await page.eval(`document.documentElement.dataset.theme = "light";`);

    // A bucket in which every probe was lost: a gap in the line, an error tick on the baseline, "timeout" when pointed at
    const lost = await page.eval(`
      ${CHART_X_FN}
      const h = await (await fetch("/api/nodes/de-01/history?range=24h")).json();
      const p = h.pings.find((x) => x.target_id === 3 && x.rtt_ms === undefined);
      const cv = document.querySelector(".chart:nth-child(4) canvas");
      cv.scrollIntoView({ block: "center" });
      const r = cv.getBoundingClientRect();
      const x = chartX(h, p.ts, r);
      const dpr = devicePixelRatio;
      const px = (cx, cy) => [...cv.getContext("2d").getImageData(Math.round(cx * dpr), Math.round(cy * dpr), 1, 1).data];
      const probe = document.createElement("i");
      document.body.append(probe);
      probe.style.color = "var(--err)";
      const err = getComputedStyle(probe).color.match(/\\d+/g).map(Number);
      probe.remove();
      return { x, y: r.top + r.height / 2, tick: px(x - r.left - 0.5, r.height - 22 - 2), err };
    `);
    assert.ok(lost.tick[3] > 200 && lost.tick.slice(0, 3).every((v, i) => Math.abs(v - lost.err[i]) < 24), `an error tick marks the lost bucket on the baseline: ${lost.tick} vs ${lost.err}`);
    await page.mouseMove(lost.x, lost.y);
    await sleep(60);
    const ro = await page.eval(`return document.querySelector(".chart:nth-child(4) .chart-ro")?.textContent || "";`);
    assert.match(ro, LANG === "en" ? /移动 timeout/ : /移动 超时/, `the readout names the lost bucket a timeout: "${ro}"`);
    await page.mouseMove(4, 4);
  });

  test("E2E-UI-10: Globe labels never cover each other or a dot that is not theirs, while turning, pointed at or selected", async () => {
    hub.setAdmin(false);
    // Watches every frame the globe draws for `ms` and returns the overlaps it found
    const watch = (ms) => page.eval(`
      const cv = document.querySelector(".atlas .globe canvas");
      const bad = [];
      let frames = 0, maxLabels = 0;
      const check = () => {
        const g = cv.globeLabels;
        if (!g) return;
        frames++;
        maxLabels = Math.max(maxLabels, g.labels.length);
        const L = g.labels;
        for (let i = 0; i < L.length; i++) {
          const a = L[i];
          for (let j = i + 1; j < L.length; j++) {
            const b = L[j];
            if (a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h) bad.push(a.code + " label on " + b.code + " label");
          }
          for (const d of g.dots) {
            if (d.code === a.code) continue;
            const nx = Math.max(a.x, Math.min(d.x, a.x + a.w)), ny = Math.max(a.y, Math.min(d.y, a.y + a.h));
            if (Math.hypot(d.x - nx, d.y - ny) < 4) bad.push(a.code + " label on " + d.code + " dot");
          }
        }
      };
      const t0 = performance.now();
      await new Promise((done) => {
        const loop = () => { check(); if (performance.now() - t0 < ${ms}) requestAnimationFrame(loop); else done(); };
        requestAnimationFrame(loop);
      });
      return { frames, maxLabels, bad: [...new Set(bad)] };
    `);
    // Points at a region in the list beside the globe and selects it (or lets it go again)
    const pick = (code, on) => page.eval(`
      const b = [...document.querySelectorAll(".atlas-l button")].find((x) => x.querySelector(".tag")?.textContent === ${JSON.stringify(code)});
      if (${on}) b.dispatchEvent(new PointerEvent("pointerenter", { pointerType: "mouse" }));
      b.click();
      if (!${on}) b.dispatchEvent(new PointerEvent("pointerleave", { pointerType: "mouse" }));
    `);

    for (const [w, h] of [[1440, 900], [375, 812]]) {
      await page.setViewport(w, h, 2);
      await page.goto(hub.url);
      await page.eval(`localStorage.setItem("culse.atlas", "1");`);
      await page.goto(hub.url);
      await page.waitFor("document.querySelector('.atlas .globe canvas')");
      await sleep(300);
      const idle = await watch(800);
      assert.ok(idle.frames > 0 && idle.maxLabels >= 3, `the globe draws its labels at ${w}px (${JSON.stringify(idle)})`);
      assert.deepEqual(idle.bad, [], `labels stay clear while the globe turns at ${w}px`);
      // Turning to each region swings the crowded European ones (NL, GB, DE, FR) across the face
      const codes = await page.eval(`return [...document.querySelectorAll(".atlas-l .tag")].map((t) => t.textContent);`);
      for (const code of codes) {
        await pick(code, true);
        const aimed = await watch(1000);
        assert.ok(aimed.frames > 0, `the globe draws while turning to ${code} at ${w}px`);
        assert.deepEqual(aimed.bad, [], `labels stay clear while the globe turns to ${code}, selected and pointed at, at ${w}px`);
        await pick(code, false);
      }
    }
    await page.eval(`localStorage.removeItem("culse.atlas");`);
  });

  test("E2E-UI-11: The tab names the node on its detail page and the site elsewhere", async () => {
    hub.setAdmin(false);
    await page.setViewport(1440, 900, 2);
    await page.goto(`${hub.url}/node/de-01`);
    await page.waitFor("document.querySelectorAll('.chart-cv canvas').length === 4");
    const st = await page.eval(`
      const s = await (await fetch("/api/state")).json();
      return { site: s.site.title, node: s.nodes.find((n) => n.id === "de-01").name, title: document.title };
    `);
    assert.ok(st.site, "the mock site has a title");
    assert.equal(st.title, `${st.node} · ${st.site}`, "a detail page loaded directly names its node first");

    await page.goto(hub.url);
    await page.waitFor("document.querySelectorAll('.nc').length >= 10");
    assert.equal(await page.eval(`return document.title;`), st.site, "the board carries the site title");

    await page.click("a.nc[href='/node/de-01']");
    await page.waitFor("location.pathname.endsWith('/node/de-01')");
    await sleep(60);
    assert.equal(await page.eval(`return document.title;`), `${st.node} · ${st.site}`, "following a card names the node");
    await page.eval(`history.back();`);
    await page.waitFor("location.pathname === '/'");
    await sleep(60);
    assert.equal(await page.eval(`return document.title;`), st.site, "going back restores the site title");
  });

  test("E2E-UI-12: The detail page's big figures use the board's display faces; its small readouts stay mono", async () => {
    hub.setAdmin(false);
    await page.setViewport(1440, 900, 2);
    await page.goto(hub.url);
    await page.waitFor("document.querySelectorAll('.nc').length >= 10");
    const boardRate = await page.eval(`return getComputedStyle(document.querySelector(".strip .rate")).fontFamily;`);
    await page.goto(`${hub.url}/node/de-01`);
    await page.waitFor("document.querySelectorAll('.chart-cv canvas').length === 4");
    const f = await page.eval(`
      const fam = (s) => getComputedStyle(document.querySelector(s)).fontFamily;
      const probe = document.createElement("i");
      document.body.append(probe);
      const of = (v) => { probe.style.fontFamily = v; return getComputedStyle(probe).fontFamily; };
      const out = { sans: of("var(--sans)"), display: of("var(--display)"), mono: of("var(--font-mono-cjk)"),
        h1: fam(".ph h1"), gv: fam(".g-v"), rate: fam(".d-net .rate"), kv: fam(".kv dd"), lg: fam(".chart-h .lg"), t: fam(".chart-h .t") };
      probe.remove();
      return out;
    `);
    assert.equal(f.h1, f.sans, "the node name is set in the page's sans face");
    assert.equal(f.gv, f.display, "gauge values use the display face, as on the board");
    assert.equal(f.rate, boardRate, "network rates match the board's totals");
    for (const k of ["kv", "lg", "t"]) assert.equal(f[k], f.mono, `${k} stays mono`);
  });

  test("E2E-UI-13: A phone starts with the atlas folded until the visitor chooses; a desktop follows the site", async () => {
    hub.setAdmin(false);
    const opened = () => page.eval(`return { btn: document.querySelector(".globe-btn")?.getAttribute("aria-expanded"), atlas: !!document.querySelector(".atlas"), saved: localStorage.getItem("culse.atlas") };`);
    await page.setViewport(375, 812, 2);
    await page.goto(hub.url);
    await page.eval(`localStorage.removeItem("culse.atlas");`);
    await page.goto(hub.url);
    await page.waitFor("document.querySelector('.globe-btn')");
    assert.deepEqual(await opened(), { btn: "false", atlas: false, saved: null }, "a first visit on a phone starts folded although the site opens the atlas");
    await page.click(".globe-btn");
    await page.waitFor("document.querySelector('.atlas')");
    await page.goto(hub.url);
    await page.waitFor("document.querySelector('.globe-btn')");
    assert.deepEqual(await opened(), { btn: "true", atlas: true, saved: "1" }, "once opened on a phone, the choice is kept");

    await page.setViewport(1440, 900, 2);
    await page.eval(`localStorage.removeItem("culse.atlas");`);
    await page.goto(hub.url);
    await page.waitFor("document.querySelector('.globe-btn')");
    assert.deepEqual(await opened(), { btn: "true", atlas: true, saved: null }, "a desktop follows the site setting");
  });

  test("E2E-UI-06: Runtime perf & resource invariants (0 rAF when hidden, 0 console/page errors)", async () => {
    hub.setAdmin(false);
    await page.setViewport(1440, 900, 2);
    await page.goto(hub.url);
    await page.waitFor("document.querySelectorAll('.nc').length >= 10");
    hub.pushTick(3);
    await sleep(120);

    // Instrument requestAnimationFrame and simulate hidden tab (document.hidden = true)
    const hiddenRafCount = await page.eval(`
      let count = 0;
      const orig = window.requestAnimationFrame;
      window.requestAnimationFrame = (cb) => { count++; return orig(cb); };
      Object.defineProperty(document, "hidden", { configurable: true, get: () => true });
      document.dispatchEvent(new Event("visibilitychange"));
      await new Promise((r) => setTimeout(r, 250));
      const hiddenCalls = count;
      Object.defineProperty(document, "hidden", { configurable: true, get: () => false });
      document.dispatchEvent(new Event("visibilitychange"));
      window.requestAnimationFrame = orig;
      return hiddenCalls;
    `);
    assert.equal(hiddenRafCount, 0, `Hidden tab must schedule 0 rAF frames, got ${hiddenRafCount}`);

    // Measure live tick commit latency on 21-node board
    const tickMs = await page.eval(`
      const t0 = performance.now();
      await new Promise((r) => requestAnimationFrame(() => requestAnimationFrame(r)));
      return performance.now() - t0;
    `);
    assert.ok(tickMs < 150, `Board frame budget exceeded: ${tickMs.toFixed(1)}ms`);

    // Zero console errors or uncaught page exceptions throughout entire E2E run
    assert.deepEqual(page.errors, [], `Uncaught browser errors: ${JSON.stringify(page.errors)}`);
  });
});

describe("culse E2E I18N", () => {
  const ua = async () => page.eval(`return navigator.userAgent;`);
  const setBrowserLangs = async (acceptLanguage) => {
    await page.send("Emulation.setUserAgentOverride", { userAgent: await ua(), acceptLanguage });
  };
  const state = () => page.eval(`
    const m = document.querySelector(".sel-t > button");
    return {
      lang: document.documentElement.lang,
      search: document.getElementById("culse-search")?.placeholder ?? null,
      mark: m ? m.textContent.trim() : null,
      pref: localStorage.getItem(${JSON.stringify(LANG_KEY)})
    };
  `);
  const pick = async (index) => {
    await page.click(".sel-t > button");
    await page.waitFor("document.querySelector('.sel-t .sel-m')");
    await page.eval(`
      const li = document.querySelectorAll(".sel-t .sel-m li")[${index}];
      li.dispatchEvent(new PointerEvent("pointerdown", { bubbles: true, cancelable: true }));
    `);
    await sleep(80);
  };

  before(async () => {
    hub.setAdmin(false);
    await page.setViewport(1440, 900, 2);
    await page.goto(hub.url);
    await page.eval(`localStorage.removeItem(${JSON.stringify(LANG_KEY)});`);
  });

  after(async () => {
    await page.send("Emulation.setUserAgentOverride", { userAgent: await ua() });
  });

  test("E2E-I18N-01: follows the browser's language list; English when neither language is listed", async () => {
    const cases = [
      ["en-US,en;q=0.9", "en", "Search"],
      ["zh-CN,zh;q=0.9", "zh-CN", "搜索"],
      ["zh-TW", "zh-CN", "搜索"],
      ["ja,zh-CN;q=0.8,en;q=0.5", "zh-CN", "搜索"],
      ["de-DE,de;q=0.9,fr;q=0.8", "en", "Search"]
    ];
    for (const [accept, tag, search] of cases) {
      await setBrowserLangs(accept);
      await page.goto(hub.url);
      await page.waitFor("document.querySelectorAll('.nc').length >= 10");
      const st = await state();
      assert.equal(st.lang, tag, `<html lang> for browser languages "${accept}"`);
      assert.equal(st.search, search, `search placeholder for browser languages "${accept}"`);
      assert.equal(st.pref, null, "detection must not store a choice");
    }
  });

  test("E2E-I18N-02: the head menu switches in place, nothing in the head moves, and the choice survives a reload", async () => {
    await setBrowserLangs("zh-CN,zh;q=0.9");
    await page.goto(hub.url);
    await page.waitFor("document.querySelectorAll('.nc').length >= 10");
    const headBoxes = () => page.eval(`
      // The labelled sign-in link may change width with its words; the square buttons and the head itself may not.
      return [...document.querySelectorAll(".hd, .hd .brand, .hd-r > button.sq, .sel-t > button")].map((el) => {
        const r = el.getBoundingClientRect();
        return [Math.round(r.top), Math.round(r.width), Math.round(r.height)].join(",");
      });
    `);
    const before = await headBoxes();
    assert.equal((await state()).mark, "中");

    await pick(2); // English
    let st = await state();
    assert.deepEqual([st.lang, st.search, st.mark, st.pref], ["en", "Search", "EN", "en"]);
    assert.deepEqual(await headBoxes(), before, "switching language must not resize the head or its square buttons");
    // Memoised cards and live parts rendered again in English without a reload
    const left = await page.eval(`${LEFTOVER_CJK_FN} return leftoverCjk();`);
    assert.deepEqual(left, [], `Chinese copy left on the board after switching to English: ${JSON.stringify(left)}`);

    await page.goto(hub.url);
    await page.waitFor("document.querySelectorAll('.nc').length >= 10");
    st = await state();
    assert.deepEqual([st.lang, st.pref], ["en", "en"], "a chosen language outlives a reload and the browser's own list");

    await pick(0); // back to the browser's language
    st = await state();
    assert.deepEqual([st.lang, st.search, st.mark, st.pref], ["zh-CN", "搜索", "中", null]);

    // Escape closes the menu without choosing anything
    await page.click(".sel-t > button");
    await page.waitFor("document.querySelector('.sel-t .sel-m')");
    // (a synthetic key: CDP key events do not reach document listeners in headless Chromium;
    // the menu listens from its first frame on, so give it that frame)
    await sleep(50);
    await page.eval(`document.activeElement.dispatchEvent(new KeyboardEvent("keydown", { key: "Escape", bubbles: true }));`);
    await sleep(40);
    assert.equal(await page.eval(`return !!document.querySelector(".sel-t .sel-m");`), false, "Escape must close the language menu");
    assert.equal((await state()).pref, null);
  });

  test("E2E-I18N-03: English leaves no Chinese UI copy on any route, open calendar and fold included", async () => {
    await setBrowserLangs("en-US,en;q=0.9");
    await page.eval(`localStorage.removeItem(${JSON.stringify(LANG_KEY)});`);
    const check = async (label) => {
      const left = await page.eval(`${LEFTOVER_CJK_FN} return leftoverCjk();`);
      assert.deepEqual(left, [], `Chinese copy left on ${label}: ${JSON.stringify(left)}`);
    };

    hub.setAdmin(false);
    await page.goto(`${hub.url}/login`);
    await page.waitFor("document.querySelector('.login')");
    await check("login");

    hub.setAdmin(true);
    await page.goto(hub.url);
    await page.waitFor("document.querySelectorAll('.nc').length >= 10");
    await check("board (cards)");
    await page.click(".bar-h .seg button:nth-of-type(2)");
    await sleep(60);
    await check("board (list)");
    await page.click(".bar-h .seg button:nth-of-type(1)");

    await page.click(".nc");
    await page.waitFor("document.querySelectorAll('.chart-cv canvas').length === 4");
    await check("detail");

    for (const path of ["/admin/nodes", "/admin/add", "/admin/alerts", "/admin/settings"]) {
      await page.goto(`${hub.url}${path}`);
      await page.waitFor("document.querySelector('.ph h1')");
      await sleep(60);
      await check(path);
    }

    await page.goto(`${hub.url}/admin/nodes`);
    await page.waitFor("document.querySelector('.tbl.stack')");
    await page.click(".tbl.stack a.btn");
    await page.waitFor("document.querySelector('.fold-b')");
    await page.click(".fold-b");
    await page.click(".date-b");
    await page.waitFor("document.querySelector('.cal')");
    await check("node editor (fold + calendar open)");
    const cal = await page.eval(`return document.querySelector(".cal-t").textContent;`);
    assert.match(cal, /^[A-Z][a-z]+ \d{4}$/, `calendar title in English: ${cal}`);

    hub.setAdmin(false);
    await page.send("Emulation.setUserAgentOverride", { userAgent: await ua() });
  });
});
