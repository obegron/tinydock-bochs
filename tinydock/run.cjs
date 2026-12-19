// node run.cjs BUILD_DIR PACK_DIR
const path = require("node:path");
const [build, pack, rootfs] = process.argv.slice(2);
const t0 = performance.now();
let line = "";
const out = (c) => {
  if (c === null || c === undefined) return;
  if (c === 10) {
    console.log(`[${((performance.now() - t0) / 1000).toFixed(1)}s] ${line}`);
    if (line.includes("QDONE")) process.exit(0);
    line = "";
  } else line += String.fromCharCode(c & 255);
};
globalThis.Module = {
  locateFile: (f) => path.resolve(build, f),
  preRun: [() => {
    const FS = Module.FS;
    FS.mkdir("/pack");
    FS.mount(FS.filesystems.NODEFS, { root: path.resolve(pack) }, "/pack");
    if (rootfs) { FS.mkdir("/rootfs"); FS.mount(FS.filesystems.NODEFS, { root: path.resolve(rootfs) }, "/rootfs"); }
    FS.init(null, out, out);
  }],
  print: (l) => { for (const ch of Buffer.from(l + "\n")) out(ch); },
  printErr: (l) => console.error("ERR", l),
};
const file = path.resolve(build, "bochs.js");
Object.assign(globalThis, { require, __filename: file, __dirname: path.dirname(file) });
require("node:vm").runInThisContext(require("node:fs").readFileSync(file, "utf8"), { filename: file });
