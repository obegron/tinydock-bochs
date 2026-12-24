"use strict";
// node --test tinydock/test-store.cjs
const { test } = require("node:test"), assert = require("node:assert");
const { setTimeout: sleep } = require("node:timers/promises");
const { Store, Shared, sameCode } = require("./jit/store.cjs");
const MB = 1 << 20;
const code = (offset, ...b) => Uint8Array.from([offset & 255, offset >> 8, b.length, 0, ...b, 0, 0, 0, 0]);
const page = (offset, ...b) => { const p = new Uint8Array(4096); p.set(b, offset); return p; };
const entry = (key, bytes, size = 100) => ({ module: null, used: 8, size, regions: [{ key, bytes }] });

test("sameCode compares every part", () => {
  const two = Uint8Array.from([1, 0, 2, 0, 7, 8, 0, 1, 1, 0, 9, 0, 0, 0, 0]), p = page(1, 7, 8); p[256] = 9;
  assert.ok(sameCode(two, p)); p[256] = 8; assert.ok(!sameCode(two, p)); p[256] = 9; p[2] = 0; assert.ok(!sameCode(two, p));
});
test("a VM finds what others made, before and after it came, only for its own code and env", async () => {
  const store = new Store(), a = new Shared(store.port(), "x"); a.add(entry(5, code(16, 1, 2)));
  await sleep(20);
  const b = new Shared(store.port(), "x"), other = new Shared(store.port(), "y");
  await sleep(20);
  assert.ok(b.find(5, page(16, 1, 2))); assert.ok(!b.find(5, page(16, 1, 3))); assert.ok(!b.find(6, page(16, 1, 2)));
  assert.ok(!other.has(5)); assert.ok(!a.has(5));
  a.add(entry(5, code(16, 1, 3))); a.add(entry(5, code(16, 1, 3))); await sleep(20);
  assert.ok(b.find(5, page(16, 1, 3))); assert.ok(b.find(5, page(16, 1, 2)));
  assert.equal(store.report().entries, 2); // the same code once
});
test("above the limit what was used longest ago goes, also in the VMs", async () => {
  const store = new Store({ limit: 1 }), a = new Shared(store.port(), "x"), b = new Shared(store.port(), "x");
  for (let k = 1; k <= 4; k++) a.add(entry(k, code(0, k), MB / 4));
  await sleep(20); b.used(b.find(1, page(0, 1))); await sleep(20);
  a.add(entry(5, code(0, 5), MB / 4)); a.add(entry(6, code(0, 6), MB / 4 + 1)); await sleep(20);
  assert.deepEqual([1, 2, 3, 4, 5, 6].map(k => b.has(k)), [true, false, true, true, true, false]);
  assert.deepEqual([b.entries.size, b.places.size, store.places.size, store.report().bytes], [4, 4, 4, MB]);
});
test("a closed VM is forgotten, and ports do not keep the process", async () => {
  const store = new Store(), port = store.port(), a = new Shared(port, "x"); await sleep(20);
  assert.equal(store.report().vms, 1); port.close(); await sleep(20); assert.equal(store.report().vms, 0);
});
