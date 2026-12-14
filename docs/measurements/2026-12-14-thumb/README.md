# Home key by thumb, 2026-12-14

T-266 step 1, the thumb half. Findings live in `docs/input-gestures.md`,
"Thumb counts, 2026-12-14"; this directory is the evidence.

Build `3d5d5e22` (`t266-async-input`) on both boards, flashed and verified with
`tools/flash.py` the same morning:

- X4 Pro, `elf_sha256=9379098874d441b1...`
- T5 S3 Pro board A, `elf_sha256=635c404b9d60afb9...`

The `*-step5-*` files are build `29316322`, X4 Pro `elf_sha256=49f9cc7b719a6589...`,
T5 S3 Pro board A `elf_sha256=8b137f858b2bf57b...`.

The `*-step2-*` files are build `fcca7f6a`, X4 Pro `elf_sha256=f2ec2856febcbef9...`,
T5 S3 Pro board A `elf_sha256=2379da1b38971784...`.

Driven by `../2026-12-12-loopgap-s3/loopgap_bench.py`: `pos` every 2 s for the
marker-move run, `--no-pos` for the rest. The thumb was the maintainer's.

Each `.txt` is an extract of the serial log, `HKEY`, `BTN`, panel waits and map
events only. Positions are removed. The first number on a line is the device's
`millis()`.

| file | what |
|---|---|
| `x4pro-doubletap-marker.txt` | 19 double taps during marker moves: 12 toggled |
| `x4pro-doubletap-settled-and-singles.txt` | 20 double taps on a settled map, all toggled; then 10 single taps 1.6 to 2.7 s apart, all single |
| `x4pro-pairs-and-holds.txt` | 10 slow pairs (lock on at the start), then 10 holds |
| `x4pro-loopgap-after-marker-run.txt` | `CMD:LOOPGAP` covering the marker run; traces are its first eight gaps |
| `x4pro-loopgap-after-pairs-and-holds.txt` | `CMD:LOOPGAP` covering the pairs and holds; traces name `swapChrome`, `showBusy` and `OptionPopup::processRender` |
| `t5s3pro-doubletap-pairs-holds-settled.txt` | 20 double taps, one lock, 10 slow pairs, 10 holds, all on a settled map |
| `x4pro-step2-doubletap-marker.txt` | step 2, `fcca7f6a`: 40 double taps during marker moves in two rounds, 38 toggled; both misses have a `touch tap at (0.99, ...)` beside them |
| `x4pro-step2-loopgap-marker.txt` | `CMD:LOOPGAP` over that run: worst 89 ms |
| `t5s3pro-step2-doubletap-marker.txt` | step 2, `fcca7f6a`: 20 double taps during marker moves, 20 toggled |
| `t5s3pro-step2-loopgap-marker.txt` | `CMD:LOOPGAP` over that run: the ten worst are 201 to 273 ms, nine of them end at a lock toggle |
| `x4pro-step5-doubletap-marker.txt` | step 5, `29316322`: 21 double-tap attempts during marker moves, 19 toggled; both misses fired a Confirm (`menu backdrop`) and the Back taps after them are at `(0.97..0.99, 0.80)` |
| `x4pro-step5-loopgap-marker.txt` | `CMD:LOOPGAP` over that run: worst 100 ms |
| `x4pro-step5-holds.txt` | 5 holds on a settled map, each a frontlight toggle |
| `t5s3pro-step5-doubletap-marker-and-holds.txt` | step 5: 18 double taps toggled of 20 made, then 5 holds (one, a pause, four); this run's `CMD:LOOPGAP` was read with a tool that dropped its data lines and is lost |
| `t5s3pro-step5-trace-run.txt` | step 5, rerun: 10 double taps, 3 holds, all as made |
| `t5s3pro-step5-loopgap-trace-run.txt` | `CMD:LOOPGAP` over the rerun: one 839 ms gap, loop task ready in `delay()` |
| `t5s3pro-gaptrace-inheritance.txt` | `afb833b1` (develop merged in, `GAPTRACE` names the task on the loop's core), 30 minutes at z13, no thumb: one 765 ms gap, the render task at priority 3 on base 1 |
| `t5s3pro-loopprio-30min.txt` | `5c6a25b9`, loop task at priority 3: 30 minutes at z13, worst 246 ms, no `GAPTRACE` |
| `x4pro-loopprio-10min.txt` | the same build on the X4 Pro, 10 minutes: worst 86 ms |
| `t5s3pro-step5-839ms-gap-context.txt` | the serial log around that gap: a 924 ms compose on the render task; position and tile ids removed |
| `t5s3pro-loopgap-settled.txt` | `CMD:LOOPGAP` over that run: three 1.1 s gaps with nothing redrawn by the thumb; the one in the trace window is `updateHeaderStatus()`, the lock toggles are `swapChrome()` |

Decode a trace with the archived ELF of the board
(`docs/firmware-builds/2026-12-14-*-t266-step1-trace-*` in the parent repo),
same recipe as `../2026-12-12-loopgap-s3/README.md`.
