// node tinydock/run.cjs BUILD_DIR PACK_DIR [ROOTFS_DIR] [--net-rootfs DIR]
//                        [--after TEXT --send CMD]...
//
// ROOTFS_DIR: a plain directory, served by ktock's host-directory 9p (tag
// wasi0). --net-rootfs DIR: a TinyEMU/JSLinux 9p layout (DIR/head,
// DIR/files/), e.g. tinydock's dist/rootfs, served by TinyEMU's fs_net on tag
// "root" and fetched through the XMLHttpRequest below.
//
// Drives the emulator the way tinydock drives JSLinux: the guest runs in
// slices (td_run) on the event loop, console output arrives through
// Module.tdConsoleWrite, and keystrokes go in through console_queue_char.
// Without a TTY, output lines are stamped with host seconds since start.
// --after/--send pairs type CMD once TEXT has appeared on the console.
// QDONE on the console, or Ctrl-] on a TTY, ends the run.
//
// --kernel BZIMAGE --cmdline LINE: direct kernel boot (with a bochsrc that
// boots tdboot.img, see tinydock/direct/bochsrc) instead of GRUB.
//
// --relay RELAY_MJS: start tinydock's rootlessRelay (lib/relay.mjs) and
// connect the guest NIC to it as tinydock does. A console line
// "QFWD <guest-ip> <port>" forwards that guest port to the host and prints
// GET /version from it (for the Docker API on 2375).
const path = require("node:path");
const fs = require("node:fs");
const vm = require("node:vm");

const args = process.argv.slice(2);
const positional = [], script = [];
let netRootfs = null, relayLib = null, relay = null, kernel = null, cmdline = "";
for (let i = 0; i < args.length; i++) {
  if (args[i] === "--after") script.push({ after: args[++i], send: null });
  else if (args[i] === "--send") script[script.length - 1].send = args[++i];
  else if (args[i] === "--net-rootfs") netRootfs = path.resolve(args[++i]);
  else if (args[i] === "--relay") relayLib = path.resolve(args[++i]);
  else if (args[i] === "--kernel") kernel = fs.readFileSync(args[++i]);
  else if (args[i] === "--cmdline") cmdline = args[++i];
  else positional.push(args[i]);
}
const [build, pack, rootfs] = positional;
const tty = process.stdout.isTTY;
const t0 = performance.now();
const stamp = () => ((performance.now() - t0) / 1000).toFixed(1);

let line = "", seen = "";
function output(bytes) {
  if (tty) process.stdout.write(bytes);
  for (const c of bytes) {
    if (!tty) {
      if (c === 10) { process.stdout.write(`[${stamp()}s] ${line}\n`); line = ""; }
      else if (c !== 13) line += String.fromCharCode(c);
    }
  }
  seen = (seen + Buffer.from(bytes).toString("latin1")).slice(-4096);
  const fwd = /QFWD (\d+\.\d+\.\d+\.\d+) (\d+)\r?\n/.exec(seen);
  if (fwd && relay) { seen = seen.slice(fwd.index + fwd[0].length); forward(fwd[1], +fwd[2]); }
  if (seen.includes("QDONE")) finish(0);
  while (script.length && seen.includes(script[0].after)) {
    const { send } = script.shift();
    seen = "";
    type(send + "\n");
  }
}

function type(text) {
  for (const c of Buffer.from(text)) Module._console_queue_char(c);
}

async function forward(ip, port) {
  try {
    await relay.waitForIP(ip);
    const { host_port } = await relay.forwardLocal(ip, port);
    const t = performance.now();
    const res = await fetch(`http://127.0.0.1:${host_port}/version`);
    const body = await res.json();
    process.stderr.write(`[${stamp()}s] host -> guest ${ip}:${port}: HTTP ${res.status} ` +
      `Docker ${body.Version} in ${Math.round(performance.now() - t)} ms\n`);
  } catch (e) {
    process.stderr.write(`[${stamp()}s] forward ${ip}:${port} failed: ${e.message}\n`);
  }
}

// Guest NIC <-> rootlessRelay WebSocket, as lib/emulator-worker.mjs does.
function Ethernet(url) {
  this.socket = new WebSocket(url);
  this.socket.binaryType = "arraybuffer";
  this.socket.onopen = () => Module._net_set_carrier(1);
  this.socket.onclose = () => Module._net_set_carrier(0);
  this.socket.onmessage = (e) => {
    if (e.data instanceof ArrayBuffer) {
      const buf = new Uint8Array(e.data);
      const p = Module._malloc(buf.length);
      Module.HEAPU8.set(buf, p);
      Module._net_write_packet(p, buf.length);
      Module._free(p);
    } else if (String(e.data).startsWith("ping:")) {
      this.socket.send("pong:" + String(e.data).slice(5));
    }
  };
}
Ethernet.prototype.recv_packet = function (buf) {
  if (this.socket.readyState === 1) this.socket.send(buf);
};

function finish(code) {
  relay?.stop();
  if (!tty && line) process.stdout.write(`[${stamp()}s] ${line}\n`);
  if (process.stdin.isTTY) process.stdin.setRawMode(false);
  process.exit(code);
}

function tick() {
  const r = Module._td_run();
  if (r < 0) return finish(0);
  // Halted: the guest waits for an interrupt, so let the host idle a little.
  if (r === 1) setTimeout(tick, 1); else setImmediate(tick);
}

// Minimal XMLHttpRequest for fs_net: http://tinydock.local/rootfs/<path>
// maps to files under --net-rootfs (tinydock's worker has a fuller one).
const NET_BASE = "http://tinydock.local/rootfs";
class XHR {
  open(method, url) { this.method = method; this.url = url; if (process.env.TD_XHR_LOG) process.stderr.write(`xhr ${method} ${url}\n`); }
  setRequestHeader() {}
  send() {
    const url = this.url.split("?")[0]; // fs_net adds ?nocache=...
    const rel = url.startsWith(NET_BASE + "/") ? url.slice(NET_BASE.length + 1) : null;
    const file = rel && path.join(netRootfs, rel);
    if (!file || !file.startsWith(netRootfs + path.sep)) return setImmediate(() => this.done(404));
    fs.readFile(file, (err, data) => this.done(err ? 404 : 200, data));
  }
  done(status, data) {
    this.status = status;
    this.response = data ? data.buffer.slice(data.byteOffset, data.byteOffset + data.byteLength) : null;
    this.onload?.();
  }
}
globalThis.XMLHttpRequest = XHR;

let fsReady = !netRootfs, runtimeReady = false;
function startWhenReady() { if (fsReady && runtimeReady) tick(); }

globalThis.Module = {
  tdNetEnabled: !!relayLib,
  tdKernel: kernel,
  tdCmdline: cmdline,
  tdRootfsUrl: netRootfs ? NET_BASE : undefined,
  tdRootfsReady: () => { process.stderr.write(`[${stamp()}s] rootfs ready\n`); fsReady = true; startWhenReady(); },
  locateFile: (f) => path.resolve(build, f),
  preRun: [() => {
    const FS = Module.FS;
    FS.mkdir("/pack");
    FS.mount(FS.filesystems.NODEFS, { root: path.resolve(pack) }, "/pack");
    if (rootfs) {
      FS.mkdir("/rootfs");
      FS.mount(FS.filesystems.NODEFS, { root: path.resolve(rootfs) }, "/rootfs");
    }
  }],
  postRun: [() => {
    if (process.stdin.isTTY) {
      process.stdin.setRawMode(true);
      process.stdin.on("data", (d) => {
        if (d.includes(0x1d)) return finish(0); // Ctrl-]
        for (const c of d) Module._console_queue_char(c);
      });
    }
    process.stdout.on("resize", () => Module._console_resize_event());
    if (relay) {
      Module._net_set_carrier(0);
      globalThis.net_state = new Ethernet(relay.wsUrl);
    }
    runtimeReady = true;
    startWhenReady();
  }],
  tdConsoleWrite: output,
  tdConsoleSize: () => [process.stdout.columns || 120, process.stdout.rows || 40],
  print: (l) => process.stderr.write(`bochs: ${l}\n`),
  printErr: (l) => process.stderr.write(`bochs: ${l}\n`),
};

(async () => {
  if (relayLib) {
    const { Relay } = await import(relayLib);
    relay = new Relay();
    await relay.start();
    process.stderr.write(`[${stamp()}s] relay ${relay.wsUrl}\n`);
  }
  const file = path.resolve(build, "bochs.js");
  Object.assign(globalThis, { require, __filename: file, __dirname: path.dirname(file) });
  vm.runInThisContext(fs.readFileSync(file, "utf8"), { filename: file });
})();
