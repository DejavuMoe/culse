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
});

void MOCK_PASSWORD;
