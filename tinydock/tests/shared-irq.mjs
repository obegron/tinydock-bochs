// The root file system, the console and the disk share an interrupt line, which
// the guest takes as edge triggered. Use all three at once: without a new edge
// for a device that still waits, the guest stands still within seconds.
//   TINYDOCK_DIST=... TINYDOCK_BOCHS_DIR=... node shared-irq.mjs TINYDOCK_FOLDER [SECONDS]
// JIT=1 runs with translated code.
import fs from "node:fs";
import os from "node:os";
import path from "node:path";

const root = path.resolve(process.argv[2]), seconds = Number(process.argv[3] ?? 60);
const { VM } = await import(root + "/lib/vm.mjs");
const { startVM } = await import(root + "/lib/start-vm.mjs");
const wait = (ms, value) => new Promise(resolve => setTimeout(resolve, ms, value));
let vm;
const begin = VM.prototype.start;
VM.prototype.start = function (...args) { vm = this; return begin.apply(this, args); };

const home = fs.mkdtempSync(path.join(os.tmpdir(), "shared-irq-"));
process.on("exit", () => fs.rmSync(home, { recursive: true, force: true }));
const started = await Promise.race([startVM({ docker: false, jit: process.env.JIT === "1", disk: path.join(home, "disk.img"), diskSize: "1G" }), wait(60000)]);
if (!started) { console.log("FAIL: the guest stands still at its start"); process.exit(1); }
await vm.run(`(while :; do dd if=/dev/vda of=/dev/null bs=4k count=200 iflag=direct 2>/dev/null; done) >/dev/null 2>&1 &
(while :; do echo 3 > /proc/sys/vm/drop_caches; find /usr/bin /bin /lib -type f -size -60k | head -150 | xargs cat > /dev/null; done) >/dev/null 2>&1 &`);

const begun = Date.now();
let stop = false, keys = 0, answers = 0, last;
(async () => { while (!stop) { vm.write(Buffer.from("\x15")); keys++; await wait(1 + Math.random() * 6); } })();
while (Date.now() - begun < seconds * 1000) {
  last = await Promise.race([vm.run("grep -E '^ *(9|ERR):' /proc/interrupts; dmesg | grep -i 'nobody cared'"), wait(15000)]);
  if (!last) { console.log(`FAIL: the guest stands still after ${answers} answers and ${keys} keys`); process.exit(1); }
  answers++; await wait(200);
}
stop = true;
const good = !/nobody cared/.test(last.output);
console.log(`${good ? "ok" : "FAIL"}: ${seconds} s, ${keys} keys, ${answers} answers\n${last.output.trim()}`);
await started.close();
process.exit(good ? 0 : 1);
