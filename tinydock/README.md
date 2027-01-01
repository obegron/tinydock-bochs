# tinydock-bochs

Bochs x86_64 built to WebAssembly for Node.js, the default emulator in
tinydock's development branch. Branch `tinydock` starts from
ktock/Bochs a88d1f687 (container2wasm), which ports TinyEMU's MIT VirtIO
devices (9p, console, net) into Bochs. Bochs is LGPL-2.1.

## Build

    docker build -f tinydock/Dockerfile -o tinydock/out .

Release archive (what tinydock downloads): `tinydock/release.sh VERSION`
builds from a clean checkout and writes `tinydock-bochs-VERSION.tar.zst`
with its sha256, plus the LGPL text and a source notice.

Snapshots pin all five emulator files by content. The WASM build omits
the compile date and time from the Bochs banner so rebuilding the same
source with the same toolchain can reproduce those files. Changes to
the compiler, build flags or base images can still change their hashes.
Use the original release archive for snapshots made before this change.

To check two uncached builds from the same clean checkout:

```sh
work=$(mktemp -d)
docker build --no-cache -f tinydock/Dockerfile -o "$work/first" .
docker build --no-cache -f tinydock/Dockerfile -o "$work/second" .
diff -qr "$work/first" "$work/second"
```

## JIT

`jit/` in the build translates the guest code that runs most to WebAssembly.
It does nothing until the launcher starts it (`tinydock --jit`):

    const jit = require("./jit/driver.cjs").start(Module, { log });
    jit.run()      // instead of Module._td_run()
    jit.capture()  // before the memory is saved: takes everything out of it

`driver.cjs` chooses code from samples of where the guest is, and a helper
thread (`translate.cjs`, `jit.cjs`) turns it into WebAssembly functions of a
region of one code page. `bochs/cpu/tdjit.cc` makes such a function the handler
of the first instruction of a decoded trace, so links between traces and
self-modifying code work as before. What is not translated runs in the
interpreter's own handlers.

- After a jump to another page only `cpu_loop` knows the physical address, so the
  sample is taken there. Before that, functions called from another page were
  hardly ever found: 38% of all starts of code in a PostgreSQL test.
- Translated code goes straight to the next region when that is translated too.
  The two functions for it are in each module (`linkFunction` and
  `jumpFunction` in `jit.cjs`) and make the same checks as `linkTrace` and
  `td_jit_dispatch`: keep them the same.
- A call to another page is a call of WebAssembly (`callFunction` in `jit.cjs`),
  and the return comes back behind it when the guest's return address is the
  expected one. Otherwise, or after 32 calls inside each other, all goes through
  `cpu_loop` as before. A region goes on behind a call only while it has at most
  60 instructions: what follows is often cold, and larger ones cost more CPU to
  compile than they saved.
- Accesses with the same registers and near each other share one check of the
  TLB, for the range of all of them. `values` in `jit.cjs` follows what is added
  to a register, also by push, pop and call. A write joins only a group that
  began with a write. If the check of the range fails, each access asks for
  itself.
- An access to memory that misses the TLB asks `td_jit_place` for the host
  address. That fills the TLB, or returns 0 when the interpreter has to run the
  instruction: faults, two pages, devices, changes of code. Then the region is
  left before the instruction, by one exit for all accesses. With an exit at each
  access the code was larger and about 3% slower. The helper that returns an
  address and the single exit are ideas from https://github.com/portlandhodl/v86_64.
- Code is hot after 6 samples. Half of all samples are forgotten every 16 s.
  Without that, an idle k3s cluster translated about 70 regions a second forever
  and gained nothing: 97% of a core instead of 69%.
- Hot regions are gathered before a module is made of them, up to 64: for 20 ms at
  first, and up to 1 s when there are 2,000 regions already. V8 puts the code of each
  module in a place of its own, and going from one to another costs time. With one
  module for each time slice there were 3 regions in each. Now 200 small processes
  take 10 to 15% less time, and starting five tools of k3s about 2% less. With 256
  regions first starts became slower, since all of them wait for the last.
- V8's first compiler keeps all locals of a function on the stack and clears them at
  each entry. So temporary ones share places (`temp` and `assign()` in `jit.cjs`): 23
  locals in the middle case instead of 73. The first compile takes 30% less time.
  Use `temp` only for what is written before each use, and not kept from one turn of a
  loop to the next.
- At most 48 MB of WebAssembly is kept. What ran longest ago is freed.
- Only very hot code (60 samples instead of 6) is translated while the computer is
  full, for instance when many VMs start at the same time, and one module at a time.
  Before that a VM must have done 10 s of work: for one that lives only a few seconds
  it does not pay, and a suite with hundreds of those became 3 to 9% slower.
  Full is when the guest gets less than 96% of a core, or when more CPUs are busy
  than there are real cores (3/4 of the CPUs if these share no cores). Once it is
  not full, it stays so until the guest gets less than 92%, or 25% more CPUs are
  busy. Up to 0.23.0 nothing was translated then: with 8 or 16 VMs at once on 8
  cores, work of half a minute takes 8 to 9% less time now, longer work more.
  Translating as usual was up to 27% slower than not at all. When the computer is not
  full, at most 4 modules wait for the helper thread.
- After a change here, run tinydock's `tools/cpu-correctness.mjs DIST --jit`,
  also with `--jit='{"eager":2}'` (kernel code too),
  `--jit='{"eager":0,"threshold":1,"limit":1,"delay":20,"share":0}'` (late
  results, much freed) and `--jit='{"eager":1,"links":300}'`. Then use
  containers on a bridge network: those checks missed a bug in it once.
- A new instruction needs a case in the random sequences of `tests/cpucheck.c`
  and in `tests/jit-loops.cjs`. Plant a bug in its translation to see that they
  find it: several were missed before.
- `node tinydock/tests/jit-loops.cjs SEED COUNT` translates random programs with
  loops and compares them with a model, without a VM; 4,000 take 11 s. The C
  programs in `tests/` run in a guest: `stale.c` for code that changes, `alias.c`
  for one code page at two addresses, `blocks.c` for REP MOVS and REP STOS.
  It also gives the page's TLB entry the form it has for a device: 0x800 in the
  address and no host address. From 0.12.0 to 0.22.0 translated code took the
  upper half of such a page for memory of the emulator, so text on the VGA
  console could overwrite it.
- `tests/faults.c` compares registers, flags and memory with a real CPU when
  instructions in hot code fault, and for unusual calls and returns, such as
  `longjmp`, switched stacks and signals. It also compares the error code of
  each fault, and calls code whose page is missing. The last page of the address
  space jumps to behind its end: a direct jump there must fault itself. Up to
  0.22.1 translated code went there first (see `linkFunction` in `jit.cjs`).
  Run it with `"eager":0` too: with `eager` no calls are nested in it, as code is
  translated before what is behind a call has run.
- `tests/x87.c` compares all x87 instructions with a real CPU. The other checks do
  not cover them, and `0 % 60` was NaN in JavaScript up to v0.11.0: the compiler
  turned a call into a jump that it must not. `tests/tail-calls.sh` finds such
  calls. Run it after an update of Emscripten.
- `tests/simd-float.c` does the same for floating point in SSE, AVX, F16C and FMA.
  DPPS, DPPD and VDPPS differ from an AMD Zen 3 in which of several NaNs they
  return; everything else is the same.
- `node tinydock/tests/shared-irq.mjs TINYDOCK_FOLDER` uses the disk, the root
  file system and the console of a VM at once. They share an interrupt line, and
  the guest takes it as edge triggered: up to 0.24.0 a device that raised it while
  another one held it was never heard again, and the guest stood still. That hit
  about 1 of 50 starts with a disk on a busy computer, and this test in seconds.

Several VMs in one process can share translated code (`store.cjs`). The main
thread keeps a store, and each VM gets a port to it:

    const store = require("./jit/driver.cjs").store({ limit: 64 }); // MB
    const port = store.port();  // for one VM, in the transferList of its worker
    require("./jit/driver.cjs").start(Module, { log, port });       // there

- This helps VMs that start one after the other from the same snapshot. VMs
  that start together translate the same code before one can use the other's.
- Give no port to a VM that is alone or stays up for long: code that can be
  shared is 2 to 4% slower, since it looks up the address of its memory.
- The generated code must name nothing of its own VM: its memory is the import
  `b` (without a port a constant), and `original()` in `jit.cjs` cleans the copied instructions.
- A VM only runs a piece while the guest's code is equal to the bytes that the
  piece was made from (`sameCode` in `tdjit.cc`). All else that the translator
  reads must be in the `env` of the store: add it there (`driver.cjs`).

How it came about, with all measurements: branch `jit-study`,
`tinydock/JIT-NOTES.md`.

## Preparing a snapshot

After stopping the CPU between slices, the launcher can call
`Module._td_clear_free()` once before encoding memory. The function
returns the number of bytes visited, including bytes already zero.
The build enables the free-region visitor in the pinned Emscripten
SDK's dlmalloc. The visitor skips allocator metadata and live allocations,
including the entire guest physical RAM vector. It never interprets
guest memory or allocates from inside the callback.

Clearing stale data lets existing zero-frame handling skip more writes
on restore. The snapshot still contains all live guest data and may
contain secrets. The hook is optional and requires no format change.

It also empties the table of decoded code, which a restored VM decodes
again anyway: its first command takes about 10 ms longer. The snapshot of
a PostgreSQL VM has about 100 MB less to load.

Run the allocator test on an unpacked build with
`node tinydock/test-snapshot.cjs tinydock/out`.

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
natively is ~6% faster than the 2023 base. The original WASM build overflowed
the stack with trace linking. Raising the stack size or lowering the link
limit gave no speedup.

## Trace linking

From v0.5.0 the Docker build enables trace linking by default. To compare
with unlinked dispatch, build into a separate directory.

    docker build --build-arg TRACE_LINKING=no -f tinydock/Dockerfile -o tinydock/unlinked .

Existing snapshots pin the exact build. To restore a v0.4.1 snapshot,
point `TINYDOCK_BOCHS_DIR` at the original v0.4.1 files and retain the
matching guest image. Capture a fresh snapshot to use the linked build.

The linked build uses Clang's `musttail` attribute for the next instruction and for the call into
`linkTrace`. The ordinary `-mtail-call` build emitted 36 indirect tail-call
sites. With linking and both annotations the count was 1,725. Keep
`-mtail-call` enabled and preserve the matching handler signatures.

To compare linked and unlinked builds, run the following from the tinydock
checkout with a local guest image. The tool captures each build separately.

    node tools/bochs-cpu.mjs ../tinydock-bochs/tinydock/out ../tinydock-bochs/tinydock/unlinked

Use a launcher that adds `noapictimer` to the Linux kernel command line.
Linux can otherwise calibrate the local APIC timer against emulated
instructions. An idle guest then ran a four-second sleep in 0.77 s. The
host-synchronized PIT took 4.1 s. Recreate any affected snapshots after
changing the boot parameters.

On Node 26.15.1, four alternating pairs of Alpine restores gave median
times of 1,205 → 1,009 ms for an awk arithmetic loop and 282 → 240 ms for
gzip on 512 KiB of zeros. The tool checks the arithmetic result and
compares decompressed bytes with the original input. Snapshot capture and
restore time are excluded. These short runs do not establish long-term
stability across guests.

### Decoded instruction cache and diagnostics

The Docker build uses 1,048,576 direct-mapped entries for decoded traces.
The old 65,536-entry index used only the low 16 bits of the physical
address before applying the fetch mode mask. Code at addresses 64 KiB
apart could evict the same slot. The larger index uses the low 20 bits.
It adds 22.5 MiB per WASM CPU. Invalidation rules, chain depth limit and
timer checks are unchanged.

The pool behind the index holds 2,359,296 decoded instructions of 32 bytes.
All traces are dropped when it is full. With the original 589,824 it held
about 53,000 traces, and filled up 78 times in eight container starts.
Native builds retain both original sizes.

The index has one place per byte of code, so most lookups had to wait for
memory. When a program starts, whose code hardly repeats, that was a large part
of all time. Three things avoid it (`icache.h`, `icache.cc`):

- `recent`, 512 KiB, holds the traces found last close together.
- `starts` has one bit per address where a trace starts. While code is decoded,
  each instruction asks for a trace at the next one, and nearly always there is
  none.
- INVLPG for a page without code no longer breaks the links between traces. In
  five starts of k3s tools 74% of all breaks were such ones, with about 600
  links to find again after each.

A trace has two possible places in the index. With only one, about 100,000 traces
in 2^20 places pushed each other out in 5% of the cases, and were decoded again
each time. The second place makes `docker run` 7 to 11% faster, as much as an
index four times as large. To test it, build with `ICACHE_ENTRIES=4096`: then
nearly all places are taken.

A code page at two addresses is now noticed when the ITLB learns an address, not
by a lookup in 8 MiB at each jump to another page (`td_code_learned`).

`td_walks` in `paging.cc` keeps the three upper levels of recent page walks, as
processors do. A TLB miss then reads one entry instead of four. All flushes and
each INVLPG drop them.

### Page faults

Bochs leaves an instruction that faults with `longjmp`, which throws a
WebAssembly exception. V8 needs about 2.5 us for one: it makes an exception
object, looks for the source position and walks the stack. So most page faults
do without. `td_try()` (`cpu/paging.cc`) walks the page tables as usual, but
comes back when that ends in a fault, and `td_deliver()` raises it and returns
to the main loop. Translated code, the instructions of `cpu/fast64.cc` and
the fetching of code use it. All others still use `longjmp`. While many small
programs start, these are 6 to 12% of the page faults.

The guest can read the register IA32_MISC_ENABLE. Without it Linux takes REP
MOVS and REP STOS for slow, and clears and copies pages with loops of single
instructions.

With both, programs that touch much new memory take 18 to 26% less time (300 MB in
0.65 instead of 0.88 s). Starts of small processes, SQL, the first start of
PostgreSQL and `docker load` take the same time as before.

Together these took 10% off the time of five tools of k3s started once each
(20.1 to 18.2 s, two snapshots of each version, three runs per snapshot). A warm
database job took the same time as before, eight SQL files in restored VMs 3 to 4%
less.

After a change to any of this, run `stale.c` and `alias.c` in a guest, `stale.c`
with `echo 4 > /proc/sys/vm/nr_hugepages` before it, and plant a bug to see that
they find it.

To compare the smaller cache or collect counters, build separate images.

```sh
docker build --build-arg ICACHE_ENTRIES=65536 -f tinydock/Dockerfile -o tinydock/work/small .
docker build --build-arg TRACE_STATS=1 -f tinydock/Dockerfile -o tinydock/work/stats .
```

`ICACHE_ENTRIES` must be a power of two, at least 4096. `ICACHE_POOL` sets
the number of decoded instructions. Use separate
snapshots for each build. Leave counters off when timing workloads.

Common 64-bit instructions that follow each other in a trace share one update
of RIP and the instruction count (`cpu/fast64.cc`). Updating them after every
instruction cost more than most of the instructions did. On paired runs of a
Docker guest, gzip took 8% less time, starting `mysqld --help` 5% less and
starting containers 2% less. Anything that can fault or raise an event leaves
the short path first, so the guest sees the same state as before.

Within a group, common neighbours share one handler: a compare and its jump, two
moves, two pops. That saves looking up the handler of the second. If the first
of a pair cannot finish on the short path, both run alone. There are two lists.
The longer one is not used while the JIT runs: what is left for the interpreter
then is mostly code that seldom runs, and with all pairs starting k3s tools took
about 2% more time. Without `--jit`, larger groups and pairs together took about
12% less time for starting k3s tools and 22% less for gzip, sort, awk and sed.
A new pair or group member has to occur in `common()` of `tests/cpucheck.c`.

With `TRACE_STATS=1`, call `Module._td_trace_stats()` between slices to
get the byte offset of ten cumulative unsigned 64-bit counters in WASM
memory. The order is CPU-loop dispatches, CPU-loop instruction cache
misses, link attempts, direct hits, relinks, link misses, asynchronous
event exits, depth exits, timer exits and link prefetches.
`Module._td_pool_flush_count()` gives the offset of one more counter, the
times the pool was full. Read a fresh
view after memory growth. Subtract the starting values on restore because
the snapshot includes the counters. Tinydock's `tools/bochs-traces.cjs`
preload samples these values during restored guest workloads.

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

### Idle

A halted CPU skips straight to the next Bochs timer event while the realtime
timers (PIT, RTC) lag host time. Once they have caught up, `_td_run()`
returns 1 and `_td_idle_usec()` gives the host microseconds until the next
realtime timer is due. The host sleeps that long unless input, packets or an
agent job arrive first. Stock Bochs steps a halted CPU 10 ticks at a time,
which cost about a millisecond of host CPU per 10 ms of idle guest.

Skipping ahead also skews the emulated time per real second that Bochs uses
to schedule its realtime clock checks. A guest turning busy after an idle
stretch, such as right after a snapshot restore, then got its next check
too late. Its clock stalled for a few hundred milliseconds and caught up in
a burst, which ran a restored PostgreSQL guest's clock ~6% fast for its
first seconds. Since v0.4.1 the check runs at least every millisecond of
emulated time. `_td_realtime_lag_usec()` reports how far the realtime
timers lag host time.

Fewer timers wake an idle guest. The build leaves out USB, because the
i440fx chipset otherwise adds a PIIX3 UHCI controller that polls every
millisecond. The headless devices handler runs every 10 ms instead of every
millisecond. tinydock's bochsrc sets `keyboard: serial_delay=10000` because
the guest has no PS/2 input, and the default 250 µs polls the 8042 controller
4,000 times a second.

Measured 2026-12-20 on a restored Alpine guest during a 10-second guest sleep,
as host CPU for the whole Node process: 36–43% with a 1 ms host poll on
v0.2.0, 24% with the 1–5 ms host back-off, and 16% with this build. A
4,000-row PostgreSQL write is unchanged and the first query on a fresh
connection takes about 85 ms instead of 100 ms.

Since v0.4.0, a read of `/.fscmd` waits while its request is in flight
(see Root filesystem). The agent no longer polls for its pending long poll,
and the same idle sleep costs 8.6–8.9% of a core. The rest is mostly the
guest's 100 Hz jiffies tick.

### Clock

The TSC follows the host's clock (`Module.tdNow`) at 1 GHz, so Linux can use it
as its clock. `_td_tsc_hz()` returns 1e9; it is missing in builds up to v0.12.0,
where the TSC counted instructions and the guest had to run with `tsc=unstable`:
its clock then moved in steps of 10 ms. Boot with

    tsc=reliable tsc_early_khz=1000000 highres=off nohz=off

`clock_gettime` then has a resolution of 1 ns and takes a third of the time.
Timers still fire with the tick of 100 Hz. Without `highres=off nohz=off` a sleep
of 1 ms takes 1.6 ms instead of 10, but the many more interrupts made 60 docker
commands about 10% slower.

A guest with this clock does not need `_td_realtime_lag_usec()` when its time is
set after a restore: its clock never lags, only its timers do.

## Direct kernel boot

`tinydock/direct/bochsrc` boots `tdboot.img` (built from `boot/boot.asm`)
after BIOS POST. Its boot sector writes port 0x0a7d, and Bochs copies
`Module.tdKernel` (bzImage bytes) and `Module.tdCmdline` into RAM as a Linux
boot loader would (`td_load_linux` in `bochs/wasm.cc`), then the sector
enters the kernel's setup code. The BIOS still assigns PCI resources and IRQ
routing and provides the e820 map. With tinydock's dist: banner 6.9 s,
Docker API ready 25.9 s (GRUB from a CD: 9.2 s and 28.2 s; JSLinux ~4 s and
~26 s). `run.cjs --kernel FILE --cmdline LINE`.

## Root filesystem

With `Module.tdRootfsUrl` set, the root 9p device (tag `root`) serves the
TinyEMU/JSLinux network layout (`head` + `files/`, tinydock's `dist/rootfs`)
with TinyEMU's MIT `fs_net` (`bochs/tinyemu/`), fetching through
`XMLHttpRequest` like JSLinux. It keeps ownership and modes, has a writable
in-memory overlay, and carries the `/.fscmd` channel tinydock's agent uses.
TinyEMU answers a `/.fscmd` read with nothing until the request completes,
so the guest polls. Here the 9p server holds such a read and answers it when
the request completes. Other 9p requests keep flowing, because virtio and the
Linux 9p client accept replies out of order. A Tflush or clunk of a held read
answers it empty first, as TinyEMU would have. Held reads live in WASM memory,
so a snapshot taken during the agent's long poll answers it after restore.
Pollers written for JSLinux work unchanged: their first read now returns the
reply.
By default, file data stays in wasm memory. `Module.tdRootfsReady()` fires once `head`
and the file list are loaded. Without a URL, the host directory mounted at
`/rootfs` is served on tag `wasi0` (ktock's backend, host uid/gid).

Files that the guest has not changed need not be in wasm memory. The host
can serve reads from them directly:

    Module.tdReadFile = (url, offset, target) => bytes // or -1

`url` is `files/<16 hex digits>` under `tdRootfsUrl`, and `target` a part of the
heap that is valid only during the call. An empty `target` asks whether the
host can read this file: 0 for yes, -1 to load it by XMLHttpRequest as
before. A read that fails or ends too early is an I/O error in the guest.
A file is loaded completely when the guest writes to it. A snapshot holds
only changed files, so a restored VM needs the function too. In a VM where
Docker has just started, this takes 274 instead of 504 MB of memory, both
changes together. Reading ahead made the start slower.

With `Module.tdCacheFiles = true` the guest may also keep the contents of these
files in its own memory (9p version 1 instead of 0). Without it each start of a
program reads the head of its file from the host again. Small programs take 8 to
11% less time and `docker run` 4 to 7%. Files that the guest or the emulator
wrote are never cached. The guest needs `cache=2` or more in `rootflags`, and a
kernel with `tinydock/netfs-append.patch`: Linux 6.18 does not drop the last
page of a cached file when a program appends to it with O_APPEND, and those that
have the file open read zeros instead of the new part. `tests/append.c` finds
that; it needs files of the image that nothing has changed yet.
Linux 7.4 still needs the patch: without it, 5 of the 12 cases of that test read
zeros. It applies there unchanged.

## Network

With `Module.tdNetEnabled`, virtio-net is attached with the JSLinux
emulator's entry points: guest packets go to `net_state.recv_packet(bytes)`,
the host delivers with `_net_write_packet(ptr, len)` and gates the link with
`_net_set_carrier(state)`. Without it there is no NIC (a dead link made
tinydock's DHCP client wait up to 40 s). `run.cjs --relay lib/relay.mjs`
connects it to tinydock's rootlessRelay like `lib/emulator-worker.mjs`.

Through the relay (2026-12-20): DHCP lease at boot, Docker API forwarded to
the host answers in 418 ms, in-VM `docker pull alpine:3` 17.3 s (tinydock's
README: 28 s in-VM on JSLinux, 10.7 s with its host-side fast pull),
`docker run alpine wget` reaches the internet.

tinydock's dist (kernel via GRUB ISO, `dist/rootfs` over fs_net), 2026-12-20:
banner 8.7 s (~7 s of it BIOS and GRUB), Docker API ready 28.2 s. Bellard's
emulator: shell ~4 s, Docker ready ~26 s. Before (host-directory rootfs):
`docker load` of alpine 6.7 s, `docker run --rm alpine echo` 7–8 s.

## Snapshots

tinydock's Bochs adapter (`lib/snapshot/bochs.mjs` there) captures between
`td_run()` slices, when the C stack is unwound. Everything but a little host
state is in WASM memory. The hooks for that state: realtime sync reads
`Module.tdNow()` (`td_now`, so a restore continues the clock),
`Module.tdRequests` lists pending fetches with their callbacks (the agent's
long poll is completed after restore), and the build exports
`_emscripten_stack_get_current`, `__emscripten_stack_restore`,
`_td_grow_heap` and `getWasmTableEntry`. Measured 2026-12-20: plain guest
restore 0.5 s, Docker restore to API ready 0.57 s.

RDRAND and RDSEED read the host's secure RNG on every instruction
(`getentropy`, which Emscripten serves from Node's `crypto.randomFillSync`).
Upstream Bochs used C `rand()` seeded with the time in seconds. That state
lives in WASM memory, so every restore of one snapshot replayed the same
values. Nothing is buffered, so a restore cannot replay host bytes. tinydock
also reseeds the guest kernel RNG after each restore (`tdio reseed`).

## Known issues
- The host-directory 9p (`wasi0`) reports host uid/gid and ignores chown.
- With `clock: sync=realtime` the guest's timers track host time. With
  `time0=utc` the date is ~12 s ahead after boot; tinydock's agent resyncs.

## Experimental virtio-blk

Set `Module.tdDisk = { size, request }` before boot to attach one PCI
virtio-blk device. Omit it for diskless guests and snapshots.
`Module._td_block_abi()` returns 1. The host supplies the size in bytes
and a synchronous `request(type, offset, bytes)` callback. Offset is a
byte offset. Fill the Uint8Array for reads (0), consume it for writes (1)
and flush prior writes for flush (4). The buffer belongs to WASM and is
valid only during the call. Return 0 for success, 1 for an I/O failure
or 2 for an unsupported operation.

A flush need not hold up the VM. If the build has `Module._td_block_done`,
`request` may return -1 for a flush (4), and only for that. `offset` is then
the number of the flush. When the data is on the disk, call
`Module._td_block_done(number, status)` between two calls of `td_run()`, with
status 0 or 1, and wake the VM if it sleeps. Meanwhile the guest runs on, and
only the program that asked for the flush waits. Before you save the memory or
put an older one back, wait until every flush is done. Ghost with MySQL gave
its first answer after 408 s instead of 523 s with `fdatasyncSync`, and
PostgreSQL ran as fast as before.

The single split queue allows 16 descriptors including a separate header
and status byte, with up to 64 KiB per payload segment. Transfers run in
order. The Node host must enforce capacity and propagate file errors.
The machine state does not include the contents of the external disk.

In a matching tinydock checkout with a rebuilt guest and
`TINYDOCK_BOCHS_DIR` pointing to this build, run
`node tools/smoke.mjs dist --cross-disk` to check both NBD and virtio.
