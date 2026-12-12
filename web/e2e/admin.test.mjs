/**
 * culse back office: behaviour of the admin sheets against the mock hub (which keeps what is written and
 * follows the shared hub contracts). Layout invariants of the admin pages live in ui-ux.test.mjs.
 * Runs once per UI language, like that suite.
 */
import assert from "node:assert/strict";
import { after, before, describe, test } from "node:test";
import { launchBrowser } from "./cdp.mjs";
import { MOCK_PASSWORD, startMockHub } from "./mock-hub.mjs";

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const LANGS = (process.env.CULSE_E2E_LANGS || "zh,en").split(",").map((l) => l.trim()).filter(Boolean);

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

/** Opens an admin route fresh in `lang` at `w` wide and waits for its sheet. */
async function open(path, lang, w = 1440, ready = ".pane.sheet, .tbl.stack") {
  hub.setAdmin(true);
  await page.setViewport(w, w <= 760 ? 812 : 900, 2);
  await page.goto(hub.url);
  await page.eval(`localStorage.setItem("culse.lang", ${JSON.stringify(lang)});`);
  await page.goto(`${hub.url}${path}`);
  await page.waitFor(`document.querySelector(${JSON.stringify(ready)})`);
  await sleep(60);
}

/** Types into an input the way a user would: the value changes and an input event follows. */
const setInput = (sel, v) => page.eval(`
  const inp = document.querySelector(${JSON.stringify(sel)});
  if (!inp) throw new Error("no input " + ${JSON.stringify(sel)});
  Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, "value").set.call(inp, ${JSON.stringify(v)});
  inp.dispatchEvent(new Event("input", { bubbles: true }));
`);
const value = (sel) => page.eval(`return document.querySelector(${JSON.stringify(sel)}).value;`);
const bytes = (s) => new TextEncoder().encode(s).length;
const text = (sel) => page.eval(`return document.querySelector(${JSON.stringify(sel)})?.textContent.trim() ?? null;`);

/** Waits until an element has stopped moving, so a click lands where it was aimed. */
async function settled(sel) {
  let last = "";
  for (let i = 0; i < 40; i++) {
    const now = await page.eval(`const r = document.querySelector(${JSON.stringify(sel)}).getBoundingClientRect(); return [r.left, r.top, r.width, r.height].join();`);
    if (now === last) return;
    last = now;
    await sleep(80);
  }
}

const SEC = (n) => `.pane.sheet section.sec:nth-of-type(${n})`;
const SAVE = ".sheet-f .btn.primary";

for (const LANG of LANGS) describe(`culse back office [${LANG}]`, () => {
  before(() => hub.reset());

  test("E2E-AD-01: text inputs stop at the hub's buffer sizes in bytes, not characters", async () => {
    await open("/admin/nodes/de-01", LANG);
    const cjk = (n) => "测".repeat(n);
    await setInput(`${SEC(1)} .field:nth-child(2) input`, cjk(40));
    await setInput(`${SEC(1)} .field:nth-child(5) input`, cjk(60));
    await setInput(`${SEC(1)} .field:nth-child(6) input`, `${cjk(10)}${"a".repeat(130)}`);
    const name = await value(`${SEC(1)} .field:nth-child(2) input`);
    const pub = await value(`${SEC(1)} .field:nth-child(5) input`);
    const priv = await value(`${SEC(1)} .field:nth-child(6) input`);
    assert.equal(bytes(name), 63, `a node name holds 63 bytes: ${bytes(name)}`);
    assert.equal(name, cjk(21));
    assert.equal(bytes(pub), 126, "a remark holds at most 127 bytes, cut on a character");
    assert.equal(priv, `${cjk(10)}${"a".repeat(97)}`);

    // The prefix the hub stores is what the form sends
    await page.click(SAVE);
    await page.waitFor("document.querySelector('.sheet-f .btn.primary.is-done')");
    const sent = hub.requests.at(-1);
    assert.equal(sent.path, "/api/admin/nodes");
    assert.ok(bytes(sent.body.name) <= 63 && bytes(sent.body.public_remark) <= 127 && bytes(sent.body.private_remark) <= 127);

    // Site title and TCPing target names
    await open("/admin/settings", LANG);
    await setInput(`${SEC(1)} .field input`, cjk(30));
    assert.equal(bytes(await value(`${SEC(1)} .field input`)), 63);
    await setInput(".tg-new input.n", cjk(30));
    assert.equal(bytes(await value(".tg-new input.n")), 45, "a target name holds 47 bytes: 15 CJK characters");
    await setInput(".tg-new input.h", "h".repeat(200));
    assert.equal((await value(".tg-new input.h")).length, 127);
  });

  test("E2E-AD-02: a quota above 1048576 GiB is refused in the form and never sent", async () => {
    await open("/admin/nodes/de-02", LANG); // no quota yet: the unit is GiB
    const quota = `${SEC(3)} .combo input.input`;
    const before = hub.requests.length;
    await setInput(quota, "1048577");
    await page.click(SAVE);
    await page.waitFor("document.querySelector('.sheet-f .note.err')");
    assert.equal(await page.eval(`return document.querySelector(${JSON.stringify(quota)}).getAttribute("aria-invalid");`), "true");
    assert.match(await text(".sheet-f .note.err"), /1048576/);
    assert.equal(hub.requests.length, before, "an invalid quota is not sent");
    await setInput(quota, "1048576");
    await page.waitFor(`document.querySelector(${JSON.stringify(quota)}).getAttribute("aria-invalid") !== "true"`);
    await page.click(SAVE);
    await page.waitFor("document.querySelector('.sheet-f .btn.primary.is-done')");
    assert.equal(hub.requests.at(-1).body.traffic_quota_gb, 1048576);
  });

  test("E2E-AD-03: the TCPing targets live on the Settings page, the Alerts page keeps channels and thresholds", async () => {
    await open("/admin/alerts", LANG);
    assert.equal(await page.eval(`return document.querySelectorAll(".tg").length;`), 0, "no targets list on Alerts");
    assert.equal(await page.eval(`return document.querySelectorAll("form.sheet section.sec, .pane.sheet section.sec").length;`), 2, "Alerts: channels and thresholds");

    await open("/admin/settings", LANG);
    assert.equal(await page.eval(`return document.querySelectorAll(".tg > .tg-r:not(.tg-h):not(.tg-new)").length;`), 4);
    assert.match(await text(".sec.list > h2"), /TCPing/);

    // Add one through the new row, then remove it with the armed button
    await setInput(".tg-new input.h", "9.9.9.9");
    await page.click(".tg-new button[type=submit]");
    await page.waitFor("document.querySelectorAll('.tg > .tg-r:not(.tg-h):not(.tg-new)').length === 5");
    assert.equal(hub.requests.at(-1).body.targets.length, 5);
    assert.equal(hub.requests.at(-1).body.targets[4].host, "9.9.9.9");
    await page.eval(`document.querySelectorAll(".tg > .tg-r:not(.tg-h):not(.tg-new)")[4].querySelector(".arm").click();`);
    await sleep(400);
    await page.eval(`document.querySelectorAll(".tg > .tg-r:not(.tg-h):not(.tg-new)")[4].querySelector(".arm").click();`);
    await page.waitFor("document.querySelectorAll('.tg > .tg-r:not(.tg-h):not(.tg-new)').length === 4");
  });

  test("E2E-AD-04: the test notification sends the form's values, waits for the hub's verdict and answers in place", async () => {
    hub.reset();
    hub.setAlertTestDelay(700);
    await open("/admin/alerts", LANG);
    const words = LANG === "en"
      ? { none: /Fill in Telegram or a webhook/, token: /Telegram rejected this token/, down: /Cannot reach the webhook/, notFound: /webhook address does not exist/ }
      : { none: /先填写 Telegram 或 Webhook/, token: /Telegram 拒绝了这个 Token/, down: /连不上 Webhook/, notFound: /Webhook 地址不存在/ };
    const TEST_BTN = ".sheet-f > button:first-child";
    const fields = { tgToken: `${SEC(1)} .field:nth-child(1) input`, tgChat: `${SEC(1)} .field:nth-child(2) input`, wh: `${SEC(1)} .field:nth-child(3) input` };
    const foot = () => page.eval(`
      const f = document.querySelector(".sheet-f").getBoundingClientRect();
      const box = (el) => { const r = el.getBoundingClientRect(); return [r.left, r.top, r.width, r.height].map((v) => Math.round(v * 10) / 10); };
      return { f: box(document.querySelector(".sheet-f")), test: box(document.querySelector(${JSON.stringify(TEST_BTN)})), save: box(document.querySelector(${JSON.stringify(SAVE)})) };
    `);
    const idle = await foot();

    // No channel anywhere: the hub says so, in the row
    await page.click(TEST_BTN);
    await page.waitFor("document.querySelector('.sheet-f .note.err')");
    assert.match(await text(".sheet-f .note.err"), words.none);
    assert.deepEqual(hub.requests.at(-1).body, {}, "an empty form sends nothing, the saved values apply");

    // A bad token: busy while the hub works, then the Telegram verdict at the button; nothing was saved
    await setInput(fields.tgToken, "bad");
    await setInput(fields.tgChat, "12345");
    const writes = hub.requests.filter((r) => r.path === "/api/admin/settings").length;
    await page.click(TEST_BTN);
    await page.waitFor(`document.querySelector(${JSON.stringify(TEST_BTN)}).getAttribute("aria-busy") === "true"`);
    const busy = await foot();
    await page.waitFor("document.querySelector('.sheet-f .note.err')");
    assert.match(await text(".sheet-f .note.err"), words.token);
    assert.deepEqual(hub.requests.at(-1).body, { telegram_bot_token: "bad", telegram_chat_id: "12345" }, "unsaved values are what is tested");
    assert.equal(hub.requests.filter((r) => r.path === "/api/admin/settings").length, writes, "a test saves nothing");
    const failed = await foot();
    for (const k of ["f", "test", "save"]) {
      assert.deepEqual(busy[k], idle[k], `${k} must not move while the test runs`);
      assert.deepEqual(failed[k], idle[k], `${k} must not move when the verdict is an error`);
    }

    // A webhook that cannot be reached, one that does not exist
    await setInput(fields.tgToken, "");
    await setInput(fields.tgChat, "");
    await setInput(fields.wh, "https://hooks.down.example/x");
    await page.click(TEST_BTN);
    await page.waitFor(`/${words.down.source}/.test(document.querySelector('.sheet-f .note.err')?.textContent || "")`);
    await setInput(fields.wh, "https://hooks.example/404");
    await page.click(TEST_BTN);
    await page.waitFor(`/${words.notFound.source}/.test(document.querySelector('.sheet-f .note.err')?.textContent || "")`);

    // A good one: the check answers in the button, the error is gone, and a hub that reports `ok` is believed
    await setInput(fields.wh, "https://hooks.example/ok");
    await page.click(TEST_BTN);
    await page.waitFor(`document.querySelector(${JSON.stringify(TEST_BTN)}).classList.contains("is-done")`);
    assert.equal(await page.eval(`return document.querySelectorAll(".sheet-f .note.err").length;`), 0);
    assert.deepEqual((await foot()).save, idle.save);
    await sleep(2200);
    assert.equal(await page.eval(`return document.querySelector(${JSON.stringify(TEST_BTN)}).classList.contains("is-done");`), false, "the check goes after two seconds");

    // A test already running when the page opens is followed to its end
    hub.setAlertTestDelay(1200);
    const started = await fetch(`${hub.url}/api/admin/alerts/test`, { method: "POST", body: JSON.stringify({ webhook_url: "https://hooks.example/404" }) });
    assert.equal(started.status, 200);
    await open("/admin/alerts", LANG);
    await page.waitFor(`document.querySelector(${JSON.stringify(TEST_BTN)}).getAttribute("aria-busy") === "true"`);
    await page.waitFor(`/${words.notFound.source}/.test(document.querySelector('.sheet-f .note.err')?.textContent || "")`);
    hub.reset();
  });

  test("E2E-AD-05: reissuing a token is an armed two-press, shows the install step with the new token, and keeps unsaved edits", async () => {
    hub.reset();
    await open("/admin/nodes/de-01", LANG);
    const reissueBtn = ".sheet-f .arm-g > .arm-w:nth-child(2) .arm";
    const deleteBtn = ".sheet-f .arm-g > .arm-w:nth-child(1) .arm";
    const keep = "Edited name";
    await setInput(`${SEC(1)} .field:nth-child(2) input`, keep);
    const geometry = () => page.eval(`
      const box = (el) => { const r = el.getBoundingClientRect(); return [r.left, r.top, r.width, r.height].map((v) => Math.round(v * 10) / 10); };
      return [".ph", ".sheet-f", ".sheet-f .btn.primary", ${JSON.stringify(deleteBtn)}, ${JSON.stringify(reissueBtn)}].map((s) => box(document.querySelector(s)));
    `);
    const idle = await geometry();
    const before = hub.requests.length;

    // First press arms: red, nothing sent, nothing moves
    await page.click(reissueBtn);
    await page.waitFor(`document.querySelector(${JSON.stringify(reissueBtn)}).classList.contains("armed")`);
    assert.equal(hub.requests.length, before, "the first press only arms the button");
    assert.deepEqual(await geometry(), idle, "arming moves nothing");
    await page.waitFor(`document.querySelector(".sheet-f .note").textContent.length > 0`);
    assert.equal(await text(".sheet-f .note"), LANG === "en" ? "The agent disconnects at once, the old token stops working" : "Agent 立即断开，旧 Token 失效", "the hint is read in the note slot");
    // Arming the other button moves nothing either
    await page.click(deleteBtn);
    await page.waitFor(`document.querySelector(${JSON.stringify(deleteBtn)}).classList.contains("armed")`);
    assert.deepEqual(await geometry(), idle, "arming delete moves nothing");
    // Standing down again (Escape) sends nothing either
    await page.eval(`document.dispatchEvent(new KeyboardEvent("keydown", { key: "Escape", bubbles: true }));`);
    await page.waitFor(`!document.querySelector(${JSON.stringify(reissueBtn)}).classList.contains("armed")`);

    // A failure stays at the editor, in the footer note
    hub.fault("POST", /\/token$/, 500, "token_failed");
    await page.click(reissueBtn);
    await sleep(400);
    await page.click(reissueBtn);
    await page.waitFor("document.querySelector('.sheet-f .note.err')");
    assert.match(await text(".sheet-f .note.err"), LANG === "en" ? /could not create a token/ : /没能生成 Token/);
    assert.equal(await page.eval(`return !!document.querySelector(".codebox");`), false);
    assert.deepEqual(await geometry(), idle, "a failure moves nothing");

    // The second press, after the guard time, reissues: the install step shows the new token
    await page.click(reissueBtn);
    await sleep(400);
    await page.click(reissueBtn);
    await page.waitFor("document.querySelector('.codebox')");
    assert.match(await text(".codebox"), /--token reissued-de-01-1/);
    assert.equal(hub.requests.at(-1).path, "/api/admin/nodes/de-01/token");
    assert.match(await text(".codebox"), /--hub ws:\/\/127\.0\.0\.1:\d+\/ws\/agent/);
    assert.ok(await page.eval(`return document.querySelector(".pane.sheet .copy, .sheet-f .btn.swap") !== null;`), "a copy button is there");

    // Done returns to the editor with the edit still in it
    await page.eval(`[...document.querySelectorAll(".sheet-f button.btn.primary")].at(-1).click();`);
    await page.waitFor("!document.querySelector('.codebox')");
    assert.equal(await value(`${SEC(1)} .field:nth-child(2) input`), keep, "unsaved edits survive the install step");
    hub.reset();
  });

  test("E2E-AD-06: Save is quiet until something differs; leaving with changes is held in the footer row and moves nothing", async () => {
    hub.reset();
    const NAME = `${SEC(1)} .field:nth-child(2) input`;
    const quiet = () => page.eval(`return document.querySelector(${JSON.stringify(SAVE)}).getAttribute("aria-disabled") === "true";`);
    const here = () => page.eval(`return location.pathname;`);
    const prevented = () => page.eval(`const ev = new Event("beforeunload", { cancelable: true }); window.dispatchEvent(ev); return ev.defaultPrevented;`);
    const geometry = () => page.eval(`
      const box = (el) => { const r = el.getBoundingClientRect(); return [r.left, r.top, r.width, r.height].map((v) => Math.round(v * 10) / 10); };
      const q = (s) => document.querySelector(s);
      return { foot: box(q(".sheet-f")), del: q(".sheet-f .arm") ? box(q(".sheet-f .arm")) : null, save: box(q(${JSON.stringify(SAVE)})), pane: box(q(".pane.sheet")), over: document.documentElement.scrollWidth - innerWidth };
    `);
    const discardBtn = ".sheet-f > .discard";
    const nav = (tab) => `.nav a[href="/admin/${tab}"]`;
    // The guard registers after the next paint: wait for it before navigating
    const guarded = () => page.waitFor(`(() => { const ev = new Event("beforeunload", { cancelable: true }); window.dispatchEvent(ev); return ev.defaultPrevented; })()`);

    // Clean: quiet, focusable, silent, and nothing holds the page
    await open("/admin/nodes/de-01", LANG);
    assert.equal(await quiet(), true, "Save is quiet while nothing differs");
    assert.equal(await page.eval(`const b = document.querySelector(${JSON.stringify(SAVE)}); b.focus(); return document.activeElement === b;`), true, "a quiet Save can still be focused");
    const sent = hub.requests.length;
    await page.click(SAVE);
    await page.eval(`document.querySelector("form.sheet").requestSubmit();`);
    await sleep(80);
    assert.equal(hub.requests.length, sent, "a quiet Save sends nothing, by click or by Enter");
    assert.equal(await prevented(), false, "a clean sheet does not hold the tab");
    await page.click(nav("alerts"));
    await page.waitFor("location.pathname === '/admin/alerts'");

    // Dirty: Save wakes, the tab is held, a navigation is held in the footer row without moving anything
    await open("/admin/nodes/de-01", LANG);
    const g0 = await geometry();
    await setInput(NAME, "Probe node");
    await page.waitFor(`document.querySelector(${JSON.stringify(SAVE)}).getAttribute("aria-disabled") !== "true"`);
    await page.waitFor(`(() => { const ev = new Event("beforeunload", { cancelable: true }); window.dispatchEvent(ev); return ev.defaultPrevented; })()`);
    assert.deepEqual(await geometry(), g0, "a Save that wakes up moves nothing");
    await page.click(nav("alerts"));
    await page.waitFor("document.querySelector('.sheet-f .note.held')");
    assert.equal(await here(), "/admin/nodes/de-01", "the navigation is held");
    assert.match(await text(".sheet-f .note.held"), LANG === "en" ? /^Unsaved changes$/ : /^有未保存的修改$/);
    const g1 = await geometry();
    for (const k of ["foot", "del", "save", "pane"]) assert.deepEqual(g1[k], g0[k], `${k} must not move when the row asks about leaving`);
    const rects = await page.eval(`
      const r = (s) => { const b = document.querySelector(s).getBoundingClientRect(); return { l: b.left, r: b.right, t: b.top, b: b.bottom }; };
      return { del: r(".sheet-f .arm"), note: r(".sheet-f .note"), discard: r(${JSON.stringify(discardBtn)}), save: r(${JSON.stringify(SAVE)}) };
    `);
    assert.ok(rects.del.r <= rects.note.l + 0.5 && rects.note.r <= rects.discard.l + 0.5 && rects.discard.r <= rects.save.l + 0.5, `the row's parts sit side by side: ${JSON.stringify(rects)}`);

    // Escape puts the question away; the sheet and its edit are untouched
    await sleep(80);
    await page.eval(`document.dispatchEvent(new KeyboardEvent("keydown", { key: "Escape", bubbles: true }));`);
    await page.waitFor("!document.querySelector('.sheet-f .note.held')");
    assert.equal(await value(NAME), "Probe node");
    assert.deepEqual(await geometry(), g0);

    // Discard goes where the click was headed, and the edit is gone
    await page.click(nav("alerts"));
    await page.waitFor("document.querySelector('.sheet-f .note.held')");
    await page.click(discardBtn);
    await page.waitFor("location.pathname === '/admin/alerts'");
    assert.equal(await prevented(), false, "after discarding nothing holds the tab");
    await page.click(".nav a[href='/admin/nodes']");
    await page.waitFor("document.querySelector('.tbl.stack')");

    // Save from the question saves, then goes on
    await open("/admin/nodes/de-01", LANG);
    await setInput(NAME, "Saved from the row");
    await guarded();
    await page.click(nav("settings"));
    await page.waitFor("document.querySelector('.sheet-f .note.held')");
    await page.click(SAVE);
    await page.waitFor("location.pathname === '/admin/settings'");
    assert.equal(hub.requests.filter((r) => r.path === "/api/admin/nodes").at(-1).body.name, "Saved from the row");
    await open("/admin/nodes/de-01", LANG);
    assert.equal(await value(NAME), "Saved from the row");
    assert.equal(await quiet(), true, "right after loading what was saved, Save is quiet again");

    // A plain save answers in the button, then is quiet again; "4.50" is the same price as 4.5
    await setInput(NAME, "Saved twice");
    await page.waitFor(`document.querySelector(${JSON.stringify(SAVE)}).getAttribute("aria-disabled") !== "true"`);
    await page.click(SAVE);
    await page.waitFor(`document.querySelector(${JSON.stringify(SAVE)}).classList.contains("is-done")`);
    assert.equal(await quiet(), false, "the check after saving is not dimmed");
    await sleep(2300);
    assert.equal(await quiet(), true);
    assert.equal(await prevented(), false);
    const price = `${SEC(2)} .combo input.input`;
    const was = await value(price);
    await setInput(price, `${Number(was) || 4.5}0`);
    assert.equal(await quiet(), true, "writing a number another way is no change");
    await setInput(price, "");
    await page.waitFor(`document.querySelector(${JSON.stringify(SAVE)}).getAttribute("aria-disabled") !== "true"`);

    // The same on the other two sheets
    await open("/admin/alerts", LANG);
    assert.equal(await quiet(), true);
    await setInput(`${SEC(1)} .field:nth-child(2) input`, "-100200");
    await guarded();
    await page.click(nav("settings"));
    await page.waitFor("document.querySelector('.sheet-f .note.held')");
    await page.click(discardBtn);
    await page.waitFor("location.pathname === '/admin/settings'");
    await page.waitFor("document.querySelector('.tg')");
    assert.equal(await quiet(), true);
    await setInput(`${SEC(1)} .field input`, "culse two");
    await page.waitFor(`document.querySelector(${JSON.stringify(SAVE)}).getAttribute("aria-disabled") !== "true"`);
    await settled(SAVE);
    await page.click(SAVE);
    await page.waitFor(`document.querySelector(${JSON.stringify(SAVE)}).classList.contains("is-done")`);
    await sleep(2300);
    assert.equal(await quiet(), true);
    hub.reset();
  });

  test("E2E-AD-07: the current password fits the credential row at every width, is required and checked, and reveals on request", async () => {
    const ROW = ".fg.n3.long";
    const geom = () => page.eval(`
      // Page coordinates: focusing a field may scroll it into view, which moves nothing on the page itself
      const box = (el) => { const r = el.getBoundingClientRect(); return [r.left + scrollX, r.top + scrollY, r.width, r.height].map((v) => Math.round(v * 10) / 10); };
      const q = (s) => document.querySelector(s);
      return { foot: box(q(".sheet-f")), save: box(q(${JSON.stringify(SAVE)})), row: box(q(${JSON.stringify(ROW)})), over: document.documentElement.scrollWidth - innerWidth,
        fields: [...document.querySelectorAll(${JSON.stringify(ROW + " .field")})].map((f) => box(f)), inputs: [...document.querySelectorAll(${JSON.stringify(ROW + " .field input")})].map((i) => i.getBoundingClientRect().height) };
    `);

    // One row of three on wide screens, stacked on a phone: never a half-empty row
    for (const w of [1440, 1080, 900, 390]) {
      hub.reset();
      await open("/admin/settings", LANG, w);
      const g = await geom();
      assert.equal(g.fields.length, 3, "username, current and new password");
      assert.ok(g.over <= 0, `no horizontal overflow at ${w}: ${g.over}`);
      assert.ok(g.inputs.every((h) => h === 32), `32px controls at ${w}: ${g.inputs}`);
      const tops = new Set(g.fields.map((f) => f[1]));
      if (w > 760) {
        assert.equal(tops.size, 1, `the three share one row at ${w}`);
        const right = Math.max(...g.fields.map((f) => f[0] + f[2]));
        assert.ok(Math.abs(right - (g.row[0] + g.row[2])) <= 1, `the row is filled to its edge at ${w}`);
      } else {
        assert.equal(tops.size, 3, `stacked at ${w}`);
        assert.ok(g.fields.every((f) => Math.abs(f[2] - g.row[2]) <= 1), "each takes the full width");
      }
    }

    // Required: a credential change without the current password sends nothing and answers at the field
    hub.reset();
    await open("/admin/settings", LANG);
    const CUR = ".fg.n3.long .field:nth-child(2)";
    await setInput(`${ROW} .field:nth-child(3) input`, "brand-new-pass");
    await page.waitFor(`document.querySelector(${JSON.stringify(SAVE)}).getAttribute("aria-disabled") !== "true"`);
    const idle = await geom();
    const sent = hub.requests.length;
    await page.click(SAVE);
    await page.waitFor(`document.querySelector(${JSON.stringify(CUR + " .lb em.err")})`);
    assert.equal(hub.requests.length, sent, "nothing is sent without the current password");
    assert.equal(await page.eval(`return document.activeElement === document.querySelector(${JSON.stringify(CUR + " input")});`), true, "focus goes to the field");
    assert.equal(await text(".sheet-f .note.err"), null, "the footer does not repeat it");
    assert.deepEqual(await geom(), idle, "the error moves nothing");

    // Wrong: refused by the hub, shown at the field once, nothing changed
    await setInput(`${CUR} input`, "not-it");
    assert.equal(await text(CUR + " .lb em.err"), null, "typing clears the message");
    await page.click(SAVE);
    await page.waitFor(`document.querySelector(${JSON.stringify(CUR + " .lb em.err")})`);
    assert.equal(hub.requests.at(-1).body.current_password, "not-it");
    assert.equal(await text(".sheet-f .note.err"), null, "the footer does not repeat it");
    assert.deepEqual(await geom(), idle, "a refusal moves nothing");
    assert.equal(await value(`${ROW} .field:nth-child(3) input`), "brand-new-pass", "the typed values stay");

    // Right: saved, both password fields emptied
    await setInput(`${CUR} input`, MOCK_PASSWORD);
    await page.click(SAVE);
    await page.waitFor("document.querySelector('.sheet-f .btn.primary.is-done')");
    assert.equal(hub.requests.at(-1).body.current_password, MOCK_PASSWORD);
    assert.equal(hub.requests.at(-1).body.new_password, "brand-new-pass");
    assert.equal(await value(`${CUR} input`), "");
    assert.equal(await value(`${ROW} .field:nth-child(3) input`), "");

    // A change that leaves the sign-in alone needs no password
    await setInput(`${SEC(1)} .field input`, "Plain title");
    await page.click(SAVE);
    await page.waitFor("document.querySelector('.sheet-f .btn.primary.is-done')");
    assert.equal("current_password" in hub.requests.at(-1).body, false);
    hub.reset();

    // Reveal toggle: type, name and pressed state follow it; the control keeps its height
    await open("/admin/settings", LANG);
    const toggle = `${CUR} .rv-b`;
    const state = () => page.eval(`
      const i = document.querySelector(${JSON.stringify(CUR + " input")}), b = document.querySelector(${JSON.stringify(toggle)});
      return { type: i.type, label: b.getAttribute("aria-label"), pressed: b.getAttribute("aria-pressed"), h: i.getBoundingClientRect().height, w: i.getBoundingClientRect().width };
    `);
    const hidden = await state();
    assert.equal(hidden.type, "password");
    assert.equal(hidden.pressed, "false");
    assert.ok(hidden.label && hidden.label.length > 1);
    await setInput(`${CUR} input`, "visible?");
    await page.click(toggle);
    await page.waitFor(`document.querySelector(${JSON.stringify(CUR + " input")}).type === "text"`);
    const shown = await state();
    assert.equal(shown.pressed, "true");
    assert.notEqual(shown.label, hidden.label, "the name says what the next press does");
    assert.equal(shown.h, 32);
    assert.equal(shown.w, hidden.w);
    assert.equal(await value(`${CUR} input`), "visible?", "the text is kept");
    await page.click(toggle);
    await page.waitFor(`document.querySelector(${JSON.stringify(CUR + " input")}).type === "password"`);

    // The same toggle on the sign-in page, at its own 36px height
    hub.setAdmin(false);
    await page.goto(`${hub.url}/login`);
    await page.waitFor("document.querySelector('.login .rv-b')");
    const login = await page.eval(`
      const i = document.querySelector(".login .rv > input");
      return { h: i.getBoundingClientRect().height, type: i.type };
    `);
    assert.equal(login.h, 36);
    await page.click(".login .rv-b");
    await page.waitFor(`document.querySelector(".login .rv > input").type === "text"`);
    hub.setAdmin(true);
  });

  test("E2E-AD-08: the node list searches, a row opens its editor, and detail and editor link to each other", async () => {
    hub.reset();
    await open("/admin/nodes", LANG);
    const rows = () => page.eval(`return document.querySelectorAll(".tbl.stack tbody tr").length;`);
    const all = await rows();
    assert.ok(all >= 4);
    assert.equal(await page.eval(`return document.querySelector(".ph .r .search .input").getBoundingClientRect().height;`), 32, "the search matches the 32px controls");

    // The same field and shortcut as the board: "/" focuses it, Escape clears it
    await page.eval(`document.body.focus(); document.dispatchEvent(new KeyboardEvent("keydown", { key: "/", bubbles: true }));`);
    assert.equal(await page.eval(`return document.activeElement?.id;`), "culse-search");
    await page.eval(`document.dispatchEvent(new KeyboardEvent("keyup", { key: "/", bubbles: true }));`);
    await setInput("#culse-search", "DE-01");
    assert.equal(await rows(), 1, "an id, in any case");
    await setInput("#culse-search", "198.51.100.1");
    assert.ok((await rows()) >= 1 && (await rows()) < all, "an address");
    await setInput("#culse-search", "no-such-node");
    assert.equal(await rows(), 0);
    assert.ok(await text(".empty"), "an empty result says so");
    await page.eval(`document.querySelector("#culse-search").dispatchEvent(new KeyboardEvent("keydown", { key: "Escape", bubbles: true }));`);
    await page.waitFor(`document.querySelectorAll(".tbl.stack tbody tr").length === ${all}`);
    assert.equal(await value("#culse-search"), "");

    // Clicking a row opens its editor; its own controls keep their own jobs; a text selection is not a click
    await page.eval(`
      const r = document.querySelector(".tbl.stack tbody tr .sub");
      const range = document.createRange(); range.selectNodeContents(r);
      getSelection().removeAllRanges(); getSelection().addRange(range);
    `);
    await page.eval(`document.querySelector(".tbl.stack tbody tr .nm-n").dispatchEvent(new MouseEvent("click", { bubbles: true }));`);
    await sleep(150);
    assert.equal(await page.eval(`return location.pathname;`), "/admin/nodes", "ending a selection does not open the row");
    await page.eval(`getSelection().removeAllRanges();`);
    await setInput("#culse-search", "de-02");
    await page.click(".tbl.stack tbody tr .ip .cp");
    await sleep(150);
    assert.equal(await page.eval(`return location.pathname;`), "/admin/nodes", "copying an address does not open the row");
    await page.click(".tbl.stack tbody tr .nm-n");
    await page.waitFor(`location.pathname === "/admin/nodes/de-02"`);
    await page.waitFor("document.querySelector('.pane.sheet')");

    // Editor head -> public detail, detail head -> editor; a new node has no detail to link to
    assert.equal(await page.eval(`return document.querySelector(".ph .r a")?.getAttribute("href");`), "/node/de-02");
    await page.click(".ph .r a");
    await page.waitFor(`location.pathname === "/node/de-02"`);
    await page.waitFor("document.querySelector('.detail .ph .r a')");
    assert.equal(await page.eval(`return document.querySelector(".detail .ph .r a").getAttribute("href");`), "/admin/nodes/de-02");
    assert.equal(await page.eval(`return document.querySelector(".detail .ph .r a").getBoundingClientRect().height;`), 32);
    await page.click(".detail .ph .r a");
    await page.waitFor(`location.pathname === "/admin/nodes/de-02"`);
    await open("/admin/add", LANG, 1440, ".pane.sheet, .install");
    assert.equal(await page.eval(`return !!document.querySelector(".ph .r a");`), false);

    // A visitor sees no edit link on the detail page
    hub.setAdmin(false);
    await page.goto(`${hub.url}/node/de-02`);
    await page.waitFor("document.querySelector('.detail .ph')");
    assert.equal(await page.eval(`return !!document.querySelector(".detail .ph .r");`), false);
    hub.setAdmin(true);

    // A phone keeps the head on one line without overflow
    await open("/admin/nodes", LANG, 390);
    const head = await page.eval(`
      const ph = document.querySelector(".ph").getBoundingClientRect();
      const kids = [...document.querySelector(".ph").children].map((c) => c.getBoundingClientRect());
      return { h: ph.height, tops: kids.map((k) => Math.round(k.top)), over: document.documentElement.scrollWidth - innerWidth, search: document.querySelector(".ph .search").getBoundingClientRect().width };
    `);
    assert.equal(head.h, 36);
    assert.ok(head.over <= 0, `no overflow: ${JSON.stringify(head)}`);
    assert.ok(head.search >= 110, `the search stays usable: ${head.search}`);
  });

  test("E2E-AD-09: the calendar is one tab stop and moves by day, week and month from the keyboard", async () => {
    hub.reset();
    await open("/admin/nodes/de-01", LANG);
    const press = (key) => page.eval(`document.activeElement.dispatchEvent(new KeyboardEvent("keydown", { key: ${JSON.stringify(key)}, bubbles: true, cancelable: true }));`);
    const cursor = () => page.eval(`
      const a = document.activeElement;
      return { day: a.closest(".cal-g") ? a.textContent : null, title: document.querySelector(".cal-t")?.textContent, stops: document.querySelectorAll(".cal-g button[tabindex='0']").length };
    `);
    const input = ".date input.input";
    assert.equal(await value(input), "2027-06-15");
    await page.click(".date .date-b");
    await page.waitFor("document.activeElement.closest('.cal-g')");
    let c = await cursor();
    assert.equal(c.day, "15", "focus starts on the date shown");
    assert.equal(c.stops, 1, "the grid is a single tab stop");
    const title0 = c.title;

    await press("ArrowRight");
    await page.waitFor(`document.activeElement.textContent === "16"`);
    await press("ArrowDown");
    await page.waitFor(`document.activeElement.textContent === "23"`);
    await press("ArrowUp");
    await page.waitFor(`document.activeElement.textContent === "16"`);
    await press("ArrowLeft");
    await page.waitFor(`document.activeElement.textContent === "15"`);
    assert.equal((await cursor()).title, title0, "moving inside the month keeps the month");

    // Over the month's end the grid turns the page and keeps focus on the cursor
    await press("ArrowDown");
    await page.waitFor(`document.activeElement.textContent === "22"`);
    await press("ArrowDown");
    await page.waitFor(`document.activeElement.textContent === "29"`);
    await press("ArrowDown");
    await page.waitFor(`document.activeElement.textContent === "6" && document.querySelector(".cal-t").textContent !== ${JSON.stringify(title0)}`);
    await press("PageUp");
    await page.waitFor(`document.activeElement.textContent === "6" && document.querySelector(".cal-t").textContent === ${JSON.stringify(title0)}`);
    await press("PageDown");
    await page.waitFor(`document.activeElement.textContent === "6" && document.querySelector(".cal-t").textContent !== ${JSON.stringify(title0)}`);
    // 2027-07-06 is a Tuesday: Home is Monday the 5th, End Sunday the 11th
    await press("Home");
    await page.waitFor(`document.activeElement.textContent === "5"`);
    await press("End");
    await page.waitFor(`document.activeElement.textContent === "11"`);
    assert.equal((await cursor()).stops, 1);

    // Enter picks the day under the cursor and closes the calendar
    await page.eval(`document.activeElement.click();`);
    await page.waitFor(`!document.querySelector(".cal")`);
    assert.equal(await value(input), "2027-07-11");

    // A month end is clamped, not skipped: Jan 31 + PageDown lands on the last day of February
    await sleep(200); // the pick's own follow-up render must be over before typing over it
    await page.eval(`document.querySelector(".date input.input").focus();`);
    await setInput(input, "2027-01-31");
    await sleep(100); // the draft is state: let it render before Enter commits it
    await page.eval(`document.querySelector(".date input.input").dispatchEvent(new KeyboardEvent("keydown", { key: "Enter", bubbles: true, cancelable: true }));`);
    await page.waitFor(`document.querySelector(".date input.input").value === "2027-01-31"`);
    await page.click(".date .date-b");
    await page.waitFor(`document.activeElement.closest('.cal-g') && document.activeElement.textContent === "31"`);
    await press("PageDown");
    await page.waitFor(`document.activeElement.textContent === "28" && document.querySelector(".cal-t").textContent !== ${JSON.stringify(title0)}`);
    // Escape closes, and focus returns to the button that opened it
    await page.eval(`document.dispatchEvent(new KeyboardEvent("keydown", { key: "Escape", bubbles: true }));`);
    await page.waitFor(`!document.querySelector(".cal")`);
    assert.equal(await page.eval(`return document.activeElement.classList.contains("date-b");`), true);
    // Mouse use still works: the header's buttons turn the page without taking focus into the grid
    await page.click(".date .date-b");
    await page.waitFor("document.querySelector('.cal')");
    await page.click(".cal-h button[aria-label]:nth-of-type(2)");
    assert.equal(await page.eval(`return !!document.activeElement.closest(".cal-g");`), false, "paging by mouse keeps the focus where it was");
  });

  test("E2E-AD-05b: on a phone the idle footer keeps delete, reissue and save on one line", async () => {
    hub.reset();
    await open("/admin/nodes/de-01", LANG, 390);
    const r = await page.eval(`
      const q = (s) => document.querySelector(s).getBoundingClientRect();
      const f = q(".sheet-f"), d = q(".sheet-f .arm-g > .arm-w:nth-child(1) .arm"), i = q(".sheet-f .arm-g > .arm-w:nth-child(2) .arm"), v = q(${JSON.stringify(SAVE)});
      return { foot: [f.left, f.right, f.height], d: [d.left, d.right, d.top, d.height], i: [i.left, i.right, i.top, i.height], v: [v.left, v.right, v.top, v.height], over: document.documentElement.scrollWidth - innerWidth,
        labels: [...document.querySelectorAll(".sheet-f .arm .swap-a")].map((e) => e.scrollWidth <= e.clientWidth + 1) };
    `);
    assert.ok(r.over <= 0, `no horizontal overflow: ${r.over}`);
    assert.equal(r.d[2], r.i[2], "delete and reissue share a line");
    assert.equal(r.d[2], r.v[2], "and so does save");
    assert.ok(r.d[1] <= r.i[0] && r.i[1] <= r.v[0] && r.v[1] <= r.foot[1], `side by side without overlap: ${JSON.stringify(r)}`);
    assert.equal(r.d[3], 32);
    assert.equal(r.i[3], 32);
    hub.reset();
  });

  test("E2E-AD-06b: on a phone the held row keeps its height and its buttons in place", async () => {
    hub.reset();
    const geometry = () => page.eval(`
      const box = (el) => { const r = el.getBoundingClientRect(); return [r.left, r.top, r.width, r.height].map((v) => Math.round(v * 10) / 10); };
      const q = (s) => document.querySelector(s);
      return { foot: box(q(".sheet-f")), save: box(q(${JSON.stringify(SAVE)})), over: document.documentElement.scrollWidth - innerWidth };
    `);
    await open("/admin/nodes/de-01", LANG, 390);
    await setInput(`${SEC(1)} .field:nth-child(2) input`, "Probe node");
    await page.waitFor(`document.querySelector(${JSON.stringify(SAVE)}).getAttribute("aria-disabled") !== "true"`);
    await page.waitFor(`(() => { const ev = new Event("beforeunload", { cancelable: true }); window.dispatchEvent(ev); return ev.defaultPrevented; })()`);
    const g0 = await geometry();
    await page.click(".nav a[href='/admin/alerts']");
    await page.waitFor("document.querySelector('.sheet-f .note.held')");
    const g1 = await geometry();
    for (const k of ["foot", "save"]) assert.deepEqual(g1[k], g0[k], `${k} stays on a phone`);
    assert.ok(g1.over <= 0, `no horizontal overflow: ${g1.over}`);
    const parts = await page.eval(`
      const r = (s) => { const b = document.querySelector(s).getBoundingClientRect(); return { l: b.left, r: b.right, t: b.top, b: b.bottom }; };
      const note = document.querySelector(".sheet-f .note");
      return { note: r(".sheet-f .note"), discard: r(".sheet-f > .discard"), save: r(${JSON.stringify(SAVE)}), clipped: note.scrollWidth > note.clientWidth + 1 || note.scrollHeight > note.clientHeight + 1, dim: [note.scrollWidth, note.clientWidth, note.scrollHeight, note.clientHeight, note.textContent] };
    `);
    assert.ok(parts.note.r <= parts.discard.l + 0.5 && parts.discard.r <= parts.save.l + 0.5, `the row's parts sit side by side: ${JSON.stringify(parts)}`);
    assert.equal(parts.clipped, false, `the question fits in its slot: ${JSON.stringify(parts)}`);
    hub.reset();
  });
});

void MOCK_PASSWORD;
