import assert from "node:assert/strict";
import { afterEach, test } from "node:test";
import { jsonReq } from "../../src/api.ts";

const realFetch = globalThis.fetch;
afterEach(() => { globalThis.fetch = realFetch; });

const answer = (init) => new Promise((resolve) => {
  globalThis.fetch = async (_url, req) => {
    resolve(req);
    return new Response("{}", { status: 200 });
  };
  jsonReq("/x", init);
});

test("a request carries the JSON content type by default", async () => {
  const req = await answer({ method: "POST", body: "{}" });
  assert.equal(req.headers.get("Content-Type"), "application/json");
  assert.equal(req.credentials, "same-origin");
});

test("headers a caller passes are added to the content type, not instead of it", async () => {
  const req = await answer({ method: "POST", body: "{}", headers: { "X-Probe": "1" } });
  assert.equal(req.headers.get("Content-Type"), "application/json");
  assert.equal(req.headers.get("X-Probe"), "1");
});

test("a caller may still choose its own content type", async () => {
  const req = await answer({ method: "POST", body: "x", headers: { "Content-Type": "text/plain" } });
  assert.equal(req.headers.get("Content-Type"), "text/plain");
});
