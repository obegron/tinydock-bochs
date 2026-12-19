// node analyze.mjs LOG  (lines: "[12.3s] ..." or docker -t "2026-...Z ...")
import fs from "node:fs";
let a, ga;
for (const raw of fs.readFileSync(process.argv[2], "latin1").split(/\r?\n/)) {
  let t, m;
  if ((m = raw.match(/^\[(\d+\.\d+)s\] (.*)$/))) t = +m[1];
  else if ((m = raw.match(/^(\S+Z) (.*)$/))) t = Date.parse(m[1]) / 1000;
  else continue;
  const line = m[2];
  if (/INIT cpus/.test(line)) { console.log(`boot-to-init wall ${(t - (globalThis.t0 ?? t)).toFixed(1)}s`); }
  globalThis.t0 ??= t;
  let k;
  if ((k = line.match(/QMARK a (\S+)/))) { a = t; ga = +k[1]; }
  else if ((k = line.match(/QMARK b (\S+)/))) globalThis.b = [t, +k[1]];
  else if ((k = line.match(/SULT (\w+) .*write=(\d+) retry=(\d+)/))) {
    const [tb, gb] = globalThis.b, scale = (tb - a) / (gb - ga);
    console.log(`${k[1].padEnd(8)} wall/guest=${scale.toFixed(2)} write=${(k[2] * scale / 1000).toFixed(2)}s retry=${(k[3] * scale / 1000).toFixed(2)}s probe-wall=${(tb - a).toFixed(1)}s`);
  }
}
