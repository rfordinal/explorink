# The transfer receiver's threading

`MapTransferReceiver` takes files over BLE (tiles, point shards, index blocks,
wallet assets, the wallet manifest). Frames and the disconnect arrive on the
NimBLE host task. `detach()` runs on the activity task, and it is the one caller
outside the host task that writes transfer state, because tearing a transfer down
is its job.

**On `env:default` (C3) the two tasks share one core. On `env:x4pro` and
`env:t5s3pro` they do not.** `CONFIG_FREERTOS_UNICORE` is unset there and NimBLE
is pinned to core 0 against the Arduino task on core 1. Code in this file was
first written for the C3, and comments that justified unsynchronised state with
"the ESP32-C3 is single core" were wrong for both S3 boards (T-2104).

Long work in a host callback can reset an S3 board through the core 0 task
watchdog: `docs/core0-watchdog.md` (T-2127).

## The gate: `src/activities/map/MapTransferGate.h`

- A frame or a disconnect takes a `FrameGate::Ticket` first. The ticket marks
  "inside", then asks "attached?", and backs out if not.
- `detach()` clears the hooks, then `close()`s the gate: "not attached", then
  waits while anything is "inside", **without a bound** (T-2112). After
  `kDetachLogAfterMs` (500 ms) it logs once that a frame is still inside.
- The destructor calls `detach()` while still attached.

**Both store-then-load pairs are `seq_cst`, and must stay so.** Each side writes
one flag and then reads the other: Dekker's shape. Release/acquire does not stop
a store being overtaken by a later load of a different variable (C++20
[atomics.order]), so under acq/rel both sides can miss each other and a frame runs
while `detach()` abandons under it.

Host-tested with two threads, `test/map_transfer/MapTransferGateTest.cpp`,
`ConcurrentCloseNeverOverlapsAFrame`: one host thread for the whole run against
open/close cycles for 4 s. Both broken orderings are mutants in
`test/mutation/t2104.json`, run by `scripts/mutation_check.py`. Measured
2026-11-28 on this 14-core laptop: the shipped gate passes; the release/acquire
mutant and the old order (check "attached", then mark "inside") fail every run
unpinned and pinned to two physical cores (`--cpus 0,2`). Pinned to two
hyperthreads of one core (`0,1`) the release/acquire mutant failed 0 of 10 runs,
so a two-CPU check must use two cores. The test **skips on fewer than two usable
CPUs**, where nothing can reorder, and when fewer than 200,000 cycles fit in its
budget on a loaded host.

## `active_` is atomic

Every blocking call in `handleChunk` is followed by a re-check of `active_`. That
is how a frame usually notices a timed-out `detach()` abandoned the transfer under
it -- usually, because each re-check is a load followed by an action, and
`abandon()` can land between them. A
plain `bool` there was a bet that the compiler reloads the member after a call
into another translation unit.

## The wallet key is borrowed, never pointed at

The sealers' key comes from `wallet::KeyCopy`, a copy taken under the lock
`Session::clear()` takes. `docs/wallet-crypto.md`, "How a caller borrows K".

## Every `begin()` needs its own `attach()`

`BlePositionServer::end()` clears the transfer hooks. So a receiver attached
before an `end()` receives nothing after the next `begin()` until `attach()`
runs again. `attach()` after `detach()` is supported: `FrameGate::open()` just
sets "attached" again.

The rule for an owner that stops and restarts the radio on one screen is the
pair `onEnter()`/`onExit()` already use, in the same order:

- stop: `detach()`, then `end()`. `detach()` waits out a frame inside; `end()`
  then waits out anything already dispatched (above).
- start: `begin()`, then `attach()`, and `attach()` only if `begin()`
  succeeded. A receiver attached to a stack that does not exist is the same
  lie as below. `onEnter()` and the loop both follow this.

`MapActivity::loop()` does this when Observe stops the radio and Follow (or a
transfer) brings it back. Until T-2111 it called only `end()` and `begin()`:
the hooks were gone after the first Observe round trip, every later frame was
dropped as "no hook attached" (a DBG line), and the receiver's gate still read
"attached". Autosync is Follow-only and rides this channel, so the field
symptom was tiles that never arrive. A transfer cut by the Observe stop is
abandoned with `ERR radio off`, not `ERR screen closed`, but the line is only
attempted: `end()` runs next, wipes a parked status line
(`pendingStatusHead_ = 0`) and can drop an indication it already accepted, so
the phone may see only the disconnect. `onExit()` has the same limit.

**The miss is observable now.** `end()` logs
`end: transfer hooks still set, receiver was not detached first` when it finds
hooks set. Every owner detaches first (`MapActivity`, `TileSyncActivity`,
`WalletSyncLink::stop`), so that line means one did not, or that something
other than an owner stopped the radio: `CMD:BLE OFF` (`ENABLE_BLE_CMD`, on in
`env:t5s3pro`) on the map screen does exactly that. In Follow the loop starts
the radio again and re-attaches, so an idle map recovers by itself. An OFF in
the middle of a transfer does not fully: `end()` fires no disconnect callback,
so the receiver stays `active_`, `needBle` stays true, and the stale transfer is
cleared only when the phone sends its next begin frame
(`MapTransferDecide.h`, `ReclaimStaleThenProceed`). That predates T-2111.

The loop also attaches whenever the radio is running and the receiver is not
attached. That covers `onEnter()`'s `begin()` failing (no attach) followed by a
`CMD:BLE ON`. It cannot replace the attach after the loop's own `begin()`: after
`CMD:BLE OFF` the gate still reads attached while the hooks are gone.

**Run on the X3 (C3, `env:default`), 2026-11-29**, build `bc5ee6fd`
(`docs/firmware-builds/2026-11-29-x3-t2111-reattach-b-good` in the parent repo).
A 5,944-byte tile pushed with `tools/blepush.py --address`, map screen in
Follow, after Observe was entered and left from the menu:

| build | round trips | result |
|---|---|---|
| T-2114 final, before the fix | 1 | no status line in 15 s; device log `transfer frame dropped, no hook attached (31 bytes)` |
| this fix | 1 | `OK 5944 0ba34bec` |
| this fix | 2 more | `OK 5944 0ba34bec` |
| this fix | left the map from Observe, re-entered | `OK 5944 0ba34bec`, `Exiting activity: Map` clean |

Re-run after three review rounds on build `ec34a868`
(`2026-11-29-x3-t2111-ec34-e-good`): two round trips then a push, and leaving
the map from Observe then a push, all `OK 5944 0ba34bec`. Built clean on
`env:default`, `env:x4pro` and `env:simulator`.

**Run on `t5s3pro-b` (S3, `env:t5s3pro`), 2026-11-29**, same source
(`48f091e0`, archive `2026-11-29-t5s3pro-b-t2111-s3-4-good`): Observe and back
to Follow, then the same tile, `OK 5944 0ba34bec`. So both chip families pass.
That board runs `mapGnssPosition=1` (position from its receiver), and then the
map never starts BLE at all (`ble: not started, position comes from the
receiver`), so the test needs `CMD:SETTING mapGnssPosition 0` and a fresh map
entry first; it was set back to 1 afterwards.

`CMD:BLE OFF` on the map in Follow was run there too: `end()` logged
`end: transfer hooks still set, receiver was not detached first`, the loop
started the radio again 32 ms later, and the next push answered `OK`. The
entry-failure branch is still read off the code only: `begin()` was not made
to fail.

Each Observe entry logs `heap: ... before end`, each exit `heap: ... before
begin`, and no run logged the `hooks still set` line or any `[ERR]`. Not run:
a transfer cut by the Observe stop (`ERR radio off`). It needs a begin frame
inside one loop tick after `needBle` turns false, which a laptop push cannot
aim at; that path is `detach()` as on screen exit, run under T-2104.

Keeping the hooks across `end()` was the other option and was not taken: the
clear in `end()` is what stops a callback outliving an owner that forgot to
detach, and it costs nothing while the owners pair their calls.

## What is not closed

The second predates the gate.

- **A wedged card holds the screen exit.** `detach()` waits for the frame
  without a bound. Until T-2112 it gave up after 500 ms and abandoned under the
  frame, which could remove the previous good document while the frame renamed
  over it. The bound never kept the screen free: both owners call
  `BlePositionServer::end()` right after `detach()`, and `end()` reaches
  `nimble_port_stop()`, which waits with `BLE_NPL_TIME_FOREVER` until the host
  task returns from the same frame (NimBLE-Arduino,
  `src/nimble/porting/nimble/src/nimble_port.c`). So the wait moved, it did not
  grow. The log line after 500 ms is how a stuck card shows.
- **A hook can arrive after `detach()` returned.** `BlePositionServer` copies the
  hooks under its lock and calls them after releasing it
  (`lib/BlePositionServer/src/BlePositionServer.cpp`, `onCentralDisconnect` and
  the frame path). A call copied before `setTransferHooks({})` but not yet inside
  the gate when `close()` looked reaches the receiver late, possibly after its
  owner freed it. Only the owner calling `BlePositionServer::end()` before the
  receiver dies closes that window: `end()` waits for the host task without a
  bound, so a dispatched hook has returned by the time it does.
  `MapActivity` and `TileSyncActivity` both call it.

**Verified on the host only.** No board has run a `detach()` against a frame in
flight on purpose.
