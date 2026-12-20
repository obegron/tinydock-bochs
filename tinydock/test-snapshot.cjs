// Exercise the allocator in the actual WASM build, without booting a guest.
const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");
const test = require("node:test");

const dir = path.resolve(process.argv[2] || "tinydock/out");
const file = path.join(dir, "bochs.js");
Object.assign(globalThis, { require, __dirname: dir, __filename: file });
const ready = Promise.withResolvers();
globalThis.Module = { noInitialRun: true, onRuntimeInitialized: ready.resolve };
vm.runInThisContext(fs.readFileSync(file, "utf8"), { filename: file });

test("free-region clearing preserves live data and allocator reuse", async () => {
  await ready.promise;
  const M = globalThis.Module;
  function allocate(size, value) {
    const ptr = M._malloc(size);
    assert.ok(ptr);
    M.HEAPU8.fill(value, ptr, ptr + size);
    return { ptr, size, value };
  }
  function check({ ptr, size, value }) {
    assert.ok(M.HEAPU8.subarray(ptr, ptr + size).every(byte => byte === value));
  }
  const live = [];
  const holes = [];
  for (const size of [32, 256, 4096, 65536, 8 << 20]) {
    live.push(allocate(129, 0x42));
    holes.push(allocate(size, 0xaa));
  }
  live.push(allocate(1025, 0x55));
  for (const hole of holes) M._free(hole.ptr);
  // Free blocks can contain allocator links at the front. Check only
  // an interior range of the large block and preserve all live bytes.
  const large = holes.at(-1);
  const middle = large.ptr + 4096;
  assert.equal(M.HEAPU8[middle], 0xaa);
  const size = M.HEAPU8.length;
  for (let i = 0; i < 2; i++) {
    assert.ok(M._td_clear_free() >= large.size - 4096);
    assert.equal(M.HEAPU8.length, size);
    assert.ok(M.HEAPU8.subarray(middle, large.ptr + large.size - 4096).every(byte => byte === 0));
    live.forEach(check);
  }
  const reused = holes.map(({ size }) => allocate(size, 0xcc));
  M._td_clear_free();
  for (const region of [...live, ...reused]) {
    check(region);
    M._free(region.ptr);
  }
});
