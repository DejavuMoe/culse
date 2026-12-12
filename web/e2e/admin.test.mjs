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
    const reissueBtn = `${SEC(4)} .arm`;
    const keep = "Edited name";
    await setInput(`${SEC(1)} .field:nth-child(2) input`, keep);
    const geometry = () => page.eval(`
      const box = (el) => { const r = el.getBoundingClientRect(); return [r.left, r.top, r.width, r.height].map((v) => Math.round(v * 10) / 10); };
      return [".ph", ".sheet-f", ".sheet-f .btn.primary", ".sheet-f .arm", "section.sec:nth-of-type(4)"].map((s) => box(document.querySelector(".pane.sheet " + s) || document.querySelector(s)));
    `);
    const idle = await geometry();
    const before = hub.requests.length;

    // First press arms: red, nothing sent, nothing moves
    await page.click(reissueBtn);
    await page.waitFor(`document.querySelector(${JSON.stringify(reissueBtn)}).classList.contains("armed")`);
    assert.equal(hub.requests.length, before, "the first press only arms the button");
    assert.deepEqual(await geometry(), idle, "arming moves nothing");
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
});

void MOCK_PASSWORD;
