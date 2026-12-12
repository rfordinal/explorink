# 2026-12-12: where the loop waits, X4 Pro and T5 S3 Pro

T-266 step 1 (parent repo `docs/tasks/T-266.md`). `develop` at `2b05310a` plus the
devel-only instrument on branch `t266-async-input`. Analysis is in
`../../input-gestures.md`, "Where the loop waits, 2026-12-12".

Boards: X4 Pro (`b8:1f:3f:d4:89:bc`), T5 S3 Pro board A (`7c:2c:67:8a:4c:b4`),
both on USB. Map at zoom 5 (X4 Pro, 32 m/px) and zoom 2 (T5 S3 Pro, 6 m/px).

`loopgap_bench.py` drove every run: one held port, `pos` every 2 s, `CMD:LOOPGAP`
before and after. Positions are fake, around Modra. Two shapes:

- **marker**: steps of 0.004 deg. The map does not move, the marker does
  (`MapActivity::moveMarker()`), and every 12th fix re-anchors a full frame.
- **render**: alternates two points about 20 km apart. Every fix is a full
  frame on the render task.

| file | build | board | shape | verdict |
|---|---|---|---|---|
| `x4pro-marker-noinstr.txt` | `8d5c7322` | X4 Pro | marker | valid; no `GAPTRACE` in this build |
| `x4pro-marker.txt` | `3d5d5e22` | X4 Pro | marker | valid |
| `x4pro-render.txt` | `3d5d5e22` | X4 Pro | render | valid |
| `t5s3pro-marker-overlay-on.txt` | `3d5d5e22` | T5 S3 Pro | marker | valid; `mapDebugInfo` was 1 on this board |
| `t5s3pro-render-overlay-on.txt` | `3d5d5e22` | T5 S3 Pro | render | valid; `mapDebugInfo` 1 |
| `t5s3pro-marker-overlay-off.txt` | `3d5d5e22` | T5 S3 Pro | marker, 60 s | valid |
| `t5s3pro-render-overlay-off.txt` | `3d5d5e22` | T5 S3 Pro | render, 60 s | valid |
| `t5s3pro-settled-overlay-off.txt` | `3d5d5e22` | T5 S3 Pro | no input, 600 s | valid |
| `t5s3pro-thumb-doubletap-marker.txt` | `3d5d5e22` | T5 S3 Pro | marker, 20 double taps by hand | valid; device log lines only |

`GAPTRACE` holds only the first eight samples per read, so `dropped=` counts the
rest; the repeated ones are the same address list. Decode with the archived ELF
of that build (`docs/firmware-builds/2026-12-12-*-t266-step1-trace-*` in the
parent repo), `xtensa-esp32s3-elf-addr2line -pfC -e firmware.elf <pc-1>`.
