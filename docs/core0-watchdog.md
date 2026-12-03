# Core 0 and the task watchdog on the S3 boards

On `env:t5s3pro` the task watchdog resets the board when core 0's idle task
has not run for 5 s. Long work inside the NimBLE host task can cause that, and
so can a busy display task pinned beside it. Found through T-2127: a wallet
root install reset the board after every push.

## The watchdog watches IDLE0, not the task that is busy

`sdkconfig.t5s3pro`:
- `CONFIG_ESP_TASK_WDT_TIMEOUT_S=5`
- `CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0=y`
- `CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU1` unset
- `CONFIG_FREERTOS_HZ=1000`

The idle task of core 0 feeds the watchdog from an idle hook (ESP-IDF
`components/esp_system/task_wdt/task_wdt.c`, the idle hook registration). So
core 0 must reach IDLE0 at least once every 5 s. Core 1 is not watched.

`esp_task_wdt_reset()` does not help a task that is not subscribed. It resets
only the caller's own entry and returns `ESP_ERR_NOT_FOUND` otherwise
(`task_wdt.c`, `esp_task_wdt_reset`). It cannot feed IDLE0.

## What runs on core 0

| task | priority | where it is pinned |
|---|---|---|
| `nimble_host` | 21 | NimBLE, core 0 (`platformio.ini`, the `esp_nimble_enable` note) |
| `LoraService` | 3 | `src/main.cpp`, `xTaskCreatePinnedToCore(... 3, ..., 0)` |
| `epd` (M5GFX panel) | 2 | M5GFX default: "the core other than the caller", i.e. core 0 |
| `IDLE0` | 0 | core 0 |

`loopTask` and `ActivityManagerRender` run on core 1 at priority 1
(`src/activities/ActivityManager.cpp`, `renderTaskCore = 1`).

M5GFX picks the `epd` core in `Panel_EPD::init`. The config field
`task_pinned_core` is `uint8_t` and defaults to `-1`, which is 255. Any value of
`portNUM_PROCESSORS` or more becomes `(xPortGetCoreID() + 1) % portNUM_PROCESSORS`
(`.pio/libdeps/t5s3pro/M5GFX/src/lgfx/v1/platforms/esp32/Panel_EPD.cpp`,
`init`; field in `Panel_EPD.hpp`). Setup runs on core 1, so `epd` lands on core 0.
Our panel config is `freeink-sdk/libs/display/FreeInkDisplay/src/driver/LgfxEpdDriver.cpp`
(the `config_detail()` block), and it does not set the core.

## Why a yield in the host task does not save IDLE0

`vTaskDelay(1)` gives the CPU to the highest ready task on that core. During a
panel refresh that is `epd` (priority 2), not IDLE0 (priority 0).

`epd` never blocks inside a frame. `Bus_EPD.cpp` waits on `taskYIELD()`, which
only yields to equal or higher priority. Its one sleep is `vTaskDelay(1)` at
frame end (`Panel_EPD.cpp`, the end of the update loop). So `epd` lets IDLE0 run
once per frame.

With `nimble_host` taking nearly all of core 0, one frame takes longer than
5 s, and IDLE0 does not run in time.

**Read in the coredump of board B, 2026-12-02** (parent repo,
`docs/crashes/2026-12-02-t5s3pro-b-t2127-fix-root-install/`):
- IDLE0 last ran exactly 5,000 ticks before the panic, at `epd`'s last
  frame-end sleep.
- `epd` was ready on core 0 and had drawn line 121 of 540.
- `nimble_host` had yielded 41 ms before the panic.

## Confirmed by intervention

**Measured on board B, 2026-12-03.** The build was `219b6db1` (it yields every
100 ms and crashed) plus one line, `dc.task_pinned_core = 1`, in
`LgfxEpdDriver.cpp`. It ran the same 20-photo wallet push. The root answered
`OK` and the board did not reset. Without the line the same push reset the
board every time.

The root's `OK` came 13.5 s after its last chunk was sent. All of that is
`nimble_host` work (install, sweep, unsealed walk) with the ATT write
response held. The phone gives up at 30 s.

## Rules that follow

1. **Long work does not belong in a NimBLE host callback.** Card walks,
   sweeps and installs go to a task of their own. Yielding inside the callback
   does not help while a priority-2 task is ready on core 0.
2. **A task pinned to core 0 at priority 1 or more that spins without
   blocking can starve IDLE0** the same way. Check before you add one. That
   includes `LoraService` at priority 3.
3. **A new M5GFX panel on an S3 inherits `epd` on core 0** unless its config
   sets `task_pinned_core`.

Open: the length of the unsealed walk alone. Its log line
`unsealed walk: ... ms` (`src/activities/map/MapTransferReceiver.cpp`,
`reportUnsealed`) needs a serial reader during the push.
