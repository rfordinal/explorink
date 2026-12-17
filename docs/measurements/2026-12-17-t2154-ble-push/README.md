# 2026-12-17: T-2154, loop gaps during a BLE map push

Before and after `RenderLock` became a binary semaphore (`3d981a58`). Analysis
is in `../../input-gestures.md`, "The fix under a BLE push, 2026-12-17".

Board: T5 S3 Pro board B (`30:ed:a0:a8:37:74`), USB. Map at zoom 1 (z13,
3 m/px), around Modra. `mapGnssPosition` set to 0 for the runs so the board
advertises the map service, then restored to 1 (the board stopped advertising,
which confirms the restore).

Each run is two things at once, 720 s:

- `loopgap_bench.py` (`../2026-12-12-loopgap-s3/`): `pos` every 2 s, steps of
  0.004 deg, `CMD:LOOPGAP` before and after. The marker leaves tile coverage
  after about five minutes, so about 21 of the 72 composes per run read tiles
  off the card; the rest find none. Same in every run.
- `pushloop.sh`: `tools/blepush.py --chunk 244` of one 300 KB random file to
  `t2154/push.bin`, again 2 s after each one ends. About 42 s per push, 15
  pushes per run, every one `OK`. The file stays on the card.

| file | build | verdict |
|---|---|---|
| `t5s3pro-b-before-502ce406.txt` | `502ce406` (same code as `develop` `d86bb7e8`) | valid |
| `t5s3pro-b-after-3d981a58-run1.txt` | `3d981a58` | valid |
| `t5s3pro-b-after-3d981a58-run2.txt` | `3d981a58` | valid |
| `t5s3pro-b-before-gap-1205ms.log` | `502ce406` | device log around the 1,205 ms gap |
| `t5s3pro-b-after-run1-gap-500ms.log` | `3d981a58` | device log around the 500 ms gap |

The builds are archived in the parent repo: `docs/firmware-builds/
2026-12-14-t5s3pro-t266-batch-5-good-menu-close` (before) and
`2026-12-17-t5s3pro-b-t2154-renderlock-3-good-ble-push-bench` (after). Decode a
`GAPTRACE` address with that build's ELF, `xtensa-esp32s3-elf-addr2line -pfC
-e firmware.elf <pc-1>`.

The X3 got the same push loop and marker bench for 600 s on `3d981a58`
(`env:default`, no `CMD:LOOPGAP`): 13 pushes `OK`, 87 composes, 230 marker
moves, 300 of 300 `pos` answered, no panic and no watchdog. Its archive is
`2026-12-17-x3-t2154-renderlock-3-good-ble-push-bench`.
