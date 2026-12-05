# Pricing a feature on the bench: what it costs to have the light on

**What this file is.** The method for measuring what one feature costs on the
T5 S3 Pro in minutes rather than in a 13-hour discharge run, the commands it
needs, and every number it has produced so far.

The one rule that makes it work: **read the difference between two states, never
the absolute number.** A USB meter on VBUS reads the board through the charger's
buck converter, so an absolute reading carries an unknown efficiency (roughly
0.8x at a 4.1 V system rail, `[open]` below 50 mA) and up to 3 mA of the
charger's own draw. Both of those are identical in two states taken minutes
apart, so both cancel in a subtraction. What is left is the feature.

An absolute number still needs a discharge run -- runtime to empty, or the
gauge's own current logged to the card (T-250, T-282 in the parent repo). This
bench says *what to fix*; a discharge run says *what the rider gets*.

## The run

```
CMD:CHARGE OFF          # the charger stops adding its own current to the reading
CMD:LIGHT 0             # state A
CMD:BLE OFF
                        # meter 30 s
CMD:BLE ON              # state B -- exactly one thing changed
                        # meter 30 s
CMD:BLE OFF             # state A again, and this is not optional
                        # meter 30 s
CMD:CHARGE ON           # leave the board charging
```

Read the meter with `python3 tools/usbmeter_read.py --seconds N` in the parent
repo -- the only reader that does not hang the JT-UM120.

**Always A-B-A.** The device does things on its own -- a refresh, a sync check, a
CPU frequency change -- and a single A-B pair cannot tell a feature's cost from
the board drifting under it. Three controls 90 s apart agreed to **0.42 mA** on
the run below, which is what makes a 11.65 mA answer believable.

**Check `chg=0` again at the end.** If the watchdog were ever re-armed, charging
comes back 40 s in and half the run is a different measurement
([`charge-control.md`](charge-control.md)).

**Compare watts, not milliamps, when the states differ a lot.** VBUS sags under
load -- 5.249 V at idle against 5.233 V with the frontlight at 100 % -- so a
milliamp difference quietly mixes in a voltage difference. At these loads it
changes the answer by under 1 %, and at a panel refresh it would not.

## CMD:PM, and why a sleeping board is hard to meter

The power manager from the console, `env:t5s3pro` only (`-DENABLE_PM_CMD=1`).
It exists because automatic light sleep is a state the chip enters on its own
and nothing on the outside says whether it happened: the screen looks
identical, the console looks identical, and the meter reads a single averaged
number that mixes asleep and awake.

```
CMD:PM              ->  the counters, residency included
CMD:PM ARM <s>      ->  light sleep on, but never while a USB host is polling
CMD:PM FORCE <s>    ->  light sleep on regardless; this takes the console away
CMD:PM OFF          ->  disarm now
CMD:PM DFS <min> <max>
CMD:PM LOCKS        ->  who is holding the CPU awake, by name
CMD:PM RESET        ->  zero the counters and restart the window
CMD:PM REPLUG       ->  drop D+ for 200 ms, so a host re-enumerates
```

Every arm carries a hard deadline (300 s maximum) and a forced-awake window of
3 s in every 15 s, because **this board is flashed and driven over the S3's
native USB Serial/JTAG, and light sleep gates it**. There is no external UART
bridge here. An unguarded arm cost board B on 2026-09-19: the link went with
the first sleep, the hub port sat at `state=addressed`, and the recovery was
the cable.

Three consequences for anybody running this bench:

- **`FORCE` kills the console for the length of the arm.** That is the
  command working, not a fault. Keep reading the meter; the board comes back
  on its own at the deadline.
- **A serial read can die mid-command**, with
  `device reports readiness to read but returned no data`. `CMD:PM FORCE`
  sleeps before its own reply is finished. Catch it; the command landed.
- **A forced leg usually comes back with the `CMD:` parser wedged**, which
  reads exactly like a dead board: the log keeps streaming, the uptime climbs,
  and every command is ignored. The firmware only consumes serial when the
  first buffered byte is `C`, and a sleep that takes the USB pad down
  mid-transfer leaves a partial write at the head. It clears itself -- the
  stuck-head drain in `main.cpp` fires after 5 s -- so **wait and retry rather
  than resetting**, and never pulse DTR/RTS on an S3 to "fix" it.
- **Read the counters before anything resets them.** On 2026-12-05 a
  `CMD:PM` after a 150 s forced leg answered nothing inside a 2 s window (the
  wedge above), the next command was `CMD:PM RESET`, and that leg's residency
  was gone. Retry until a `PM:armed=` line actually comes back.

## CMD:BLE

```
CMD:BLE       ->  BLE:running=0
CMD:BLE ON    ->  BLE_OK:on running=1
CMD:BLE OFF   ->  BLE_OK:off running=0
```

It exists because until 2026-09-12 the radio came up only as a side effect of
entering the map, so the only measurable pair was "home screen" against "map with
BLE" -- a difference that is tiles, a renderer and a panel refresh as much as it
is a radio.

**Use it on the home screen, not on the map.** Nothing asks who owns the radio:
`begin()` is idempotent and `end()` is unconditional, so an `OFF` issued while
the map is open takes the map's own channel down and the map will not notice
until it is left and re-entered.

Devel builds only (`-DENABLE_BLE_CMD=1`, `env:t5s3pro`): `ON` starts an
unauthenticated command channel with nothing on the screen to say so (T-222 in
the parent repo).

## What has been priced

**2026-09-12, T5 S3 Pro, `t251-charge-off`, `env:t5s3pro`, JT-UM120 inline on
VBUS, home screen, charging disabled, nothing else touched between states.**
Each state 25 s of samples at ~66/s.

| state | VBUS | power | against baseline |
|---|---|---|---|
| idle, light off, BLE off | 93.6 mA at 5.25 V | 491 mW | -- |
| **BLE advertising** | 105.5 mA | 553 mW | **+11.7 mA, +61 mW** |
| **frontlight 40 %** | 123.1 mA | 645 mW | **+29.7 mA, +155 mW** |
| **frontlight 100 %** | 165.9 mA | 868 mW | **+72.4 mA, +377 mW** |

Controls: 93.85, 93.43, 93.58 mA, taken at the start, the middle and the end.

**2026-12-04, same board and same meter, `gnss-rail-linger`, home screen,
charging disabled, 215 s per leg at ~66/s.** The only difference between legs
is whether the GNSS rail is held by the linger timer, so equal work on both
sides holds by construction.

| state | VBUS | against its own baseline |
|---|---|---|
| rail down, receiver off | 91.29 to 91.53 mA | -- |
| **GNSS rail held, module tracking 1 satellite** | 97.44 mA | **+5.91 mA** |
| **GNSS rail held, module tracking 8 satellites** | 98.50 mA | **+7.21 mA** |

The two rail-down baselines landed 0.24 mA apart across two runs an hour
apart, which is what makes the 1.30 mA satellite-count difference readable at
all. **A 300 s linger window therefore costs about 0.5 to 0.6 mAh at VBUS**,
against **+11.7 mA for BLE advertising** in the run above -- roughly half.

**It does not match the L76K datasheet**, which gives 29 mA for both
acquisition and tracking (`gnss.md`, Table 2). Scaling the measured 0.19 mA per
satellite to a full sky reaches about 9.5 mA. `[open]`, and the first candidate
is whether the PCA9535 pin powers the whole module.

**The frontlight scales with the percentage.** 40 % costs 41 % of what 100 %
costs, so the UI's number behaves like a duty and the `PT4103B23F` boost
driver's draw follows it. That is half of what T-250 asks about the light.

**And it lands near the ride figure, from one binary.** Two rides put the light
at 40 % at "~43 mA at the cell" (`power-management.md`, "The frontlight is tens of
milliamps, not 8"), but they could not be proven to be the same build. This bench is one
binary and one screen: 155 mW at VBUS is about 142 mW at the board at the 91.5 %
efficiency measured the same day, which is **34 mA at the 4.15 V system rail**,
or **37 mA drawn from a 3.85 V cell**. Lower than 43 mA and far from the ~8 mA
this project assumed before 2026-09-04. The remaining gap is what a ride adds:
the map, the radio and a refresh every minute.

**BLE advertising at 11.7 mA is the first measurement of that radio on this
board at all.** T-250 guessed 10-20 mA for BLE *connected* at a 30 ms interval;
advertising is the cheaper half of that range's floor. Connected is not measured
yet and needs a phone in the loop.

**2026-12-05, same board and same meter, `t2137-lightsleep`, home screen and
map screen, charging disabled, DFS 40/240, 90 to 240 s per leg.** Light sleep, armed from
the console. The full account, the residency numbers and what they mean is
[`power-management.md`](power-management.md), "Light sleep on the T5 S3 Pro".

Three binaries, named per row because two of the rows pool them: **A** is
`elf d7d0318a` (light sleep, no crystal flag), **B** adds
`CONFIG_BT_CTRL_MAIN_XTAL_PU_DURING_LIGHT_SLEEP` (`elf a52ba445`), **C** adds
the SD power hold (`elf f7320140`).

| state | binary | VBUS | against its own control |
|---|---|---|---|
| awake, radio down | A, B | 87.65 to 88.02 mA | -- |
| **light sleep, radio down**, 72.6 % residency | A, B | 76.68 to 76.89 mA | **about -11 mA** |
| awake, advertising | B | 95.21 mA | **+7.2 to +7.6 mA** for the radio |
| **light sleep, advertising**, 59.0 % residency | B | 86.97 mA | **-8.2 mA** |
| map screen, awake, receiver running | B | 104.23 to 108.88 mA | -- |
| **map screen, light sleep**, 67.9 % residency | B | 88.02 mA | **-16 to -21 mA** |
| map screen, light sleep, **with the SD power hold** | C | 91.96 mA | 61.1 % residency |

**The two pooled rows hold one leg from each of A and B.** Within a binary the
sleep saving is 10.9 mA (A) and 11.2 mA (B) -- the point of pooling them is
that the crystal flag changes nothing while the radio is down, which is what
those two legs were run to show.

Controls at one setting agreed to **0.15 mA** across a 240 s sleep leg and to
**0.37 mA** across a five-leg run, which is what makes an 8 mA answer
readable. **The advertising pair is the exception that has no control of its
own**: that state was metered once, and its row inherits its confidence from
the radio-down controls around it rather than from a repeat. **The map legs are the exception and their row says so**: a map with
a receiver acquiring put its two controls **4.65 mA** apart, so that row is a
range. **The derived figure that matters is not in the table**: with the
CPU actually asleep the board still draws **72.8 mA**, so light sleep is worth
about **15 mA of the 87.8 mA this binary idles at** and the rest is board. The
91 mA this project quotes for idle is the 2026-12-04 binary, which has no
`esp_pm` and a different clock floor -- not the baseline for this saving.

## What this bench cannot do

- **Anything under about 5 mA.** The charger's own draw is 1.5 mA typical and
  3 mA maximum, so a sleep state disappears into it. The deep-sleep and ship-mode
  floors need a bare board metered at the cell (parent repo T-553, T-554).
- **Short spikes.** The meter samples ~66 times a second: a 545 ms panel refresh
  lands as about 36 samples, a radio burst lands as nothing. Measure those as
  energy over a repeated cycle instead of as a peak.
- **Anything the gauge could answer better.** With USB unplugged the BQ27220
  measures the cell directly, with no charger in the path -- but it reports a
  hard 0 below its deadband, it is sealed on this board so the deadband is
  unknown, and unplugging USB takes the console with it. The fix is a logged
  `batt_ma` column rather than a console command (T-250, T-282).

## Related

- [`charge-control.md`](charge-control.md) -- `CMD:CHARGE`, the register rules,
  and why `BATFET_DIS` costs 8.6 mA and stays out of every measurement.
- [`power-management.md`](power-management.md) -- the ride-scale picture, the
  frontlight correction, and the power campaign's own scoreboard.
- Parent repo `docs/usb-power-meter.md` -- the meter, and why a VBUS milliamp is
  not a board milliamp.
