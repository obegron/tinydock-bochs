# tinydock-bochs

Bochs x86_64 built to WebAssembly for Node.js, as an open replacement for the
closed JSLinux emulator tinydock uses. Branch `tinydock` starts from
ktock/Bochs a88d1f687 (container2wasm), which ports TinyEMU's MIT VirtIO
devices (9p, console, net) into Bochs. Bochs is LGPL-2.1.

## Build

    docker build -f tinydock/Dockerfile -o tinydock/out .

## Measurements (2026-12-19, 1 vCPU, wall clock)

Probe: Linux 6.1, postgres:14-alpine, 4,000 rows in 200-row INSERTs
(`probe/`). Bochs's guest TSC counts instructions, so `analyze.mjs` scales
guest timings by host-stamped markers.

| Build                                   | jemalloc write | musl write |
|-----------------------------------------|---------------:|-----------:|
| Bellard JSLinux (tinydock)              | 2.7 s          | 4.5 s      |
| ktock flags (-O2, Asyncify, JS longjmp) | 3.6 s          | 8.3 s      |
| no Asyncify                             | 3.3 s          | 7.6 s      |
| + wasm longjmp                          | 2.5 s          | 5.9 s      |
| + tail calls                            | 2.4 s          | 5.5 s      |
| + -Os (current)                         | 2.3 s          | 5.0–5.4 s  |
| -O3 -flto instead                       | 2.6 s          | 6.3 s      |

Native Bochs: 1.55 s / 3.5 s; with trace linking 1.15 s / 2.87 s. Bochs 3.1
natively is ~6% faster than the 2023 base. In wasm, trace linking overflows
the stack (handlers rarely compile to `return_call`), and with a bigger stack
or a lower link cap it gives nothing.

## Run

    node tinydock/run.cjs tinydock/out PACK_DIR [ROOTFS_DIR]

PACK_DIR holds `bochsrc` (read from `/pack/bochsrc`), the BIOS files and
`boot.iso`. ROOTFS_DIR, if given, is the guest root on virtio-9p tag `wasi0`.
`guest/` builds a GRUB ISO for tinydock's kernel; tinydock's rootfs boots
unchanged to its banner in ~49 s, ~41 s of it init over 9p.

## Host interface

The guest runs in slices: a Bochs timer requests a yield every 10 ms of
emulated time, `cpu_loop` returns at the next trace boundary (or from the HLT
wait), and the host calls `_td_run()` again from its event loop. It returns 0
while running, 1 when halted, -1 after shutdown. The console uses the same
entry points as the JSLinux emulator: `_console_queue_char(c)`,
`_console_resize_event()`, plus `Module.tdConsoleWrite(bytes)` and
`Module.tdConsoleSize() -> [cols, rows]`.

tinydock's rootfs on this build (2026-12-20): banner 49 s, Docker API ready
70 s, `docker load` of alpine 6.7 s, `docker run --rm alpine echo` 7–8 s.
Bellard's emulator: shell ~4 s, Docker ready ~26 s.

## Known issues
- 9p reports host uid/gid and ignores chown.
- Guest clock follows executed instructions, not host time.
